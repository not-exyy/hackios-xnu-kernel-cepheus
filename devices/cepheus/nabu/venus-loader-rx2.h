/* Require OpenDuet's verified DT handoff and a single, exact, unmapped EFI
 * reservation. A generic EFI hole or a boot argument confers no ownership.
 * Only the first kernel in a fresh RX2 boot can inherit the reservation. */
static int
venus_loader_claim(uint8_t *buf, uint64_t capacity, uint64_t base, uint64_t length)
{
	static int consumed;
	static const efi_guid guid = VP_EFI_GUID;
	unsigned found = 0, reserved = 0;
	uint64_t size = capacity, key, stride;
	uint32_t version;
	if (consumed) return 0;
	consumed = 1;
	if (!PLAT || !str_eq(PLAT->name,"cepheus") || !ST->tables || ST->nr_tables > 128 ||
	    !length || base > UINT64_MAX - length || (base < 0x97b00000ull && base + length > 0x97600000ull))
		return 0;
	for (uint64_t i = 0; i < ST->nr_tables; i++) {
		if (memcmp(&ST->tables[i].guid,&guid,sizeof(guid))) continue;
		const void *tag = ST->tables[i].table;
		if (++found != 1 || !tag || memcmp(tag,venus_loader_tag,sizeof(venus_loader_tag))) return 0;
	}
	if (found != 1 || EFI_ERROR(BS->get_memory_map(&size, buf, &key, &stride, &version)) ||
	    version != 1 || size > capacity || stride < sizeof(efi_memory_descriptor) ||
	    stride % 8 || size % stride) return 0;
	for (uint64_t at = 0; at < size; at += stride) {
		efi_memory_descriptor d;
		memcpy(&d,buf+at,sizeof(d));
		if (!d.pages || (d.phys_start & 4095) || d.pages > (UINT64_MAX - d.phys_start) / 4096) return 0;
		if (d.phys_start + 4096 * d.pages <= 0x97600000ull || d.phys_start >= 0x97b00000ull) continue;
		if (++reserved != 1 || d.type != 0 || d.phys_start != 0x97600000ull || d.pages != 1280 ||
		    d.virt_start || d.attribute) return 0;
	}
	return reserved == 1;
}
