/* RX2 command gate for the RAM-only resident installer. Do not boot or
 * execute downloaded bytes. No command supplies an LBA, size or digest. */
static unsigned ri_index;
static uint64_t ri_downloaded;
static int ri_locked;

static const char *ri_failure(efi_status st)
{
	switch (st) {
	case RI_GPT:       return "LUN or GPT mismatch";
	case RI_NOT_EMPTY: return "target nonzero or unreadable";
	case RI_BODY:      return "stored body mismatch, header withheld";
	case RI_DIGEST:    return "staged SHA256 mismatch";
	case RI_WRITE:     return "WRITE10 FUA failed";
	case RI_FLUSH:     return "cache flush failed";
	case RI_READBACK:  return "readback SHA256 mismatch";
	default:           return "OpenDuet refused request";
	}
}

static void ri_submit(const char *cmd)
{
	char expected[40];
	uint64_t bytes = ri_downloaded;
	ri_downloaded = 0;
	staged_data = NULL;
	staged_len = 0;
	format_into(expected, sizeof(expected), "oem resident-write %u", ri_index);
	if (ri_locked || ri_index >= RI_COUNT || !str_eq(cmd, expected)) {
		fb_reply("FAIL", "out of order or locked");
		return;
	}
	if (bytes != ri_size(ri_index)) {
		fb_reply("FAIL", "stage one complete expected piece");
		return;
	}
	ri_locked = 1;
	efi_block_io *d = partition_named("darwin");
	if (!PLAT || !str_eq(PLAT->name, "cepheus") || !d || !d->media || d->media->read_only ||
	    !d->media->logical || d->media->block_size != RI_BLOCK || d->media->last_block != CEPHEUS_DARWIN_BLOCKS - 1 ||
	    !d->write_blocks || !d->read_blocks || bytes > sizeof(block_buffer)) {
		fb_reply("FAIL", "Mi 9 darwin target unavailable");
		return;
	}
	wdt_pet();
	uint64_t lba = ri_lba(ri_index);
	/* The only writable EFI handle performs its own FUA, flush and SHA256
	 * readback synchronously. Independently compare every byte in RX2. */
	efi_status st = d->write_blocks(d, d->media->media_id, lba, bytes, (void *)PAYLOAD_BASE);
	wdt_pet();
	if (st) {
		fb_reply("FAIL", ri_failure(st));
		return;
	}
	if (d->read_blocks(d, d->media->media_id, lba, bytes, block_buffer) ||
	    memcmp(block_buffer, (const void *)PAYLOAD_BASE, bytes)) {
		fb_reply("FAIL", "RX2 byte readback mismatch");
		return;
	}
	ri_index++;
	ri_locked = 0;
	fb_reply("OKAY", "");
}

/* Return true if a command has been handled or rejected. The unmodified
 * command parser below receives only the ordinary read/transport subset. */
static int ri_command(const char *cmd, int busy)
{
	if (str_eq(cmd, "getvar:resident-id")) {
		fb_reply("OKAY", RI_ID);
	} else if (str_eq(cmd, "getvar:resident-next")) {
		char index[16];
		format_into(index, sizeof(index), "%u", ri_index);
		fb_reply("OKAY", ri_locked ? "locked" : ri_index >= RI_COUNT ? "done" : index);
	} else if (busy) {
		fb_reply("FAIL", "kernel active");
	} else if (starts_with(cmd, "oem resident-write ")) {
		ri_submit(cmd);
	} else if (starts_with(cmd, "download:")) {
		ri_downloaded = 0;
		if (ri_locked || ri_index >= RI_COUNT || download_to_ramdisk || dsu_patch_data)
			fb_reply("FAIL", "download unavailable");
		else return 0;
	} else if (starts_with(cmd, "getvar:") || str_eq(cmd, "upload") ||
	           starts_with(cmd, "oem gpt ") || starts_with(cmd, "oem darwin-read ") ||
	           starts_with(cmd, "oem read ") || str_eq(cmd, "oem log") || str_eq(cmd, "oem ufs") ||
	           str_eq(cmd, "reboot") || str_eq(cmd, "oem reboot") || str_eq(cmd, "reboot-bootloader")) {
		return 0;
	} else {
		fb_reply("FAIL", "resident installer only");
	}
	return 1;
}
