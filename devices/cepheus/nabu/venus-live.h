/* One hardware lease at a time. Never hand a pending mapping to a
 * different sensor, or free it while the IOMMU may still reference it. */
static struct venus_smmu_token venus_stream;
static struct venus_cc venus_clocks;
static struct venus_boot venus_controller;
static struct venus_pas venus_firmware;

static bool venus_pil_claim(void);

/* Only the serialized owner may cross this boundary. In particular a
 * successful END_DONE is insufficient to recycle the encoder: the pool
 * checks its original session and UC pointer while being detached. Leave
 * the SMMU generation counters intact across cycles. */
static bool
venus_live_idle(void)
{
	return !venus_dma_unconfirmed && venus_pas_idle(&venus_firmware) &&
	    !venus_controller.owner && !venus_controller.touched && !venus_controller.hfi.base &&
	    !venus_controller.wrapper && !venus_controller.ic && !venus_controller.cs &&
	    !venus_stream.generation && !venus_np_token.generation &&
	    venus_nc_detached() && !venus_np.owner && !venus_np.active && !venus_np.sync_needed &&
	    !venus_nc.base && !venus_nc.changed && !venus_nc.owner && !venus_nc.ready &&
	    !venus_persist.table && !venus_persist.uncertain && !venus_cp_hold.owner &&
	    !venus_cp_hold.uncertain && !venus_cp_hold.shared && !venus_cp_hold.exclusive &&
	    !venus_buffers.self && !venus_pages && !venus_data && !venus_clocks.held &&
	    !venus_crypto.owned && !venus_crypto.held && !venus_path.held && !venus_path.uncertain;
}

/* Return whether resources can be released, even when boot failed. */
static bool
venus_try_pas(struct venus_smmu_token *t, uint8_t *uc, bool claim, bool powered, uint32_t stage, uint64_t *tables)
{
	struct venus_boot *b = &venus_controller;
	struct venus_pas *p = &venus_firmware;
	if (!claim || !powered || leaving || !venus_pas_idle(p) ||
	    !venus_smmu_confirm(t) || !venus_pil_claim()) return true;
	bool crypto = venus_crypto_hold();
	bool cp = crypto && stage >= 11;
	bool attached = cp && venus_cp_open(t);
	if (cp) say("venus-cp: ready=%u uncertain=%u\n", (unsigned)attached, (unsigned)venus_persist.uncertain);
	if (venus_persist.uncertain) return false;
	bool prepared = crypto && (!cp || attached) && venus_boot_prepare(b, uc, t);
	struct venus_pas_lease l = {
		.base = CEPH_VENUS_PIL_BASE, .bytes = CEPH_VENUS_PIL_BYTES,
		.rx2_reserved = claim, .pas_exclusive = claim && !venus_matches && venus_pas_idle(p),
		.power_ready = powered, .pil_bw = venus_path.held == 2 && !venus_path.uncertain,
		.crypto_bw = crypto, .smmu_ready = prepared && venus_smmu_confirm(t),
		.cp_ranges_verified = claim
	};
	say("venus-pas: prepared=%u crypto=%u ready=%u\n", (unsigned)prepared,
	    (unsigned)crypto, (unsigned)venus_pas_ready(&l));
	bool running = prepared && !leaving && venus_pas_start(p, &l);
	say("venus-pas: running=%u state=%u operation=%#llx rc=%d answer=%#llx\n",
	    (unsigned)running, (unsigned)p->state, (unsigned long long)p->operation,
	    p->status, (unsigned long long)p->answer);
	bool hfi = running && venus_boot_start(b,t);
	say("venus-live: ready=%u sent=%u done=%u encoders=%#x hw_encoded=0\n",
	    (unsigned)b->ready, (unsigned)b->sent, (unsigned)hfi, b->encoder_mask);
	if (hfi && stage >= 4) {
		bool closed = venus_run(b,t,p,stage,tables);
		if (stage == 21) venus_dev_retire(closed);
		say("venus-avc: closed=%u\n", (unsigned)closed);
	}
	/* Never detach on a stale pre-start idle snapshot. A failed
	 * ABORT leaves the entire lease pinned until the RAM boot ends. */
	if (venus_dma_unconfirmed || __atomic_load_n(&venus_camera.running,__ATOMIC_ACQUIRE)) {
		say("venus-pas: active DMA not excluded, lease retained\n");
		return false;
	}
	if (running) (void)venus_pas_stop(p);
	bool idle = venus_pas_idle(p);
	bool wrapper = idle && venus_boot_restore(b, idle);
	bool persist = wrapper && (!cp || venus_cp_close());
	bool restored = persist && venus_crypto_release();
	if (!restored)
		say("venus-pas: restore wrapper=%u persist=%u uncertain=%u\n",
		    (unsigned)wrapper, (unsigned)persist, (unsigned)venus_persist.uncertain);
	say("venus-pas: idle=%u shutdown_rc=%d answer=%#llx restored=%u\n",
	    (unsigned)idle, p->shutdown_status, (unsigned long long)p->shutdown_answer, (unsigned)restored);
	return restored;
}

static bool
venus_config_path(const struct venus_active *a)
{
	/* Hardware already has large, valid active requests on the five
	 * APPS -> VENUS_CFG nodes. Check the effective bandwidth incl. IB
	 * against the configuration client, without re-voting for peers. */
	static const unsigned min_units[] = {1,1,1,1,50};
	if (a->levels != 7 || a->raw[0] != 6 || a->raw[1] != 4 ||
	    a->raw[2] != 5 || a->mmcx[5] != 256) return false;
	for (unsigned i = 0; i < 5; i++) {
		uint32_t w = a->raw[i+3];
		if ((w >> 28) != 2 || (w & 0x3fff) < min_units[i]) return false;
	}
	return true;
}

static void
venus_cc_report(const struct venus_cc_snapshot *p)
{
	say("venus-cc: ahb=%#x gxo=%#x xo=%#x gdsc=%#x/%#x/%#x\n",
	    p->gcc_ahb, p->gcc_xo, p->xo, p->gdsc[0], p->gdsc[1], p->gdsc[2]);
	say("venus-cc: cmd=%#x cfg=%#x mode=%#x status=%#x op=%#x user=%#x\n",
	    p->cmd, p->cfg, p->mode, p->status, p->opmode, p->user);
	say("venus-cc: branch=%#x/%#x/%#x/%#x/%#x/%#x/%#x idle=%u ready=%u\n", p->branch[0],
	    p->branch[1], p->branch[2], p->branch[3], p->branch[4], p->branch[5], p->branch[6],
	    (unsigned)p->idle, (unsigned)p->ready);
}

#include <pexpert/device_tree.h>
static bool
venus_pil_claim(void)
{
	DTEntry chosen;
	const void *value = NULL;
	unsigned length = 0;
	static const uint64_t claim[] = {0x97600000, 0x500000, 9, 1};
	return SecureDTLookupEntry(NULL, "/chosen", &chosen) == kSuccess &&
	    SecureDTGetProperty(chosen, "venus-pil", &value, &length) == kSuccess &&
	    length == sizeof(claim) && value && !memcmp(value, claim, length);
}

static bool
venus_live(const struct venus_active *a, uint32_t stage, vm_offset_t tables, vm_offset_t scratch)
{
	struct venus_cc *cc = &venus_clocks;
	struct venus_smmu_token *t = &venus_stream;
	if (!stage || (stage > 4 && stage < 11) || stage > 21 || !gcc || !venus_config_path(a) || cc->held || t->generation ||
	    !tables || !scratch || venus_matches || !venus_unused || leaving) return true;
	/* ml_io_map creates a permanent mapping. Reuse this one aperture. */
	static vm_offset_t video;
	if (!video) video = ml_io_map(0x0ab00000, 0x1000);
	if (!video) return true;
	unsigned level = a->mmcx[a->raw[2]];
	bool claim = venus_pil_claim();
	bool crypto_ready = venus_crypto_read();
	say("venus-live: crypto_snapshot=%u\n", (unsigned)crypto_ready);
	say("venus-live: stage=%u mmcx=%u gcc_before=%#x/%#x claim=%u\n", stage, level,
	    rd(gcc + VCC_AHB), rd(gcc + VCC_GXO), (unsigned)claim);
	bool access = venus_cc_access(cc, gcc, video, level, true);
	venus_cc_report(&cc->before);
	struct venus_cc_snapshot again = {0};
	bool idle = access && cc->before.idle && vcc_read_access(cc,&again,level,true) &&
	    again.idle && !memcmp(&again, &cc->before, sizeof(again));
	bool nc = idle && claim && stage >= 4;
	bool memory = stage < 4 || (nc && venus_nc_enter((uint8_t *)scratch, (uint64_t *)tables));
	if (stage >= 4) say("venus-avc: nc=%u\n", (unsigned)memory);
	bool attached = idle && memory && venus_smmu_attach(t, (uint64_t *)tables, (uint8_t *)scratch, idle);
	bool confirmed = attached && venus_smmu_confirm(t) &&
	    (!nc || venus_nc_check(t, (const volatile uint32_t *)scratch, VENUS_HFI_SHARED_BYTES));
	say("venus-smmu: idle=%u attach=%u confirmed=%u slot=%u context=%u\n",
	    (unsigned)idle, (unsigned)attached, (unsigned)confirmed, t->slot, t->bank);
	bool armed = false;
	if (confirmed && stage >= 2 && claim && !leaving) {
		cc->stream = stage >= 5;
		bool votes = venus_mm(true, a, cc->stream);
		bool checked = votes && venus_smmu_confirm(t);
		say("venus-live: voted=%u reconfirmed=%u\n", (unsigned)votes, (unsigned)checked);
		if (checked && vcc_read_access(cc,&again,level,true)) {
			venus_cc_report(&again);
			armed = venus_cc_enable(cc, level, true);
			say("venus-cc: step=%u retention_ignored=%#x\n",
			    (unsigned)cc->step, (unsigned)cc->retention_ignored);
			say("venus-cc: cal_lock=%#x run_lock=%#x auto_gates=%#x ahb_unconfirmed=%u\n",
			    cc->cal_lock, cc->run_lock, (unsigned)cc->auto_gates, (unsigned)cc->ahb_unconfirmed);
			if (!armed) venus_cc_report(&cc->checked);
		}
		say("venus-cc: on=%u held=%u fault=%#x value=%#x\n",
		    (unsigned)armed, (unsigned)cc->held, cc->fault_reg, cc->fault_value);
		if (armed && cc->stream)
			say("venus-cc: stream=1 iris_mhz=240 mm=%#x\n", venus_path.request);
		if (armed)
			say("venus-cc: cmd=%#x cfg=%#x pll=%#x gdsc=%#x/%#x/%#x\n",
			    rd(video+VCC_CMD), rd(video+VCC_CFG), rd(video+VCC_MODE), rd(video+0x814),
			    rd(video+0x874), rd(video+0x8b4));
	}
	/* A voted AHB can report CLK_OFF clear with no readable enable
	 * bit. Check the actual target twice before allowing PAS. */
	bool wrapper_ok = false;
	if (armed && !leaving && venus_smmu_confirm(t)) {
		vm_offset_t w = ml_io_map_unmappable(VB_WR, VB_PAGE, VM_WIMG_IO);
		if (w) {
			uint32_t hw = rd(w + VB_VERSION);
			spin_us(2);
			uint32_t second = rd(w + VB_VERSION);
			wrapper_ok = hw && hw != ~0u && hw == second;
			say("venus-live: wrapper=%#x repeat=%#x verified=%u\n", hw, second, (unsigned)wrapper_ok);
			ml_io_unmap(w, VB_PAGE);
		}
	}
	if (stage >= 3 && armed && wrapper_ok && crypto_ready &&
	    !venus_try_pas(t, (uint8_t *)scratch, claim, armed, stage, (uint64_t *)tables)) return false;
	/* All domains were off on entry. PAS is idle again before detach. */
	bool released = !t->generation || venus_smmu_detach(t, idle);
	bool dropped = released && (stage < 5 || venus_drop_buffers((uint64_t *)tables));
	if (stage >= 5) say("venus-avc: pool_released=%u\n", (unsigned)dropped);
	bool attr = dropped && (!nc || venus_nc_exit());
	if (nc) say("venus-avc: nc_restored=%u\n", (unsigned)attr);
	bool restored = released && (!cc->held || venus_cc_off(cc));
	if (restored && (venus_path.held || venus_path.uncertain)) restored = venus_mm(false, a, cc->stream);
	restored = restored && attr && venus_live_idle();
	if (restored) {
		memset(&venus_encoder, 0, sizeof(venus_encoder));
		memset(&venus_reply, 0, sizeof(venus_reply));
		memset(&venus_measure, 0, sizeof(venus_measure));
		memset(&venus_controller, 0, sizeof(venus_controller));
	}
	say("venus-live: detached=%u restored=%u fault=%#x value=%#x retained=%u\n",
	    (unsigned)released, (unsigned)restored, cc->fault_reg, cc->fault_value, (unsigned)!restored);
	return restored;
}
