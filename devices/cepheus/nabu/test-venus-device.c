/* Host-only stage 21. Exercise the real cdev and worker with pthreads.
 * A synchronous echo peer stands in for Venus. No MMIO, SCM or codecs. */
#ifdef NDEBUG
#error "Assertions required"
#endif
#define _DARWIN_C_SOURCE
#include <assert.h>
#include <errno.h>
#include <pthread.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/types.h>
#include <sys/ioctl.h>
#include <time.h>
#include <unistd.h>
#define say(...) do { if (0) printf(__VA_ARGS__); } while (0)
#include "venus-io.h"
#include "venus-benchmark.h"

typedef int wait_result_t;
typedef uintptr_t vm_offset_t;
typedef pthread_t thread_t;
#define LCK_MTX_DECLARE(lock, group) pthread_mutex_t lock = PTHREAD_MUTEX_INITIALIZER
#define lck_mtx_lock(lock) assert(!pthread_mutex_lock(lock))
#define lck_mtx_unlock(lock) assert(!pthread_mutex_unlock(lock))
#define wakeup(channel) pthread_cond_broadcast(&changed)
#define msleep(chan, lock, prio, reason, tm) pthread_cond_timedwait_relative_np(&changed,lock,tm)
#define thread_terminate(thr) return
#define thread_deallocate(t) ((void)(t))
#define proc_selfpid() client
#define proc_selfname(s,n) strncpy(s,"cameracaptured",n)
#define round_page(x) (((x) + 16383u) & ~16383u)
#define kmem_alloc(m,p,n,f,k) allocate(p,n)
#define kmem_alloc_contig(m,p,n,a,x,y,f,k) contiguous(p,n)
#define kmem_free(m,p,n) release(p,n)
enum { SOURCE_SENSOR = 1, KERN_SUCCESS = 0, eno_rdwrt = 0, eno_stop = 0, eno_reset = 0,
    eno_select = 0, eno_mmap = 0, eno_strat = 0, DEVFS_CHAR = 1, UID_ROOT = 0, GID_WHEEL = 0 };
struct proc;
struct cdevsw {
	int (*d_open)(dev_t,int,int,struct proc *);
	int (*d_close)(dev_t,int,int,struct proc *);
	int (*d_ioctl)(dev_t,u_long,caddr_t,int,struct proc *);
	int d_read, d_write, d_stop, d_reset, d_select, d_mmap, d_strategy, d_type;
};

static const struct cdevsw *device;
static unsigned nodes, allocated, freed, blocks, contiguous_calls;
static bool deny_contiguous;
static bool fail_thread, fail_node, fail_survey, fail_release;
static bool leaving, broken, venus_app_mode = true, venus_app_busy, stopping, quarantine;
static bool darwin_streaming = true, darwin_open = true, fake, darwin_switch_to, session_errors;
static int darwin_source = SOURCE_SENSOR, session_reader = 123, client = 123;
static uint64_t session_id = 1, session_reader_full = 1, advance_us;
static LCK_MTX_DECLARE(darwin_lock,1);
static pthread_cond_t changed = PTHREAD_COND_INITIALIZER;
static pthread_t worker_handle;
static void (*entry)(void *,wait_result_t);

static bool session_stopping(void) { return __atomic_load_n(&stopping,__ATOMIC_ACQUIRE); }
static bool venus_quarantined(void) { return __atomic_load_n(&quarantine,__ATOMIC_ACQUIRE); }
static void sleep_ms(unsigned ms) { usleep(ms * 1000); }
static uint64_t now_us(void)
{
	return clock_gettime_nsec_np(CLOCK_MONOTONIC)/1000 + __atomic_load_n(&advance_us,__ATOMIC_ACQUIRE);
}

static int cdevsw_add(int major, const struct cdevsw *ops)
{
	assert(major == -1 && ops && !device);
	device = ops;
	return 42;
}

static int cdevsw_remove(int major, const struct cdevsw *ops)
{
	assert(major == 42 && ops == device && !nodes);
	device = NULL;
	return major;
}

static bool devfs_make_node(dev_t dev, int type, int uid, int gid, int mode, const char *name)
{
	assert(dev == makedev(42,0) && type == DEVFS_CHAR && uid == UID_ROOT && gid == GID_WHEEL);
	assert(mode == 0666 && !strcmp(name,VENUS_IO_DEVICE) && device && !nodes);
	if (fail_node) return false;
	nodes++;
	return true;
}

static int allocate(vm_offset_t *p, size_t n)
{
	if (n == VENUS_POOL_TABLE_BYTES || n == VENUS_POOL_MAX_BYTES) {
		*p = (uintptr_t)aligned_alloc(VP_HOST,n);
		assert(*p);
		memset((void *)*p,0,n);
		blocks++;
		return KERN_SUCCESS;
	}
	assert(n == round_page(VENUS_IO_INPUT_SIZE + VENUS_IO_OUTPUT_MAX) && allocated == freed);
	*p = (uintptr_t)calloc(1,n);
	assert(*p);
	allocated++;
	return KERN_SUCCESS;
}

static int contiguous(vm_offset_t *p, size_t n)
{
	assert(n == VENUS_POOL_MAX_BYTES);
	contiguous_calls++;
	return deny_contiguous ? -1 : allocate(p,n);
}

static void release(vm_offset_t p, size_t n)
{
	if (n == VENUS_POOL_TABLE_BYTES || n == VENUS_POOL_MAX_BYTES) {
		assert(blocks && p);
		blocks--;
		free((void *)p);
		return;
	}
	assert(n == round_page(VENUS_IO_INPUT_SIZE + VENUS_IO_OUTPUT_MAX) && allocated == freed + 1);
	free((void *)p);
	freed++;
}

static void *task(void *param)
{
	entry(param,0);
	return NULL;
}

static int kernel_thread_start(void (*f)(void *,int), void *param, pthread_t *handle)
{
	if (fail_thread) return -1;
	entry = f;
	assert(!pthread_create(handle,NULL,task,param));
	worker_handle = *handle;
	return KERN_SUCCESS;
}

/* Pause a copy after the ioctl has dropped venus_gate. The worker must
 * still wait for venus_calls before reclaiming this session's storage. */
static pthread_mutex_t copy_lock = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t copy_event = PTHREAD_COND_INITIALIZER;
static bool hold_copy, copying;
static int copyin(uint64_t address, void *dst, size_t bytes)
{
	lck_mtx_lock(&copy_lock);
	if (hold_copy) {
		copying = true;
		pthread_cond_broadcast(&copy_event);
		while (hold_copy) assert(!pthread_cond_wait(&copy_event,&copy_lock));
	}
	lck_mtx_unlock(&copy_lock);
	memcpy(dst,(void *)address,bytes);
	return 0;
}

static int copyout(void *src, uint64_t address, size_t bytes)
{
	memcpy((void *)address,src,bytes);
	return 0;
}

struct venus_smmu_token { bool active; };
static bool venus_smmu_confirm(struct venus_smmu_token *t) { return t->active; }
static void darwin_cache_flush(uintptr_t start, uintptr_t end) { assert(start < end); }
static int venus_publish(struct venus_smmu_token *, uint64_t *, struct venus_pool *,
    struct venus_session *, uint64_t *, uint8_t *, uint32_t);
#include "venus-memory.h"
#include "venus-device.h"

/* Fake physical addresses for private host allocations. Use the actual
 * pool planner, binding, frame ownership checks and detached wipe. */
static uint8_t *queues;
static struct venus_session *encoder;
static uint64_t active[VENUS_UC_TABLE_BYTES / 8];

static uint64_t phys(uintptr_t va)
{
	uintptr_t control = (uintptr_t)&venus_buffers & ~(uintptr_t)(VP_HOST-1);
	if (va >= control && va < (uintptr_t)(&venus_buffers + 1)) return 0x100000000ull + va - control;
	if (va == (uintptr_t)encoder) return 0x100008000ull;
	if (va >= (uintptr_t)queues && va - (uintptr_t)queues < VENUS_HFI_SHARED_BYTES)
		return 0x110000000ull + va - (uintptr_t)queues;
	if (va >= venus_pages && va - venus_pages < VENUS_POOL_TABLE_BYTES)
		return 0x120000000ull + va - venus_pages;
	assert(va >= venus_data && va - venus_data < VENUS_POOL_MAX_BYTES);
	return 0x130000000ull + va - venus_data;
}

static int venus_publish(struct venus_smmu_token *t, uint64_t *root, struct venus_pool *p,
    struct venus_session *s, uint64_t *table, uint8_t *ram, uint32_t bytes)
{
	assert(t->active && root == active && bytes == VENUS_POOL_MAX_BYTES && blocks == 2);
	assert(!ram[0] && !ram[bytes-1] && !table[0]);
	assert(!venus_pool_prepare(p,s,table,ram,bytes,phys,darwin_cache_flush));
	assert(!venus_pool_bind(p,s));
	ram[0] = ram[bytes-1] = 0x5a;
	return VENUS_HFI_OK;
}

static int32_t hot = 550;
bool darwin_thermal_venus_sample(int32_t *temp)
{
	*temp = __atomic_load_n(&hot,__ATOMIC_ACQUIRE);
	return true;
}

static uint8_t input[VENUS_IO_INPUT_SIZE], output[VENUS_IO_OUTPUT_MAX], picture[VENUS_IO_INPUT_SIZE];
static void venus_survey(void)
{
	if (fail_survey) return;
	struct venus_smmu_token token = { true };
	struct venus_hfi h;
	struct venus_session_config cfg = {VENUS_IOVA_FIRST, 71, 4000000, 1, 8, 8};
	assert(!venus_hfi_init(&h,queues,VENUS_HFI_SHARED_BYTES,VENUS_IOVA_FIRST));
	assert(!venus_session_init(encoder,&h,&cfg));
	encoder->state = VENUS_BIND;
	encoder->count = 16;
	for (unsigned i = 0; i < encoder->count; i++) {
		encoder->slot[i].type = i < 8 ? VENUS_HFI_INPUT : VENUS_HFI_OUTPUT;
		encoder->slot[i].minimum_bytes = i < 8 ? VENUS_HFI_NV12_BYTES : 691200;
		encoder->slot[i].alignment = VP_PAGE;
		encoder->slot[i].contiguous = 1;
	}
	assert(!venus_add_buffers(&token,active,encoder));
	bool published = venus_dev_publish();
	struct venus_benchmark b = { .streaming = true };
	while (published && !session_stopping()) {
		if (b.sent) assert(!venus_dev_stalled(&b,now_us()));
		if (venus_dev_poll(&b,now_us())) continue;
		if (b.finish) break;
		if (!venus_dev_pending()) continue;
		int rc = venus_dev_input(picture,sizeof(picture),b.sent);
		if (rc == VENUS_HFI_AGAIN) continue;
		assert(rc == VENUS_HFI_OK);
		uint32_t reply[] = { b.sent, picture[0], picture[sizeof(picture)-1] };
		if (!b.sent) b.start_us = now_us();
		__atomic_add_fetch(&advance_us,33333,__ATOMIC_RELEASE);
		b.last_us = now_us();
		assert(venus_dev_store((void *)reply,sizeof(reply),b.sent,b.last_us));
		b.received = ++b.sent;
	}
	venus_dev_retire(published && !session_stopping());
	if (__atomic_load_n(&fail_release,__ATOMIC_ACQUIRE))
		__atomic_store_n(&quarantine,true,__ATOMIC_RELEASE);
	else {
		token.active = false;
		assert(venus_drop_buffers(active) && !venus_pages && !venus_data && !venus_buffers.self);
	}
}

static int movie_open(void) { return device->d_open(makedev(42,0),0,0,NULL); }
static void movie_close(void) { assert(!device->d_close(makedev(42,0),0,0,NULL)); }

static int movie_frame(unsigned index)
{
	struct venus_io_frame frame = {
		.version = VENUS_IO_VERSION, .index = index, .input_addr = (uintptr_t)input,
		.output_addr = (uintptr_t)output, .input_size = sizeof(input), .output_capacity = sizeof(output)
	};
	input[0] = (uint8_t)session_id;
	input[sizeof(input)-1] = (uint8_t)index;
	int rc = device->d_ioctl(makedev(42,0),VENUS_IOC_ENCODE,(void *)&frame,0,NULL);
	if (!rc) {
		uint32_t expected[] = { index, (uint8_t)session_id, (uint8_t)index };
		assert(frame.output_size == sizeof(expected) && !memcmp(output,expected,sizeof(expected)));
	}
	return rc;
}

static void switch_camera(void)
{
	venus_app_end();
	lck_mtx_lock(&darwin_lock);
	session_id++;
	lck_mtx_unlock(&darwin_lock);
	venus_app_prepare();
}

static void join_worker(void)
{
	assert(!pthread_join(worker_handle,NULL));
	assert(!vio.started && !vio.mem && !vio.ready && allocated == freed);
	assert(blocks == (venus_quarantined() ? 2u : 0u));
}

/* Bound test waits without assuming a particular CPU scheduling delay. */
static void wait_ready(bool ready)
{
	struct timespec timeout = {2,0};
	lck_mtx_lock(&venus_gate);
	while (vio.started && (vio.ready && !vio.stop) != ready)
		assert(!pthread_cond_timedwait_relative_np(&changed,&venus_gate,&timeout));
	assert(vio.started && venus_app_busy && (vio.ready && !vio.stop) == ready);
	lck_mtx_unlock(&venus_gate);
}

static void expire(uint64_t us)
{
	lck_mtx_lock(&venus_gate);
	__atomic_add_fetch(&advance_us,us+1,__ATOMIC_RELEASE);
	wakeup(&vio);
	lck_mtx_unlock(&venus_gate);
}

static void *submit(void *unused)
{
	(void)unused;
	assert(movie_frame(1) == EIO);
	return NULL;
}

static void close_during_copy(void)
{
	wait_ready(true);
	assert(!movie_open() && !movie_frame(0));
	hold_copy = true;
	pthread_t copier;
	assert(!pthread_create(&copier,NULL,submit,NULL));
	lck_mtx_lock(&copy_lock);
	while (!copying) assert(!pthread_cond_wait(&copy_event,&copy_lock));
	lck_mtx_unlock(&copy_lock);
	movie_close();
	assert(movie_open() == ENXIO);
	lck_mtx_lock(&copy_lock);
	hold_copy = false;
	pthread_cond_broadcast(&copy_event);
	lck_mtx_unlock(&copy_lock);
	assert(!pthread_join(copier,NULL));
}

int main(void)
{
	alarm(60);
	enum { MOVIE_FRAMES = 4500 };
	struct venus_benchmark delayed = { .streaming = true, .sent = 1, .start_us = 1000 };
	assert(venus_dev_stalled(&delayed,150000000));
	delayed.received = 1;
	delayed.last_us = 149999000;
	assert(!venus_dev_stalled(&delayed,150000000));
	assert(venus_dev_stalled(&delayed,165000000));
	queues = aligned_alloc(VP_HOST,VENUS_HFI_SHARED_BYTES);
	encoder = aligned_alloc(VP_HOST,VP_HOST);
	assert(queues && encoder);
	fail_thread = true;
	venus_app_prepare();
	assert(!venus_app_busy && !vio.started);
	fail_thread = false;
	deny_contiguous = true;
	venus_app_prepare();
	join_worker();
	assert(!venus_app_busy && !device && !allocated);
	deny_contiguous = false;
	fail_survey = true;
	venus_app_prepare();
	join_worker();
	assert(!venus_app_busy && !device);
	fail_survey = false;
	fail_node = true;
	venus_app_prepare();
	join_worker();
	assert(!venus_app_busy && !device);
	fail_node = false;

	/* The three port probes share an unopened encoder. Its idle timeout
	 * releases it, without perpetually starting another unused session. */
	venus_app_prepare();
	wait_ready(true);
	unsigned first = allocated;
	for (unsigned i = 0; i < 3; i++) switch_camera();
	assert(allocated == first && nodes == 1);
	expire(VENUS_APP_IDLE_US);
	join_worker();
	assert(!venus_app_busy && movie_open() == ENXIO);

	/* Reproduce trio1: only the first contiguous allocation succeeds. */
	contiguous_calls = 0;
	venus_app_prepare();
	deny_contiguous = true;
	assert(!movie_open());
	movie_close(); /* cancel before the first ioctl */
	wait_ready(true);
	assert(!movie_open() && !movie_frame(0));
	expire(VENUS_APP_FRAME_US);
	wait_ready(false);
	assert(movie_frame(1) == EIO && movie_open() == EBUSY);
	movie_close();

	session_reader_full = 0;
	assert(movie_open() == EPERM);
	session_reader_full = 1;
	/* Isolate the camera generation check from the stop and frame
	 * index checks. The new reader can have the same PID. */
	wait_ready(true);
	assert(!movie_open() && !movie_frame(0));
	lck_mtx_lock(&darwin_lock);
	session_id++;
	lck_mtx_unlock(&darwin_lock);
	assert(movie_frame(1) == EIO);
	movie_close();

	for (unsigned i = 0; i < 3; i++) {
		wait_ready(true);
		assert(!movie_open() && movie_open() == EBUSY);
		assert(movie_frame(1) == EIO);
		client = session_reader = 124;
		assert(movie_frame(0) == EIO);
		client = session_reader = 123;
		for (unsigned n = 0; n < MOVIE_FRAMES; n++) assert(!movie_frame(n));
		assert(movie_frame(VENUS_BENCHMARK_MAX) == EIO); /* Already consumed. */
		assert(movie_frame(UINT32_MAX) == EINVAL);
		if (i == 1) {
			switch_camera();
			assert(movie_frame(0) == EIO && movie_open() == EBUSY);
		}
		movie_close();
		if (i == 0) switch_camera();
	}
	close_during_copy();

	/* A thermal refusal or STOP leaves the bridge unavailable. An
	 * uncertain release additionally keeps the loader barrier pinned. */
	wait_ready(true);
	assert(!movie_open() && !movie_frame(0));
	__atomic_store_n(&hot,700,__ATOMIC_RELEASE);
	movie_close();
	join_worker();
	assert(!venus_app_busy && movie_open() == ENXIO && contiguous_calls == 1);
	deny_contiguous = false;
	hot = 550;
	venus_app_prepare();
	assert(!movie_open() && !movie_frame(0));
	__atomic_store_n(&stopping,true,__ATOMIC_RELEASE);
	movie_close();
	join_worker();
	assert(!venus_app_busy && nodes == 1);
	stopping = false;
	venus_app_prepare();
	assert(!movie_open() && !movie_frame(0));
	__atomic_store_n(&fail_release,true,__ATOMIC_RELEASE);
	movie_close();
	join_worker();
	assert(venus_app_busy && movie_open() == EPERM);
	venus_app_prepare();
	assert(!vio.started && nodes == 1);
	/* The final mock lease is quarantined. No worker may reclaim it. */
	printf("Venus device: 3 x %u frames, one wired pool, camera switches, PID, idle, close during copy, STOP and quarantine passed\n",
	    MOVIE_FRAMES);
}
