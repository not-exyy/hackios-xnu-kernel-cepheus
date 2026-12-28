/* Single-producer synchronous bridge. The application never owns the HFI
 * slots. Only the worker touches Venus, including teardown and abort. */
static LCK_MTX_DECLARE(venus_gate, &darwin_lck_grp);
static LCK_MTX_DECLARE(venus_calls, &darwin_lck_grp);
static bool venus_dev_registered;
static uint64_t venus_cycle;
struct venus_io_session {
	vm_offset_t mem;
	uint32_t count, bytes;
	int pid;
	bool started, ready, opened, stop, pending, encoding, done, closed;
	uint64_t camera, last;
};
static struct venus_io_session vio;
enum { VENUS_APP_IDLE_US = 185000000, VENUS_APP_FRAME_US = 2000000 };

static void venus_survey(void);
extern bool darwin_thermal_venus_sample(int32_t *tenths);

static bool
venus_dev_allowed(void)
{
	return venus_app_mode && !leaving && !broken && !session_stopping() && !venus_quarantined();
}

/* The gate may nest darwin_lock. Never call the bridge from a camera
 * critical section. An old fd must not follow the same pid to a new lens. */
static uint64_t
venus_reader(void)
{
	char name[32] = {0};
	proc_selfname(name, sizeof(name));
	if (strcmp(name,"cameracaptured")) return 0;
	lck_mtx_lock(&darwin_lock);
	bool ok = venus_dev_allowed() && darwin_streaming && darwin_open && !fake &&
	    !darwin_switch_to && darwin_source == SOURCE_SENSOR &&
	    session_reader == proc_selfpid() && session_reader_full && !session_errors;
	uint64_t id = ok ? session_id : 0;
	lck_mtx_unlock(&darwin_lock);
	return id;
}

static int
venus_dev_open(__unused dev_t dev, __unused int flags, __unused int type, __unused struct proc *p)
{
	uint64_t camera = venus_reader();
	if (!camera) return EPERM;
	lck_mtx_lock(&venus_gate);
	/* A very quick second shutter can race the previous END_DONE.
	 * Never stall the video graph for an entire hardware startup. */
	uint64_t start = now_us();
	while (vio.started && !vio.pid && (!vio.ready || vio.stop) &&
	    venus_dev_allowed() && now_us()-start < 100000) {
		struct timespec ts = {0, 10000000};
		(void)msleep(&vio,&venus_gate,PZERO,"venus-open",&ts);
	}
	int error = vio.pid ? EBUSY : !vio.ready || !vio.mem || vio.stop ? ENXIO :
	    venus_reader() != camera ? EPERM : 0;
	if (!error) {
		vio.opened = true;
		vio.pid = proc_selfpid();
		vio.camera = camera;
		vio.last = now_us();
	}
	lck_mtx_unlock(&venus_gate);
	say("venus-app: open pid=%d error=%d\n",proc_selfpid(),error);
	return error;
}

static int
venus_dev_close(__unused dev_t dev, __unused int flags, __unused int type, __unused struct proc *p)
{
	lck_mtx_lock(&venus_gate);
	if (vio.pid) {
		/* Only d_close retires ownership, even after a timeout or
		 * switch. A late close must never stop another recording. */
		vio.pid = 0;
		vio.camera = 0;
		vio.stop = true;
		wakeup(&vio);
	}
	lck_mtx_unlock(&venus_gate);
	return 0;
}

static int
venus_dev_ioctl(__unused dev_t dev, u_long command, caddr_t data, __unused int flags, __unused struct proc *p)
{
	if (command != VENUS_IOC_ENCODE || !data) return ENOTTY;
	struct venus_io_frame *q = (struct venus_io_frame *)data;
	if (q->version != VENUS_IO_VERSION || !q->input_addr || !q->output_addr || q->reserved ||
	    q->output_size || q->input_size != VENUS_IO_INPUT_SIZE || q->output_capacity != VENUS_IO_OUTPUT_MAX ||
	    q->index >= UINT32_MAX - 1) return EINVAL; /* Reserve an EBD for EOS. */
	uint64_t camera = venus_reader();
	if (!camera) return EPERM;
	lck_mtx_lock(&venus_calls);
	lck_mtx_lock(&venus_gate);
	int rc = EIO;
	if (!vio.ready || vio.stop || !vio.mem || vio.pid != proc_selfpid() || vio.camera != camera ||
	    q->index != vio.count || vio.pending || vio.encoding || session_stopping()) goto out;
	vm_offset_t mem = vio.mem;
	lck_mtx_unlock(&venus_gate);
	rc = copyin(q->input_addr,(void *)mem,VENUS_IO_INPUT_SIZE);
	lck_mtx_lock(&venus_gate);
	if (rc || !vio.ready || vio.stop || !venus_dev_allowed() || vio.camera != camera) {
		if (!rc) rc = EIO;
		goto out;
	}
	vio.pending = true;
	vio.done = false;
	vio.bytes = 0;
	wakeup(&vio);
	uint64_t start = now_us();
	while (!vio.done && vio.ready && !vio.stop && !session_stopping() && now_us()-start < 500000) {
		struct timespec ts = {0, 25000000};
		(void)msleep(&vio,&venus_gate,PZERO,"venus-output",&ts);
	}
	if (!vio.done || vio.stop || !venus_dev_allowed() || vio.camera != camera ||
	    !vio.bytes || vio.bytes > VENUS_IO_OUTPUT_MAX) {
		vio.stop = true;
		rc = EIO;
		goto out;
	}
	q->output_size = vio.bytes;
	lck_mtx_unlock(&venus_gate);
	rc = copyout((void *)(mem + VENUS_IO_INPUT_SIZE),q->output_addr,q->output_size);
	lck_mtx_lock(&venus_gate);
	if (rc) vio.stop = true;
out:
	if (vio.stop) wakeup(&vio);
	lck_mtx_unlock(&venus_gate);
	lck_mtx_unlock(&venus_calls);
	return rc;
}

static const struct cdevsw venus_dev_ops = {
	.d_open = venus_dev_open, .d_close = venus_dev_close, .d_read = eno_rdwrt, .d_write = eno_rdwrt,
	.d_ioctl = venus_dev_ioctl, .d_stop = eno_stop, .d_reset = eno_reset, .d_select = eno_select,
	.d_mmap = eno_mmap, .d_strategy = eno_strat, .d_type = 0
};

static bool
venus_dev_publish(void)
{
	/* The single worker owns registration for the lifetime of this boot.
	 * Readiness, PID and frame storage have a much shorter lifetime. */
	if (!venus_dev_registered) {
		int major = cdevsw_add(-1, &venus_dev_ops);
		if (major < 0) return false;
		if (!devfs_make_node(makedev(major,0), DEVFS_CHAR, UID_ROOT, GID_WHEEL, 0666, VENUS_IO_DEVICE)) {
			(void)cdevsw_remove(major, &venus_dev_ops);
			return false;
		}
		venus_dev_registered = true;
	}
	lck_mtx_lock(&venus_gate);
	bool ready = vio.started && !vio.stop && !vio.pid && vio.mem && venus_dev_allowed();
	vio.ready = ready;
	if (ready) vio.last = now_us();
	wakeup(&vio);
	lck_mtx_unlock(&venus_gate);
	if (ready) say("venus-app: ready=1 pid_gate=1\n");
	return ready;
}

/* Revoke admission before shutting PAS down, including transport errors. */
static void
venus_dev_retire(bool closed)
{
	lck_mtx_lock(&venus_gate);
	vio.closed = closed;
	vio.ready = false;
	vio.stop = true;
	wakeup(&vio);
	lck_mtx_unlock(&venus_gate);
}

static bool
venus_dev_pending(void)
{
	lck_mtx_lock(&venus_gate);
	bool pending = vio.pending && !vio.stop;
	lck_mtx_unlock(&venus_gate);
	return pending;
}

static int
venus_dev_input(uint8_t *dst, uint32_t size, uint32_t index)
{
	lck_mtx_lock(&venus_gate);
	if (vio.stop) {
		/* Close raced the queue's available() check. Drain on the
		 * next poll without turning cancellation into an HFI fault. */
		lck_mtx_unlock(&venus_gate);
		return VENUS_HFI_AGAIN;
	}
	if (!vio.pending || !vio.mem || index != vio.count || size < VENUS_IO_INPUT_SIZE) {
		lck_mtx_unlock(&venus_gate);
		return VENUS_HFI_INVALID;
	}
	vio.pending = false;
	vio.encoding = true;
	lck_mtx_unlock(&venus_gate);
	memcpy(dst,(void *)vio.mem,VENUS_IO_INPUT_SIZE);
	return VENUS_HFI_OK;
}

static bool
venus_dev_store(const uint8_t *p, uint32_t bytes, uint32_t index, uint64_t arrival)
{
	if (!p || !bytes || bytes > VENUS_IO_OUTPUT_MAX || !vio.mem) return false;
	lck_mtx_lock(&venus_gate);
	bool ok = vio.encoding && index == vio.count;
	if (ok) {
		memcpy((void *)(vio.mem + VENUS_IO_INPUT_SIZE),p,bytes);
		vio.bytes = bytes;
		vio.encoding = false;
		vio.done = true;
		vio.count++;
		vio.last = arrival;
		wakeup(&vio);
	}
	lck_mtx_unlock(&venus_gate);
	if (ok && (!index || !((index+1)%120)))
		say("venus-app: encoded=%u bytes=%u arrival=%llu\n",index+1,bytes,(unsigned long long)arrival);
	return ok;
}

/* Return to the message pump immediately on input or an output in flight.
 * Idle waits use the predicate lock, and still service HFI and temperature. */
static bool
venus_dev_poll(struct venus_benchmark *b, uint64_t now)
{
	lck_mtx_lock(&venus_gate);
	uint64_t timeout = vio.pid ? VENUS_APP_FRAME_US : VENUS_APP_IDLE_US;
	if (!venus_dev_allowed() || (!vio.stop && now >= vio.last && now-vio.last >= timeout && !vio.pending))
		vio.stop = true;
	if (!vio.stop && !vio.pending && !vio.encoding && !b->draining) {
		struct timespec ts = {0, 10000000};
		(void)msleep(&vio,&venus_gate,PZERO,"venus-input",&ts);
	}
	bool waiting = !vio.pending && !vio.encoding && !vio.stop;
	if (vio.stop && !vio.encoding && !b->prepared) b->finish = true;
	lck_mtx_unlock(&venus_gate);
	return waiting;
}

/* Bound the pump even if a busy firmware never lets us reach dev_poll.
 * Only a completed picture renews the recording deadline. Leave time
 * for an idle client to expire and for EOS through END_DONE. */
static bool
venus_dev_stalled(const struct venus_benchmark *b, uint64_t now)
{
	uint64_t last = b->received ? b->last_us : b->start_us;
	return now - last >= VENUS_APP_FRAME_US + 10000000;
}

/* Never loop on a failed or unused warmup. Between successful movies
 * let the device cool with PAS, clocks and DMA memory already released.
 * The first measurement inside venus_run independently gates every boot. */
static bool
venus_dev_cool(void)
{
	uint64_t start = now_us();
	int32_t hot = -1;
	while (venus_dev_allowed() && now_us()-start < 15000000) {
		if (!darwin_thermal_venus_sample(&hot) || hot >= 700) break;
		if (hot < 620) return true;
		sleep_ms(200);
	}
	say("venus-cycle: warmup skipped temp=%d\n",hot);
	return false;
}

/* Gate held. The caller has either failed to create the worker or
 * finished all MMIO and user copies. Keep the loader barrier on quarantine. */
static void
venus_dev_idle(void)
{
	vio.started = false;
	if (!venus_quarantined()) __atomic_store_n(&venus_app_busy,false,__ATOMIC_RELEASE);
	wakeup(&vio);
}

static void
venus_dev_worker(__unused void *arg, __unused wait_result_t result)
{
	const uint64_t size = round_page(VENUS_IO_INPUT_SIZE + VENUS_IO_OUTPUT_MAX);
	bool reserved = venus_dev_allowed() && venus_worker_reserve();
	while (reserved) {
		uint64_t cycle = ++venus_cycle;
		say("venus-cycle: begin=%llu\n",(unsigned long long)cycle);
		vm_offset_t mem = 0;
		if (venus_dev_allowed() && kmem_alloc(kernel_map, &mem, size,
		    KMA_KOBJECT | KMA_ZERO | KMA_DATA, VM_KERN_MEMORY_IOKIT) == KERN_SUCCESS) {
			lck_mtx_lock(&venus_gate);
			vio.mem = mem;
			bool start = !vio.stop && venus_dev_allowed();
			lck_mtx_unlock(&venus_gate);
			if (start) venus_survey();
		}
		/* Failures before HFI publication also need to wake prepare/open.
		 * Never wait on venus_calls while holding the predicate lock. */
		lck_mtx_lock(&venus_gate);
		vio.stop = true;
		vio.ready = false;
		wakeup(&vio);
		lck_mtx_unlock(&venus_gate);
		lck_mtx_lock(&venus_calls);
		lck_mtx_lock(&venus_gate);
		vio.mem = 0;
		lck_mtx_unlock(&venus_gate);
		if (mem) kmem_free(kernel_map,mem,size);
		lck_mtx_unlock(&venus_calls);

		lck_mtx_lock(&venus_gate);
		bool released = !venus_quarantined();
		bool rearm = released && vio.closed && vio.opened && venus_dev_allowed();
		/* A camera switch or the idle timeout may precede d_close. Give
		 * the old fd a short grace period without transferring ownership. */
		uint64_t start = now_us();
		while (rearm && vio.pid && venus_dev_allowed() && now_us()-start < 2000000) {
			struct timespec ts = {0, 25000000};
			(void)msleep(&vio,&venus_gate,PZERO,"venus-close",&ts);
		}
		rearm = rearm && !vio.pid && venus_dev_allowed();
		say("venus-app: released=%u frames=%u\n",(unsigned)released,vio.count);
		say("venus-cycle: end=%llu frames=%u closed=%u released=%u rearm=%u\n",
		    (unsigned long long)cycle,vio.count,(unsigned)vio.closed,(unsigned)released,(unsigned)rearm);
		if (!rearm) {
			lck_mtx_unlock(&venus_gate);
			break;
		}
		vio = (struct venus_io_session){ .started = true };
		lck_mtx_unlock(&venus_gate);
		if (!venus_dev_cool()) break;
	}
	if (reserved && !venus_quarantined()) venus_worker_release();
	lck_mtx_lock(&venus_gate);
	venus_dev_idle();
	lck_mtx_unlock(&venus_gate);
	thread_terminate(current_thread());
}

/* Start before the IFE selects its own slot. A failure leaves software
 * AVC. Port probes and preview switches share an unused warm session. */
static void
venus_app_prepare(void)
{
	if (!venus_dev_allowed()) return;
	lck_mtx_lock(&venus_gate);
	if (vio.started || vio.pid || !venus_dev_allowed()) {
		lck_mtx_unlock(&venus_gate);
		return;
	}
	vio = (struct venus_io_session){ .started = true };
	__atomic_store_n(&venus_app_busy,true,__ATOMIC_RELEASE);
	lck_mtx_unlock(&venus_gate);
	thread_t worker;
	if (!venus_dev_allowed() || kernel_thread_start(venus_dev_worker,NULL,&worker) != KERN_SUCCESS) {
		lck_mtx_lock(&venus_gate);
		venus_dev_idle();
		lck_mtx_unlock(&venus_gate);
		return;
	}
	thread_deallocate(worker);
	uint64_t start = now_us();
	lck_mtx_lock(&venus_gate);
	while (vio.started && !vio.ready && !vio.stop && venus_dev_allowed() && now_us()-start < 4000000) {
		struct timespec ts = {0, 20000000};
		(void)msleep(&vio,&venus_gate,PZERO,"venus-init",&ts);
	}
	if (!vio.ready) vio.stop = true;
	lck_mtx_unlock(&venus_gate);
}

static void
venus_app_end(void)
{
	if (!venus_app_mode) return;
	lck_mtx_lock(&venus_gate);
	if (vio.pid || !venus_dev_allowed()) {
		vio.stop = true;
		wakeup(&vio);
	}
	lck_mtx_unlock(&venus_gate);
}
