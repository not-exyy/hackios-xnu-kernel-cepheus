/* EFI_CONFIGURATION_TABLE and PI EFI_HOB_GENERIC_HEADER, GUID_EXTENSION and
 * END_OF_HOB_LIST. Only the public HOB-list table pointer is followed. */
struct handoff_header {
    uint16_t type, length;
    uint32_t reserved;
};
_Static_assert(sizeof(struct handoff_header) == 8 && sizeof(efi_guid) == 16, "PI HOB ABI");

struct handoff_scan {
    _Alignas(8) uint8_t map[65536];
    uint64_t size, stride;
    efi_guid ids[256];
    unsigned tables, hobs, extensions;
};

static uint64_t
handoff_end(const struct handoff_scan *scan, uintptr_t start)
{
    for (uint64_t off = 0; off < scan->size; off += scan->stride) {
        efi_memory_descriptor d;
        memcpy(&d, scan->map + off, sizeof(d));
        /* Allocated loader/boot/runtime data, ACPI reclaim or NVS. Exclude
         * device, reserved, free and read-protected memory. */
        if ((d.type != 2 && d.type != 4 && d.type != 6 && d.type != 9 && d.type != 10) ||
            (d.attribute & 0x2000) || (d.phys_start & 4095) ||
            d.pages > (UINT64_MAX - d.phys_start) / 4096)
            continue;
        uint64_t end = d.phys_start + d.pages * 4096;
        if (start >= d.phys_start && start < end)
            return end;
    }
    return 0;
}

static const char *
handoff_walk(struct handoff_scan *scan, uintptr_t addr)
{
    uint64_t end = handoff_end(scan, addr);
    if (!addr || (addr & 7) || end <= addr)
        return "HOB list outside allocated EFI data";
    while (scan->hobs < 2048 && end - addr >= sizeof(struct handoff_header)) {
        struct handoff_header h;
        memcpy(&h, (const void *)addr, sizeof(h));
        if (h.reserved || h.length < 8 || (h.length & 7) || h.length > end - addr)
            return "invalid HOB header or length";
        if (scan->hobs == 0 && (h.type != 1 || h.length != 56))
            return "missing PI handoff header";
        if (scan->hobs && h.type == 1)
            return "duplicate PI handoff header";
        ++scan->hobs;
        if (h.type == 0xffff)
            return h.length == 8 ? NULL : "invalid end HOB";
        if (h.type == 4) {
            if (h.length < 24 || scan->tables + scan->extensions >= 256)
                return "invalid or too many GUID HOBs";
            memcpy(&scan->ids[scan->tables + scan->extensions++], (const void *)(addr + 8), 16);
        }
        addr += h.length;
    }
    return "no end HOB inside descriptor and count limit";
}

static void
handoff_format(const efi_guid *guid, char out[37])
{
    static const uint8_t order[16] = {3,2,1,0,5,4,7,6,8,9,10,11,12,13,14,15};
    static const char hex[] = "0123456789abcdef";
    const uint8_t *bytes = (const uint8_t *)guid;
    unsigned pos = 0;
    for (unsigned i = 0; i < 16; ++i) {
        if (i == 4 || i == 6 || i == 8 || i == 10)
            out[pos++] = '-';
        uint8_t value = bytes[order[i]];
        out[pos++] = hex[value >> 4];
        out[pos++] = hex[value & 15];
    }
    out[pos] = 0;
}

static void
handoff_query(void)
{
    static struct handoff_scan scan;
    static const efi_guid hob_list = {0x7739f24c, 0x93d7, 0x11d4,
        {0x9a,0x3a,0x00,0x90,0x27,0x3f,0xc1,0x4d}};
    if (!PLAT || !str_eq(PLAT->name, "cepheus") || running_live || cores_left_on ||
        !str_eq(last_result, "idle")) {
        fb_reply("FAIL", "requires idle quiescent cepheus");
        return;
    }
    uint64_t key = 0;
    uint32_t version = 0;
    scan.size = sizeof(scan.map);
    scan.stride = 0;
    scan.tables = scan.hobs = scan.extensions = 0;
    if (BS->get_memory_map(&scan.size, scan.map, &key, &scan.stride, &version) ||
        !scan.size || scan.size > sizeof(scan.map) || version != 1 ||
        scan.stride < sizeof(efi_memory_descriptor) || scan.size % scan.stride) {
        fb_reply("FAIL", "invalid EFI memory map");
        return;
    }
    uintptr_t addr = (uintptr_t)ST->tables;
    uint64_t end = handoff_end(&scan, addr);
    if (ST->nr_tables > 128 || (ST->nr_tables && (!addr || (addr & 7) || end <= addr ||
        ST->nr_tables > (end - addr) / sizeof(*ST->tables)))) {
        fb_reply("FAIL", "invalid configuration table range");
        return;
    }
    uintptr_t list = 0;
    for (; scan.tables < ST->nr_tables; ++scan.tables) {
        const efi_guid *id = &ST->tables[scan.tables].guid;
        scan.ids[scan.tables] = *id;
        if (!memcmp(id, &hob_list, sizeof(*id))) {
            if (list || !ST->tables[scan.tables].table) {
                fb_reply("FAIL", "duplicate or null HOB-list table");
                return;
            }
            list = (uintptr_t)ST->tables[scan.tables].table;
        }
    }
    const char *error = list ? handoff_walk(&scan, list) : NULL;
    if (error) {
        fb_reply("FAIL", error);
        return;
    }
    unsigned total = scan.tables + scan.extensions;
    if (log_len >= sizeof(log_buf) || sizeof(log_buf) - log_len < 4096 + total * 52u) {
        fb_reply("FAIL", "insufficient loader log space");
        return;
    }
    for (unsigned i = 0; i < total; ++i) {
        char guid[37];
        handoff_format(&scan.ids[i], guid);
        print("handoff: %s %s\n", i < scan.tables ? "table" : "hob", guid);
    }
    char result[60];
    format_into(result, sizeof(result), "tables=%d hobs=%d guid_hobs=%d",
                (uint64_t)scan.tables, (uint64_t)scan.hobs, (uint64_t)scan.extensions);
    fb_reply("OKAY", result);
}
