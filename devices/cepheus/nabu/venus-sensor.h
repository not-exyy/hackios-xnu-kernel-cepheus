/* Private RAM diagnostic, cam=5 real sensors only. The main thread owns
 * SESSION_ACTIVE, the VIDC lease and the sole reader. No camera device
 * is published until the worker has exited and Venus has stopped. */
#ifndef CEPHEUS_VENUS_SENSOR_H
#define CEPHEUS_VENUS_SENSOR_H
extern bool darwin_thermal_camera_ready(void);
static struct {
	bool running, started, ok, clock_requested;
	uint32_t frames, written, source;
	uint64_t bytes, first, last, skipped, worst, cp_us[VENUS_BENCHMARK_MAX];
} venus_camera;

static void
venus_camera_worker(__unused void *arg, __unused wait_result_t result)
{
	lck_mtx_lock(&darwin_lock);
	bool active = darwin_open && !session_stopping() && !leaving;
	lck_mtx_unlock(&darwin_lock);
	bool ok = active && darwin_session();
	venus_camera.ok = ok && !broken && session_hardware_idle();
	__atomic_store_n(&venus_camera.running,false,__ATOMIC_RELEASE);
	thread_terminate(current_thread());
}

static bool
venus_sensor_begin(uint32_t stage)
{
	uint32_t source, width, height;
	switch (stage) {
	case 15: case 16:
		if (!cepheus_main()) return false;
		source = VENUS_RAW_IMX586; width = 4000; height = 3000;
		break;
	case 17: case 18:
		if (!sm8150() || !hw->chip || strcmp(hw->chip,"IMX481")) return false;
		source = VENUS_RAW_IMX481; width = 4656; height = 2608;
		break;
	case 19: case 20:
		if (!cepheus_front()) return false;
		source = VENUS_RAW_S5K3T1; width = 2592; height = 1940;
		break;
	default: return false;
	}
	bool front = source == VENUS_RAW_S5K3T1;
	if (camdev_made || darwin_open || darwin_switch_to || darwin_streaming || session_stopping() ||
	    fake || broken || !keep || keep_bytes < (24u << 20) || loader_recording[0] ||
	    !darwin_select(hw_index,front ? 1 : 0) || darwin_source != SOURCE_SENSOR ||
	    !darwin_mode || darwin_mode->width != width || darwin_mode->height != height ||
	    hw->bayer != front || darwin_board()->cameras.sensors[hw_index].upside_down != front ||
	    !session_hardware_idle() || venus_camera.started || session_stopping() || leaving) return false;
	uint32_t clock = 0;
	venus_camera.clock_requested = PE_parse_boot_argn("cam_clock",&clock,sizeof(clock)) && clock == 1;
	venus_camera.source = source;
	venus_camera.bytes = 32;
	venus_camera.started = true;
	lck_mtx_lock(&darwin_lock);
	darwin_open = true;
	lck_mtx_unlock(&darwin_lock);
	__atomic_store_n(&venus_camera.running,true,__ATOMIC_RELEASE);
	thread_t worker;
	if (kernel_thread_start(venus_camera_worker,NULL,&worker) != KERN_SUCCESS) {
		__atomic_store_n(&venus_camera.running,false,__ATOMIC_RELEASE);
		darwin_open = false;
		return false;
	}
	thread_deallocate(worker);
	return true;
}

static bool
venus_sensor_pending(void)
{
	if (!__atomic_load_n(&venus_camera.running,__ATOMIC_ACQUIRE)) return true;
	bool ready = false;
	lck_mtx_lock(&darwin_lock);
	if (darwin_streaming && darwin_open && ring)
		for (int i = 0; i < RING; i++)
			if (place[i].state == PLACE_READY && place[i].sequence > darwin_given) ready = true;
	lck_mtx_unlock(&darwin_lock);
	return ready;
}

static int
venus_sensor_input(uint8_t *dst, uint32_t size, uint32_t index)
{
	if (index != venus_camera.frames || index >= VENUS_BENCHMARK_MAX ||
	    !__atomic_load_n(&venus_camera.running,__ATOMIC_ACQUIRE)) return VENUS_HFI_INVALID;
	lck_mtx_lock(&darwin_lock);
	int b = -1;
	if (darwin_streaming && darwin_open && ring && !session_stopping()) {
		for (int i = 0; i < RING; i++)
			if (place[i].state == PLACE_READY && place[i].sequence > darwin_given &&
			    (b < 0 || place[i].sequence > place[b].sequence)) b = i;
	}
	if (b < 0) {
		lck_mtx_unlock(&darwin_lock);
		return VENUS_HFI_AGAIN;
	}
	place[b].state = PLACE_READING;
	darwin_readers++;
	uint64_t seq = place[b].sequence, ns = 0;
	darwin_given = seq;
	absolutetime_to_nanoseconds(place[b].time,&ns);
	vm_offset_t at = ring + (uint64_t)b * ring_place_bytes;
	uint32_t bytes = ring_frame_bytes;
	lck_mtx_unlock(&darwin_lock);
	uint64_t start = now_us();
	/* The initial ring flush precedes DMA. The private CPU reader never
	 * writes RAW. Round each crop out to whole cache lines. IMX481
	 * uses the full height. Keep the aligned IMX586 window unchanged. */
	uint32_t stride = RAW10_STRIDE(darwin_mode->width);
	if (bytes >= darwin_mode->height * stride) {
		if (venus_camera.source == VENUS_RAW_IMX586)
			darwin_cache_invalidate(at+372*stride,at+2624*stride);
		else if (venus_camera.source == VENUS_RAW_S5K3T1)
			darwin_cache_invalidate(at+240*stride,at+1700*stride);
		else
			darwin_cache_invalidate(at,at+2608*stride);
	}
	bool ok = venus_raw_nv12(dst,size,(const uint8_t *)at,bytes,stride,venus_camera.source);
	lck_mtx_lock(&darwin_lock);
	if (place[b].state == PLACE_READING) place[b].state = PLACE_READY;
	else ok = false;
	darwin_last_read = darwin_ms();
	if (ok && darwin_open && darwin_streaming && !session_stopping())
		darwin_thermal_camera(true);
	if (!--darwin_readers) wakeup(&darwin_readers);
	lck_mtx_unlock(&darwin_lock);
	/* A cold OSM transition can take longer than the first 15 frames.
	 * Prime the ISP and its thermal heartbeat until the guarded rate
	 * is confirmed. Never discard an input after recording starts. */
	if (ok && !index && (seq <= 15 ||
	    (venus_camera.clock_requested && !darwin_thermal_camera_ready()))) {
		if (seq < 80) return VENUS_HFI_AGAIN;
		say("venus-sensor: clock readiness timeout\n");
		return VENUS_HFI_INVALID;
	}
	if (!ok || seq <= venus_camera.last || !ns ||
	    (index && ns/1000 <= venus_camera.cp_us[index-1])) return VENUS_HFI_CORRUPT;
	uint64_t elapsed = now_us()-start;
	if (elapsed > venus_camera.worst) venus_camera.worst = elapsed;
	if (index) venus_camera.skipped += seq - venus_camera.last - 1;
	else venus_camera.first = seq;
	venus_camera.last = seq;
	venus_camera.cp_us[index] = ns/1000;
	venus_camera.frames++;
	if (!index || (index+1)%300 == 0)
		say("venus-sensor: %s frames=%u seq=%llu skipped=%llu isp_max_us=%llu\n", hw->chip, index+1,
		    (unsigned long long)seq, (unsigned long long)venus_camera.skipped,
		    (unsigned long long)venus_camera.worst);
	return VENUS_HFI_OK;
}

/* Data is appended to the boot-time export reservation, never into a DMA
 * ring. Copy before FTB reuse. All records have explicit lengths. */
static bool
venus_sensor_store(const uint8_t *p, uint32_t size, uint32_t frame, uint64_t arrival)
{
	if (!p || !size || frame != venus_camera.written || frame >= venus_camera.frames ||
	    venus_camera.bytes > keep_bytes || (uint64_t)size+24 > keep_bytes-venus_camera.bytes ||
	    arrival < venus_camera.cp_us[frame]) return false;
	const uint64_t row[3] = {size | ((uint64_t)frame << 32), venus_camera.cp_us[frame], arrival};
	uint8_t *out = (uint8_t *)keep + venus_camera.bytes;
	memcpy(out,row,sizeof(row));
	memcpy(out+sizeof(row),p,size);
	venus_camera.bytes += sizeof(row)+size;
	venus_camera.written++;
	return true;
}

static bool
venus_sensor_end(bool complete)
{
	if (!venus_camera.started) return false;
	lck_mtx_lock(&darwin_lock);
	darwin_open = false;
	lck_mtx_unlock(&darwin_lock);
	uint64_t start = now_us();
	while (__atomic_load_n(&venus_camera.running,__ATOMIC_ACQUIRE) &&
	    now_us()-start < (session_stopping() ? 650000u : 3000000u))
		sleep_ms(1);
	if (__atomic_load_n(&venus_camera.running,__ATOMIC_ACQUIRE) || !venus_camera.ok) return false;
	say("venus-sensor: idle=1 frames=%u written=%u skipped=%llu late=%llu odd=%u\n",
	    venus_camera.frames, venus_camera.written, (unsigned long long)venus_camera.skipped,
	    (unsigned long long)darwin_writes_late, darwin_odd_frames);
	if (!complete || !venus_camera.frames || venus_camera.written != venus_camera.frames ||
	    loader_recording[0] || !kvtophys(keep)) return false;
	const uint32_t format[4] = {1280,720,venus_camera.written,venus_camera.source};
	memcpy((void *)keep,"VNSAVC01",8);
	memcpy((void *)(keep+8),format,sizeof(format));
	memcpy((void *)(keep+24),&venus_camera.bytes,8);
	darwin_cache_clean(keep,keep+venus_camera.bytes);
	loader_recording[2] = keep;
	loader_recording[1] = venus_camera.bytes;
	darwin_barrier();
	loader_recording[0] = kvtophys(keep);
	darwin_cache_clean((uintptr_t)loader_recording,(uintptr_t)loader_recording+16);
	say("venus-sensor: export=%llu source=%u\n",(unsigned long long)venus_camera.bytes,venus_camera.source);
	return true;
}
#endif
