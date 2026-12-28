/* One polled session. No camera device, IRQ or user memory is shared. */
#ifndef CEPHEUS_VENUS_RUN_H
#define CEPHEUS_VENUS_RUN_H
static struct venus_benchmark venus_measure;
static struct venus_session venus_encoder;
static struct venus_hfi_reply venus_reply;
static bool venus_dma_unconfirmed;
static struct venus_cadence venus_rate;

static void
venus_notify(struct venus_boot *b, uint32_t kick)
{
	if (kick) {
		darwin_barrier();
		venus_boot_write(b->ic + VB_SOFT, VB_H2A);
	}
}

static bool
venus_debug_drain(struct venus_boot *b)
{
	for (unsigned i = 0; i < 4; i++) {
		uint32_t kick = 0;
		int rc = venus_hfi_receive(&b->hfi, VENUS_HFI_DBG, b->rx, sizeof(b->rx), &kick);
		if (rc == VENUS_HFI_AGAIN) break;
		if (rc) {
			/* The diagnostic ring is lossy. Skip a malformed batch only
			 * on DBG, and only up to the verified producer position.
			 * Never advance CMD or MSG on a malformed packet. */
			struct hfi_ring dbg;
			if (hfi_ring_open(&b->hfi, VENUS_HFI_DBG, &dbg) ||
			    dbg.read == dbg.write) return false;
			if (b->debug++ < 10)
				say("venus-boot: bad dbg rc=%d read=%u write=%u bytes=%u\n",
				    rc, dbg.read, dbg.write, dbg.data[dbg.read]);
			hfi_barrier();
			dbg.header[Q_RX] = 0;
			dbg.header[Q_READ] = dbg.write;
			hfi_barrier();
			venus_notify(b, dbg.header[Q_TX] == 1);
			break;
		}
		venus_notify(b, kick);
		if (b->rx[0] > 24 && b->rx[1] == VENUS_HFI_SYS_DEBUG && b->debug++ < 10)
			venus_boot_text("debug", (const volatile uint8_t *)(b->rx+6), b->rx[0]-24);
	}
	return true;
}

static void
venus_trace_requirements(const struct venus_hfi_reply *r)
{
	for (unsigned i = 0; i < 13; i++) {
		if (!(r->present & (1u << i))) continue;
		const struct venus_hfi_requirement *q = &r->req[i];
		say("venus-avc: type=%u size=%u region=%u min=%u host=%u count=%u contiguous=%u align=%u\n",
		    i, q->bytes, q->region, q->minimum, q->min_host, q->actual, q->contiguous, q->alignment);
	}
}

/* Abort only a live session over a functioning transport. Process any
 * earlier completions without reusing DMA memory until PAS is quiescent. */
static bool
venus_abort_live(struct venus_boot *b, struct venus_smmu_token *t, uint32_t session)
{
	struct venus_hfi_cmd cmd;
	struct venus_hfi_reply *r = &venus_reply;
	uint32_t kick = 0;
	if (!venus_boot_poll(b) || !(b->status & 1) || !venus_smmu_confirm(t) ||
	    venus_hfi_control(&cmd, session, VENUS_HFI_ABORT) ||
	    venus_hfi_send(&b->hfi, &cmd, &kick)) return false;
	venus_notify(b, kick);
	uint64_t start = now_us();
	for (unsigned i = 0; i < 12500 && now_us() - start < (session_stopping() ? 400000u : 1000000u); i++) {
		if (!venus_boot_poll(b) || !(b->status & 1)) break;
		int rc = venus_hfi_receive(&b->hfi, VENUS_HFI_MSG, b->rx, sizeof(b->rx), &kick);
		if (rc == VENUS_HFI_AGAIN) { sleep_us(80); continue; }
		if (rc) break;
		venus_notify(b, kick);
		if (b->rx[1] == VENUS_HFI_ABORT_DONE)
			return !venus_hfi_decode(r, b->rx, b->rx[0]) &&
			    r->session == session && !r->error;
	}
	return false;
}

/* Early PAS query on the same single owner as venus_boot_start. Always
 * quiesce PAS afterwards, including on malformed or missing replies. */
static bool
venus_run(struct venus_boot *b, struct venus_smmu_token *t, const struct venus_pas *p,
    uint32_t stage, uint64_t *tables)
{
	bool measure = stage >= 11;
	bool sensor = stage >= 15 && stage <= 20;
	bool app = stage == 21;
	bool long_capture = stage == 16 || stage == 18 || stage == 20;
	bool paced = stage == 13 || stage == 14 || sensor;
	int32_t peak = 0;
	uint64_t sampled = 0;
	bool isolate = stage == 11 || stage == 12;
	struct venus_session *s = &venus_encoder;
	struct venus_hfi_reply *r = &venus_reply;
	const struct venus_session_config cfg = { .queues_iova = VENUS_IOVA_FIRST, .session = 1,
	    .bitrate = 4000000, .core_mask = 1, .inputs = 8, .outputs = 8 };
	uint32_t kick = 0;
	int rc = venus_boot_poll(b) ? venus_session_adopt(s, b, t, p, &cfg, venus_nc_check, &kick) : VENUS_HFI_INVALID;
	say("venus-avc: adopt=%d ctrl=%#x irq=%#x cmd=%u/%u msg=%u/%u dbg=%u/%u\n", rc,
	    b->status, b->irq, b->hfi.base[84], b->hfi.base[85], b->hfi.base[98],
	    b->hfi.base[99], b->hfi.base[112], b->hfi.base[113]);
	if (rc) return false;
	venus_notify(b, kick);
	if (measure) {
		if (!venus_np.active || venus_np.owner != &venus_np_token || !venus_smmu_confirm(t))
			return false;
		s->cp_persist = true;
		struct venus_hfi_cmd prop;
		if (venus_hfi_error_log(&prop) || venus_hfi_send(&s->hfi, &prop, &kick)) return false;
		venus_notify(b, kick);
		if (venus_hfi_host_power(&prop) || venus_hfi_send(&s->hfi, &prop, &kick)) return false;
		venus_notify(b, kick);
		say("venus-avc: queued host_power=1 debug=0x18\n");
	}
	uint64_t begin = now_us(), last = begin;
	bool planned = false, measuring = false, reported = false;
	unsigned observed = 0;
	bool queued_outputs = false, first_input = true, logged_eos = false;
	/* The bridge expires an unused warm session via EOS. Leave time
	 * for setup and drain around that wait, separate from recording. */
	uint64_t budget = app ? VENUS_APP_IDLE_US + 10000000 : (stage == 14 || long_capture) ? 92000000 :
	    measure ? 15000000 : 4000000;
	unsigned poll = 0;
	for (unsigned steps = 0; steps < 1800000 && !leaving && !session_stopping(); steps++) {
		if (app && measuring && venus_measure.sent) {
			if (venus_dev_stalled(&venus_measure,now_us())) break;
		} else if (now_us()-begin >= budget) break;
		if (!venus_boot_poll(b) || !(b->status & 1) || !venus_debug_drain(b) ||
		    (!(poll++ & 255) && !venus_smmu_confirm(t))) break;
		if (measure && !s->expected && (unsigned)s->state != observed &&
		    (s->state == VENUS_LOAD || s->state == VENUS_START ||
		    (s->state == VENUS_RUNNING && !venus_measure.sent))) {
			observed = s->state;
			say("venus-avc: before phase=%u us=%llu\n", (unsigned)s->state, (unsigned long long)now_us());
			if (!app) sleep_ms(430);
		}
		if ((paced || app) && measuring && (!sampled || now_us()-sampled >= 250000)) {
			int32_t hot = -1;
			if (!darwin_thermal_venus_sample(&hot) || hot >= (sampled ? 700 : 620)) {
				say("venus-pace: thermal stop temp=%d\n", hot);
				break;
			}
			sampled = now_us();
			if (hot > peak) peak = hot;
		}
		unsigned before = s->state;
		uint32_t expected = s->expected;
		b->rx[0] = b->rx[1] = 0;
		rc = venus_session_step(s, b->rx, sizeof(b->rx), r, &kick);
		if (rc == VENUS_HFI_AGAIN && measuring &&
		    (s->state == VENUS_RUNNING || s->state == VENUS_DRAINING)) {
			kick = 0;
			if (!queued_outputs && s->state == VENUS_RUNNING) {
				unsigned filled = 0;
				for (unsigned j = cfg.inputs; j < cfg.inputs+cfg.outputs; j++)
					filled += !!venus_measure.outstanding[j];
				if (filled == cfg.outputs) {
					queued_outputs = true;
					say("venus-avc: queued=%u first_etb=pending us=%llu\n", filled, (unsigned long long)now_us());
					if (isolate) {
						say("venus-isolate: limit=%u input=%#x bytes=%u output=%#x\n",
						    venus_measure.limit, s->slot[0].iova, s->slot[0].bytes,
						    s->slot[cfg.inputs].iova);
					}
					if (!app) sleep_ms(430);
					if (!venus_boot_poll(b) || !venus_smmu_confirm(t)) break;
					if (app && !venus_dev_publish()) break;
					if (sensor && !venus_sensor_begin(stage)) {
						say("venus-sensor: rejected\n");
						break;
					}
					last = now_us();
					if (paced || app) continue; /* fresh TSENS check before ETB */
				}
			}
			if (app && queued_outputs && s->state == VENUS_RUNNING &&
			    venus_dev_poll(&venus_measure,now_us())) {
				last = now_us();
				continue;
			}
			rc = venus_benchmark_queue(&venus_measure, now_us(), &kick);
			if (!rc) {
				venus_notify(b, kick);
				if (isolate && venus_measure.draining && !logged_eos) {
					logged_eos = true;
					say("venus-isolate: eos_enqueued=1 frames=%u read=%u write=%u\n",
					    venus_measure.sent, b->hfi.base[VB_CMD_READ], b->hfi.base[VB_CMD_WRITE]);
				}
				if (s->next_tag == 2 || (first_input && venus_measure.sent)) {
					say("venus-avc: queued=%s read=%u write=%u\n", venus_measure.sent ? "etb" : "ftb",
					    b->hfi.base[VB_CMD_READ], b->hfi.base[VB_CMD_WRITE]);
					if (!venus_measure.sent) { if (!app) sleep_ms(430); }
					else {
						first_input = false;
						/* Observe the first frame before the drain command. */
						if (isolate) sleep_ms(500);
					}
				}
				last = now_us();
				continue;
			}
		}
		if (rc == VENUS_HFI_AGAIN) {
			if (now_us()-last > (sensor && !venus_measure.sent ? 4500000 : 2000000)) break;
			sleep_us(50);
			continue;
		}
		if (isolate && (!reported || b->rx[1] == VENUS_HFI_EMPTY_DONE) && (b->rx[1] == VENUS_HFI_EMPTY_DONE ||
		    b->rx[1] == VENUS_HFI_FILL_DONE || b->rx[1] == VENUS_HFI_EVENT))
			say("venus-isolate: rx=%#x bytes=%u rc=%d flags=%#x filled=%u in=%u out=%u iova=%#x\n",
			    b->rx[1], b->rx[0], rc, r->flags, r->filled, r->input_tag, r->output_tag, r->iova);
		if (rc || before != (unsigned)s->state || expected != s->expected)
			say("venus-avc: phase=%u next=%u expected=%#x cursor=%u rx=%#x bytes=%u rc=%d err=%#x\n",
			    before, (unsigned)s->state, s->expected, s->cursor, b->rx[1], b->rx[0], rc,
			    r->type ? r->error : 0);
		if (b->rx[1] == VENUS_HFI_PROPERTY) venus_trace_requirements(r);
		if (rc) {
			for (unsigned j = 0; j < 20 && j < b->rx[0]/4; j+=4)
				say("venus-avc: word=%u %#x %#x %#x %#x\n", j,
				    b->rx[j], b->rx[j+1], b->rx[j+2], b->rx[j+3]);
			break;
		}
		venus_notify(b, kick);
		last = now_us();
		if (s->state == VENUS_BIND) {
			planned = true;
			say("venus-avc: requirements=1 slots=%u 1280x720 fps_request=30\n", s->count);
			rc = measure ? venus_add_buffers(t,tables,s) : venus_session_close(s);
			if (rc) break;
			if (measure) {
				unsigned cp_count = 0;
				for (unsigned j = 0; j < s->count; j++) {
					const struct venus_slot *slot = &s->slot[j];
					if (slot->type == VENUS_HFI_PERSIST && slot->iova == VENUS_CP_IOVA &&
					    slot->bytes == VENUS_CP_BYTES) cp_count++;
					else if (slot->iova < VENUS_IOVA_FIRST) return false;
				}
				if (cp_count != 1 || !venus_cp_table(&venus_persist,false) ||
				    !venus_smmu_confirm(t)) break;
				say("venus-cp: persist=1 type=4 ns_slots=%u\n", s->count-1);
				if (!app) sleep_ms(430);
			}
		}
		if (measure && !measuring && s->state == VENUS_RUNNING) {
			rc = venus_benchmark_init(&venus_measure,&venus_buffers,s);
			if (rc) break;
			if (isolate) venus_measure.limit = stage - 11;
			venus_measure.paced = paced;
			if (stage == 14 || stage == 16) venus_measure.limit = VENUS_CADENCE_FRAMES;
			if (sensor) {
				venus_measure.paced = false; /* SOF provides the cadence. */
				if (long_capture) venus_rate.target = venus_measure.limit = 1831;
				venus_measure.available = venus_sensor_pending;
				venus_measure.source = venus_sensor_input;
				venus_measure.store = venus_sensor_store;
			}
			if (app) {
				venus_measure.streaming = true;
				venus_measure.available = venus_dev_pending;
				venus_measure.source = venus_dev_input;
				venus_measure.store = venus_dev_store;
			}
			measuring = true;
		} else if (measuring && !reported && r->type &&
		    (s->state == VENUS_RUNNING || s->state == VENUS_DRAINING || s->state == VENUS_EOS)) {
			unsigned prev = venus_measure.received;
			rc = venus_benchmark_receive(&venus_measure,r,now_us());
			/* Renew the app's spin budget only on verified VCL progress.
			 * The periodic SMMU checks retain their own poll counter. */
			if (app && !rc && prev != venus_measure.received) steps = 0;
			if (paced && !rc && prev != venus_measure.received) {
				if (!venus_cadence_add(&venus_rate, venus_measure.last_us)) break;
				if (venus_rate.count % 300 == 0)
					say("venus-pace: vcl=%u elapsed=%llu max_gap=%llu peak=%d\n",
					    venus_rate.count, (unsigned long long)(venus_rate.last_us-venus_rate.first_us),
					    (unsigned long long)venus_rate.max_gap_us, peak);
			}
			if (rc) break;
			if (venus_measure.eos) {
				reported = true;
				if (isolate) {
					planned = venus_measure.sent == venus_measure.limit &&
					    venus_measure.received == venus_measure.limit &&
					    venus_measure.idr == venus_measure.limit && logged_eos;
					say("venus-isolate: sent=%u ebd=%u vcl=%u idr=%u eos=1 ok=%u\n",
					    venus_measure.sent, venus_measure.returned, venus_measure.received,
					    venus_measure.idr, (unsigned)planned);
					sleep_ms(500);
				} else {
					planned = venus_benchmark_report(&venus_measure);
					/* A one-frame clip or a cancelled shutter can still
					 * complete EOS and END_DONE without a measurable FPS. */
					if (app && venus_measure.sent <= 1)
						planned = venus_measure.finish &&
						    venus_measure.received == venus_measure.sent &&
						    venus_measure.idr == venus_measure.sent;
					if (sensor) say("venus-sensor: wait_vcl=%u expired=%u\n",
					    venus_measure.wait_count, venus_measure.wait_expired);
					if (app) say("venus-app: peak=%d\n", peak);
					else say("venus-pace: samples=%u peak=%d minute_ok=%u\n", venus_rate.count, peak,
					    (unsigned)(planned && venus_cadence_ok(&venus_rate)));
				}
				if (venus_session_close(s)) break;
			}
		}

		if (s->state == VENUS_CLOSED) {
			bool complete = planned && (!measure || reported) && venus_smmu_confirm(t);
			if (sensor) complete = venus_sensor_end(complete) && complete;
			if (complete && !venus_boot_finish(b,t)) {
				say("venus-boot: failed to drain final interrupt before shutdown\n");
				return false;
			}
			return complete;
		}
	}
	if (sensor && venus_camera.started) (void)venus_sensor_end(false);
	if (measuring && !reported) {
		(void)venus_benchmark_report(&venus_measure);
		vm_offset_t cb = venus_map.cb;
		if (venus_np.active && venus_np.owner == &venus_np_token && venus_smmu_faults(venus_np.cb)) {
			vm_offset_t ncb = venus_np.cb;
			say("venus-cp: fault=%#x far=%#x:%#x syn=%#x sid=%#x\n",
			    venus_smmu_faults(ncb), venus_smmu_read(ncb + SMMU_CB_FAR + 4),
			    venus_smmu_read(ncb + SMMU_CB_FAR), venus_smmu_read(ncb + SMMU_CB_FSYNR0),
			    venus_smmu_read(venus_np.regs[VS_CBAR].address + 0x400) & 0xffffu);
		}
		if (venus_smmu_faults(cb))
			say("venus-avc: fault_sid=%#x\n",
			    venus_smmu_read(venus_map.regs[VS_CBAR].address + 0x400) & 0xffffu);
		say("venus-avc: fault=%#x far=%#x:%#x syn=%#x global=%#x\n",
		    venus_smmu_faults(cb), venus_smmu_read(cb + SMMU_CB_FAR + 4),
		    venus_smmu_read(cb + SMMU_CB_FAR), venus_smmu_read(cb + SMMU_CB_FSYNR0),
		    venus_smmu_read(smmu + SMMU_SGFSR));
		venus_boot_text("sfr", (const volatile uint8_t *)b->hfi.base + VENUS_HFI_QUEUE_BYTES + 4, 96);
	}
	say("venus-avc: stopped phase=%u rc=%d expect=%#x status=%#x cmd=%u/%u msg=%u/%u irq=%#x\n",
	    (unsigned)s->state, rc, s->expected, b->status, b->hfi.base[84], b->hfi.base[85],
	    b->hfi.base[98], b->hfi.base[99], b->irq);
	if (measuring && s->state != VENUS_CLOSED) {
		venus_dma_unconfirmed = !venus_abort_live(b,t,cfg.session);
		say("venus-avc: abort_done=%u sid=%#x\n", (unsigned)!venus_dma_unconfirmed,
		    venus_smmu_read(smmu + SMMU_SGFSYNR1));
		if (!app && !session_stopping()) sleep_ms(550);
	}
	return false;
}
#endif
