/* VCLIP2 erasure code for TRIO exports. Keep in sync with camera-clip-fec.py.
 * Each column is independent. Data and parity use disjoint Cauchy indices,
 * so any k received rows of a column with k data rows suffice to decode it. */
#ifndef CAMERA_CLIP_FEC_H
#define CAMERA_CLIP_FEC_H
#include <stddef.h>
#include <stdint.h>
#include <string.h>

enum { FEC_ROW = 672, FEC_COLUMNS = 2048, FEC_PLANES = 48, FEC_LIMIT = 192 };

struct clip_fec {
    uint8_t mul[FEC_LIMIT][256];
};

static uint8_t
clip_fec_mul(uint8_t a, uint8_t b)
{
    uint8_t result = 0;
    while (b) {
        if (b & 1) result ^= a;
        a = (uint8_t)((a << 1) ^ ((a & 0x80) ? 0x11d : 0));
        b >>= 1;
    }
    return result;
}

/* Cache products by 1/(data_plane XOR (128 + parity_plane)) for this pass. */
static void
clip_fec_prepare(struct clip_fec *fec, unsigned plane, size_t size)
{
    /* Preserve the original Cauchy matrix for existing VCLIP2 bundles. */
    unsigned limit = size <= 160 * 1024 * 1024 ? 128 : FEC_LIMIT;
    for (unsigned d = 0; d < limit; ++d) {
        uint8_t x = (uint8_t)(d ^ (limit + plane)), inverse = 1;
        for (unsigned power = 254; power; power >>= 1) {
            if (power & 1) inverse = clip_fec_mul(inverse, x);
            x = clip_fec_mul(x, x);
        }
        for (unsigned v = 0; v < 256; ++v)
            fec->mul[d][v] = clip_fec_mul(inverse, (uint8_t)v);
    }
}

static void
clip_fec_row(const struct clip_fec *fec, const uint8_t *data, size_t size,
             size_t col, uint8_t *parity)
{
    memset(parity, 0, FEC_ROW);
    size_t d = 0;
    for (size_t pos = col * FEC_ROW; pos < size; pos += FEC_ROW * FEC_COLUMNS) {
        const uint8_t *table = fec->mul[d++];
        size_t n = size - pos;
        if (n > FEC_ROW) n = FEC_ROW;
        for (size_t i = 0; i < n; ++i) parity[i] ^= table[data[pos + i]];
    }
}
#endif
