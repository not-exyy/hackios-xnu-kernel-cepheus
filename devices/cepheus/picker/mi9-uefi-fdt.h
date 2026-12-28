/*
 * Check the final tree ABL hands to an arm64 Image, after board overlay and
 * boot arguments. The five unpatched trees in boot.img are not this tree.
 * No allocation, tree writes, recursion or unaligned word loads (MMU off).
 */
#ifndef MI9_UEFI_FDT_H
#define MI9_UEFI_FDT_H

static uint32_t mi9_be32(const uint8_t *p)
{
    return (uint32_t)p[0] << 24 | (uint32_t)p[1] << 16 | (uint32_t)p[2] << 8 | p[3];
}

/* Both strings must already be known to terminate in bounds. */
static int mi9_name(const uint8_t *p, const char *s)
{
    while (*s && *p == (uint8_t)*s) { ++p; ++s; }
    return *p == (uint8_t)*s;
}

static int mi9_prefix(const uint8_t *p, const char *s)
{
    while (*s)
        if (*p++ != (uint8_t)*s++) return 0;
    return 1;
}

static int mi9_bootargs(const uint8_t *p, uint32_t len)
{
    if (!len || len > 8192 || p[len - 1]) return 0;
    int hardware = 0;
    for (uint32_t i = 0; i + 1 < len; ++i) {
        if (!p[i]) return 0;
        if (p[i] != 'a') continue;
        /* Reject off-mode charging (including quoted mode values), as well
         * as unknown special boots. Normal ABL arguments have no mode. */
        if (mi9_prefix(p + i, "androidboot.mode=")) {
            if (!mi9_prefix(p + i, "androidboot.mode=normal") ||
                p[i + sizeof("androidboot.mode=normal") - 1] > ' ') return 0;
        }
        if ((!i || p[i - 1] <= ' ') && mi9_prefix(p + i, "androidboot.hardware=qcom") &&
            p[i + sizeof("androidboot.hardware=qcom") - 1] <= ' ') hardware = 1;
    }
    return hardware;
}

static int mi9_tree_ok(const void *tree)
{
    const uint8_t *f = (const uint8_t *)tree;
    if (!f || ((uintptr_t)f & 7) || mi9_be32(f) != 0xd00dfeed) return 0;
    uint32_t total = mi9_be32(f + 4);
    if (total < 64 || total > (8u << 20) || (uintptr_t)f > UINTPTR_MAX - total) return 0;
    uint32_t at = mi9_be32(f + 8), strings = mi9_be32(f + 12), rsv = mi9_be32(f + 16);
    uint32_t ns = mi9_be32(f + 32), size = mi9_be32(f + 36);
    if (mi9_be32(f + 20) != 17 || mi9_be32(f + 24) > 17 ||
        rsv < 40 || (rsv & 7) || rsv > at || (at & 3) || (size & 3) ||
        at > strings || strings > total || size > strings - at ||
        !ns || ns > total - strings || f[strings + ns - 1]) return 0;
    /* ABL's memory-reservation list ends before the structure block. */
    for (;;) {
        if (at - rsv < 16) return 0;
        if (!(mi9_be32(f + rsv) | mi9_be32(f + rsv + 4) |
              mi9_be32(f + rsv + 8) | mi9_be32(f + rsv + 12))) break;
        rsv += 16;
    }

    enum { OTHER, ROOT, CHOSEN, RESERVED, SPLASH, SOC, KEYS, VOL_UP, SPMI, PMIC, PIN, PON };
    enum { MODEL, BOARD, CHIP, ADDR, SIZE, RADDR, RSIZE, RANGES, SCREEN_REG, ARGS,
           KEY, GPIO, BUS, POWER, FIELD_COUNT };
    uint8_t path[15]; /* Same depth limit as OpenDuet. */
    uint32_t depth = 0, nodes = 0, fields = 0, pin = 0, key = 0;
    uint32_t end = at + size;
    int props = 0;
    while (at < end) {
        uint32_t tok = mi9_be32(f + at);
        at += 4;
        if (tok == 4) continue; /* FDT_NOP */
        if (tok == 9) /* FDT_END */
            return !depth && at == end && fields == (1u << FIELD_COUNT) - 1 &&
                   pin && pin != 0xffffffff && pin == key;
        if (tok == 2) { /* FDT_END_NODE */
            if (!depth) return 0;
            --depth;
            props = 0;
            continue;
        }
        if (tok == 1) { /* FDT_BEGIN_NODE */
            if (depth == sizeof(path)) return 0;
            const uint8_t *name = f + at;
            while (at < end && f[at]) ++at;
            if (at == end || (!depth && *name) || (depth && !*name)) return 0;
            at = (at + 4) & ~3u;
            int parent = depth ? path[depth - 1] : OTHER;
            int node = OTHER;
            if (!depth) node = ROOT;
            else if (parent == ROOT) {
                if (mi9_name(name, "chosen")) node = CHOSEN;
                else if (mi9_name(name, "reserved-memory")) node = RESERVED;
                else if (mi9_name(name, "soc")) node = SOC;
            } else if (parent == RESERVED &&
                       (mi9_name(name, "cont_splash_region") ||
                        mi9_name(name, "cont_splash_region@9c000000"))) node = SPLASH;
            else if (parent == SOC && mi9_name(name, "gpio_keys")) node = KEYS;
            else if (parent == KEYS && mi9_name(name, "vol_up")) node = VOL_UP;
            else if (parent == SOC && mi9_name(name, "qcom,spmi@c440000")) node = SPMI;
            else if (parent == SPMI && mi9_name(name, "qcom,pm8150@0")) node = PMIC;
            else if (parent == PMIC && mi9_name(name, "pinctrl@c000")) node = PIN;
            else if (parent == PMIC && mi9_name(name, "qcom,power-on@800")) node = PON;
            if (node != OTHER) {
                if (nodes & (1u << node)) return 0;
                nodes |= 1u << node;
            }
            path[depth++] = (uint8_t)node;
            props = 1;
            continue;
        }
        if (tok != 3 || !depth || !props || end - at < 8) return 0; /* FDT_PROP */
        uint32_t len = mi9_be32(f + at), offset = mi9_be32(f + at + 4);
        at += 8;
        if (len > end - at || offset >= ns || !f[strings + offset]) return 0;
        const uint8_t *v = f + at, *name = f + strings + offset;
        at += (len + 3) & ~3u;
        int node = path[depth - 1], field;
        if (node == OTHER) continue;
        if (mi9_name(name, "status")) {
            if (len != 5 || v[4] || !mi9_name(v, "okay")) return 0;
            continue;
        }
        if (node == ROOT && mi9_name(name, "model")) {
            if (len != 8 || v[7] || !mi9_name(v, "CEPHEUS")) return 0;
            field = MODEL;
        } else if (node == ROOT && mi9_name(name, "qcom,board-id")) {
            if (len != 8 || mi9_be32(v) != 0x25 || mi9_be32(v + 4)) return 0;
            field = BOARD;
        } else if (node == ROOT && mi9_name(name, "qcom,msm-id")) {
            if (len != 8 || mi9_be32(v) != 0x153 || mi9_be32(v + 4) != 0x20000) return 0;
            field = CHIP;
        } else if ((node == ROOT || node == RESERVED) && mi9_name(name, "#address-cells")) {
            if (len != 4 || mi9_be32(v) != 2) return 0;
            field = node == ROOT ? ADDR : RADDR;
        } else if ((node == ROOT || node == RESERVED) && mi9_name(name, "#size-cells")) {
            if (len != 4 || mi9_be32(v) != 2) return 0;
            field = node == ROOT ? SIZE : RSIZE;
        } else if (node == RESERVED && mi9_name(name, "ranges")) {
            if (len) return 0;
            field = RANGES;
        } else if (node == SPLASH && mi9_name(name, "reg")) {
            /* The tree reserves 36 MiB. The inherited BGRx scanout occupies
             * only the first 2340 rows of 4320 bytes. Never move the plane. */
            if (len != 16 || mi9_be32(v) || mi9_be32(v + 4) != 0x9c000000 ||
                mi9_be32(v + 8) || mi9_be32(v + 12) != 0x02400000) return 0;
            field = SCREEN_REG;
        } else if (node == CHOSEN && mi9_name(name, "bootargs")) {
            if (!mi9_bootargs(v, len)) return 0;
            field = ARGS;
        } else if (node == VOL_UP && mi9_name(name, "gpios")) {
            /* The PM8150 GPIO phandle differs between MIUI and recovery. */
            if (len != 12 || mi9_be32(v + 4) != 6 || mi9_be32(v + 8) != 1) return 0;
            key = mi9_be32(v);
            field = KEY;
        } else if (node == PIN && mi9_name(name, "phandle")) {
            if (len != 4) return 0;
            pin = mi9_be32(v);
            field = GPIO;
        } else if (node == SPMI && mi9_name(name, "reg")) {
            if (len != 40 || mi9_be32(v) != 0xc440000 || mi9_be32(v + 8) != 0xc600000 ||
                mi9_be32(v + 16) != 0xe600000 || mi9_be32(v + 24) != 0xe700000 ||
                mi9_be32(v + 32) != 0xc40a000) return 0;
            field = BUS;
        } else if (node == PON && mi9_name(name, "reg")) {
            if (len != 8 || mi9_be32(v) != 0x800 || mi9_be32(v + 4) != 0x100) return 0;
            field = POWER;
        } else continue;
        if (fields & (1u << field)) return 0;
        fields |= 1u << field;
    }
    return 0;
}

#endif
