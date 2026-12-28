/* Mi 9 only. The builder prepends trusted lengths and SHA-256 digests.
 * Nothing from the on-disk manifest controls a destination, length, or entry point. */
#define RESIDENT_START (2042368ULL * 4096)
#define RESIDENT_END   (2091520ULL * 4096)
#define RESIDENT_CHUNK (2ULL << 20)

static uint32_t
resident_ror(uint32_t x, unsigned n)
{
    return (x >> n) | (x << (32 - n));
}

/* FIPS 180-4, SHA-256. RX2 has no hosted crypto or SIMD context. */
static void
resident_compress(uint32_t s[8], const uint8_t *p)
{
    static const uint32_t k[64] = {
        0x428a2f98,0x71374491,0xb5c0fbcf,0xe9b5dba5,0x3956c25b,0x59f111f1,0x923f82a4,0xab1c5ed5,
        0xd807aa98,0x12835b01,0x243185be,0x550c7dc3,0x72be5d74,0x80deb1fe,0x9bdc06a7,0xc19bf174,
        0xe49b69c1,0xefbe4786,0x0fc19dc6,0x240ca1cc,0x2de92c6f,0x4a7484aa,0x5cb0a9dc,0x76f988da,
        0x983e5152,0xa831c66d,0xb00327c8,0xbf597fc7,0xc6e00bf3,0xd5a79147,0x06ca6351,0x14292967,
        0x27b70a85,0x2e1b2138,0x4d2c6dfc,0x53380d13,0x650a7354,0x766a0abb,0x81c2c92e,0x92722c85,
        0xa2bfe8a1,0xa81a664b,0xc24b8b70,0xc76c51a3,0xd192e819,0xd6990624,0xf40e3585,0x106aa070,
        0x19a4c116,0x1e376c08,0x2748774c,0x34b0bcb5,0x391c0cb3,0x4ed8aa4a,0x5b9cca4f,0x682e6ff3,
        0x748f82ee,0x78a5636f,0x84c87814,0x8cc70208,0x90befffa,0xa4506ceb,0xbef9a3f7,0xc67178f2
    };
    uint32_t w[64], a=s[0], b=s[1], c=s[2], d=s[3], e=s[4], f=s[5], g=s[6], h=s[7];
    for (unsigned i = 0; i < 16; ++i, p += 4)
        w[i] = ((uint32_t)p[0] << 24) | ((uint32_t)p[1] << 16) | ((uint32_t)p[2] << 8) | p[3];
    for (unsigned i = 16; i < 64; ++i) {
        uint32_t x=w[i-15], y=w[i-2];
        w[i] = w[i-16] + (resident_ror(x,7) ^ resident_ror(x,18) ^ (x>>3))
             + w[i-7] + (resident_ror(y,17) ^ resident_ror(y,19) ^ (y>>10));
    }
    for (unsigned i = 0; i < 64; ++i) {
        uint32_t t = h + (resident_ror(e,6) ^ resident_ror(e,11) ^ resident_ror(e,25))
                   + ((e & f) ^ (~e & g)) + k[i] + w[i];
        uint32_t u = (resident_ror(a,2) ^ resident_ror(a,13) ^ resident_ror(a,22))
                   + ((a & b) ^ (a & c) ^ (b & c));
        h=g; g=f; f=e; e=d+t; d=c; c=b; b=a; a=t+u;
    }
    s[0]+=a; s[1]+=b; s[2]+=c; s[3]+=d; s[4]+=e; s[5]+=f; s[6]+=g; s[7]+=h;
}

static bool
resident_matches(const uint8_t *p, uint64_t size, const uint8_t hash[32])
{
    uint32_t s[8] = {0x6a09e667,0xbb67ae85,0x3c6ef372,0xa54ff53a,
                     0x510e527f,0x9b05688c,0x1f83d9ab,0x5be0cd19};
    uint8_t tail[128] = {0};
    uint64_t n = size;
    for (; n >= 64; n -= 64, p += 64) {
        if ((n & 0xfffff) < 64) wdt_pet();
        resident_compress(s, p);
    }
    memcpy(tail, p, n);
    tail[n] = 0x80;
    unsigned padded = n < 56 ? 64 : 128;
    for (unsigned i = 0; i < 8; ++i)
        tail[padded-1-i] = (uint8_t)((size * 8) >> (8*i));
    resident_compress(s, tail);
    if (padded == 128) resident_compress(s, tail + 64);
    for (unsigned i = 0; i < 32; ++i)
        if ((uint8_t)(s[i/4] >> (24 - 8*(i%4))) != hash[i]) return false;
    return true;
}

static bool
resident_gpt_ok(void)
{
    return gpt_snapshot_size == 5 * 4096 &&
        resident_matches(gpt_snapshot_data, gpt_snapshot_size, resident_gpt_hash);
}

static const char *
resident_read(uint64_t offset, uint64_t size)
{
    if (offset < RESIDENT_START || offset >= RESIDENT_END || size == 0 ||
        size > RESIDENT_CHUNK || size > RESIDENT_END - offset || ((size | offset) & 4095))
        return "outside resident window";
    wdt_pet();
    /* RX2 rechecks both tables and the unique, non-overlapping darwin on each read. */
    const char *why = gpt_darwin_read(0, offset, size);
    if (why) return why;
    return resident_gpt_ok() ? NULL : "GPT changed during boot";
}

static const char *
resident_copy(uint8_t *dst, uint64_t offset, uint64_t size)
{
    while (size) {
        uint64_t count = size > RESIDENT_CHUNK ? RESIDENT_CHUNK : size;
        const char *why = resident_read(offset, (count + 4095) & ~4095ULL);
        if (why) return why;
        memcpy(dst, block_buffer, count);
        dst += count;
        offset += count;
        size -= count;
    }
    return NULL;
}

static const char *
resident_load(struct payload_info *pi)
{
    uint64_t before, room;
    if (!parse_payload(pi, 0) || !pi->usb_mode || pi->forced_base || pi->resident_rd ||
        pi->checkpoint || pi->kernel)
        return "bad OpenDuet bootstrap";
    if (!choose_window(pi) ||
        download_room(1, 0, 0, 0, win_size, &before, &room) || before || RESIDENT_FLASH_SIZE > room ||
        download_room(0, 0, 0, 0, win_size, &before, &room) || before || RESIDENT_XNUP_SIZE > room)
        return "no memory for resident images";

    const char *why = gpt_snapshot(0);
    if (why) return why;
    if (!resident_gpt_ok()) return "wrong Mi 9 GPT";
    why = resident_read(RESIDENT_START, 4096);
    if (why) return why;
    if (!resident_matches(block_buffer, 4096, resident_header_hash)) return "bad MI9UFS01 header";

    uint8_t *flash = (uint8_t *)(uintptr_t)(win_base + RESIDENT_RD_OFFSET);
    uint8_t *xnup = (uint8_t *)(uintptr_t)PAYLOAD_BASE;
    print("resident: GPT and MI9UFS01 verified, loading images\n");
    why = resident_copy(flash, RESIDENT_START + 4096, RESIDENT_FLASH_SIZE);
    if (why) return why;
    why = resident_copy(xnup, RESIDENT_START + 4096 + RESIDENT_FLASH_SIZE, RESIDENT_XNUP_SIZE);
    if (why) return why;

    /* Hash the final destinations, including the last partial block's useful bytes. */
    if (!resident_matches(flash, RESIDENT_FLASH_SIZE, resident_flash_hash)) return "bad flashboot SHA-256";
    if (!resident_matches(xnup, RESIDENT_XNUP_SIZE, resident_xnup_hash)) return "bad XNUP SHA-256";
    if (!parse_payload(pi, 0) || pi->usb_mode || !pi->kernel || !pi->ramdisk ||
        pi->checkpoint || pi->forced_base || pi->resident_rd)
        return "bad resident XNUP";
    resident_rd_size = RESIDENT_FLASH_SIZE;
    return NULL;
}

static void
resident_start(struct payload_info *pi)
{
    /* Start the optional transport before reserving XNU's memory, as in USB mode.
     * Do not dispatch commands between verification and the handoff. */
    if (!usb_start()) USB = NULL;
    const char *why = resident_load(pi);
    if (!why) {
        screen_quiet = 1;
        print("resident: flashboot and XNUP SHA-256 verified, starting XNU\n");
        set_result("running", CHECKPOINT_SELFTEST, 0);
        if (!run_kernel(0, 0)) why = "XNU not started";
    }
    if (why) {
        resident_rd_size = 0;
        ((struct payload_header *)(uintptr_t)PAYLOAD_BASE)->magic = 0;
        screen_quiet = 0;
        print("resident: refused boot: %s\n", why);
        set_result("not-started", 0, 0);
        compose_logs(NULL, 0);
    }
    flush_log();
    if (!why) reboot();
    if (USB) usb_command_loop();
    for (;;) {
        wdt_pet();
        BS->stall(100000);
    }
}
