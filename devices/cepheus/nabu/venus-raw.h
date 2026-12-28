/* Private RAW10 -> 720p video-range NV12 capture. Match the first
 * camera_isp.c frame with neutral gains and no temporal history. */
#ifndef CEPHEUS_VENUS_RAW_H
#define CEPHEUS_VENUS_RAW_H

#include <stdbool.h>
#ifndef CEPHEUS_VENUS_HFI_H
#include "venus-hfi.h"
#endif

/* IDs in the VNSAVC01 header. These are not board sensor indices. */
enum {
	VENUS_RAW_IMX586 = 1,
	VENUS_RAW_IMX481 = 2,
	VENUS_RAW_S5K3T1 = 3,
};

/* round(255 * sRGB(max(code - 64, 0) / 959)), computed offline. */
static const uint8_t venus_raw_curve[1024] = {
	  0,   0,   0,   0,   0,   0,   0,   0,   0,   0,   0,   0,   0,   0,   0,   0,   0,   0,   0,   0,
	  0,   0,   0,   0,   0,   0,   0,   0,   0,   0,   0,   0,   0,   0,   0,   0,   0,   0,   0,   0,
	  0,   0,   0,   0,   0,   0,   0,   0,   0,   0,   0,   0,   0,   0,   0,   0,   0,   0,   0,   0,
	  0,   0,   0,   0,   0,   3,   7,  10,  13,  16,  18,  21,  23,  24,  26,  28,  29,  31,  32,  34,
	 35,  36,  37,  38,  40,  41,  42,  43,  44,  45,  46,  47,  48,  49,  49,  50,  51,  52,  53,  54,
	 54,  55,  56,  57,  58,  58,  59,  60,  60,  61,  62,  63,  63,  64,  65,  65,  66,  66,  67,  68,
	 68,  69,  70,  70,  71,  71,  72,  72,  73,  74,  74,  75,  75,  76,  76,  77,  77,  78,  78,  79,
	 80,  80,  81,  81,  82,  82,  83,  83,  84,  84,  84,  85,  85,  86,  86,  87,  87,  88,  88,  89,
	 89,  90,  90,  90,  91,  91,  92,  92,  93,  93,  93,  94,  94,  95,  95,  96,  96,  96,  97,  97,
	 98,  98,  98,  99,  99, 100, 100, 100, 101, 101, 101, 102, 102, 103, 103, 103, 104, 104, 104, 105,
	105, 106, 106, 106, 107, 107, 107, 108, 108, 108, 109, 109, 109, 110, 110, 111, 111, 111, 112, 112,
	112, 113, 113, 113, 114, 114, 114, 115, 115, 115, 116, 116, 116, 116, 117, 117, 117, 118, 118, 118,
	119, 119, 119, 120, 120, 120, 121, 121, 121, 122, 122, 122, 122, 123, 123, 123, 124, 124, 124, 125,
	125, 125, 125, 126, 126, 126, 127, 127, 127, 127, 128, 128, 128, 129, 129, 129, 129, 130, 130, 130,
	131, 131, 131, 131, 132, 132, 132, 132, 133, 133, 133, 134, 134, 134, 134, 135, 135, 135, 135, 136,
	136, 136, 136, 137, 137, 137, 138, 138, 138, 138, 139, 139, 139, 139, 140, 140, 140, 140, 141, 141,
	141, 141, 142, 142, 142, 142, 143, 143, 143, 143, 144, 144, 144, 144, 145, 145, 145, 145, 146, 146,
	146, 146, 147, 147, 147, 147, 148, 148, 148, 148, 148, 149, 149, 149, 149, 150, 150, 150, 150, 151,
	151, 151, 151, 152, 152, 152, 152, 152, 153, 153, 153, 153, 154, 154, 154, 154, 154, 155, 155, 155,
	155, 156, 156, 156, 156, 156, 157, 157, 157, 157, 158, 158, 158, 158, 158, 159, 159, 159, 159, 160,
	160, 160, 160, 160, 161, 161, 161, 161, 161, 162, 162, 162, 162, 163, 163, 163, 163, 163, 164, 164,
	164, 164, 164, 165, 165, 165, 165, 165, 166, 166, 166, 166, 166, 167, 167, 167, 167, 167, 168, 168,
	168, 168, 169, 169, 169, 169, 169, 170, 170, 170, 170, 170, 170, 171, 171, 171, 171, 171, 172, 172,
	172, 172, 172, 173, 173, 173, 173, 173, 174, 174, 174, 174, 174, 175, 175, 175, 175, 175, 176, 176,
	176, 176, 176, 177, 177, 177, 177, 177, 177, 178, 178, 178, 178, 178, 179, 179, 179, 179, 179, 180,
	180, 180, 180, 180, 180, 181, 181, 181, 181, 181, 182, 182, 182, 182, 182, 182, 183, 183, 183, 183,
	183, 184, 184, 184, 184, 184, 184, 185, 185, 185, 185, 185, 185, 186, 186, 186, 186, 186, 187, 187,
	187, 187, 187, 187, 188, 188, 188, 188, 188, 188, 189, 189, 189, 189, 189, 190, 190, 190, 190, 190,
	190, 191, 191, 191, 191, 191, 191, 192, 192, 192, 192, 192, 192, 193, 193, 193, 193, 193, 193, 194,
	194, 194, 194, 194, 194, 195, 195, 195, 195, 195, 195, 196, 196, 196, 196, 196, 196, 197, 197, 197,
	197, 197, 197, 198, 198, 198, 198, 198, 198, 199, 199, 199, 199, 199, 199, 200, 200, 200, 200, 200,
	200, 200, 201, 201, 201, 201, 201, 201, 202, 202, 202, 202, 202, 202, 203, 203, 203, 203, 203, 203,
	204, 204, 204, 204, 204, 204, 204, 205, 205, 205, 205, 205, 205, 206, 206, 206, 206, 206, 206, 206,
	207, 207, 207, 207, 207, 207, 208, 208, 208, 208, 208, 208, 208, 209, 209, 209, 209, 209, 209, 210,
	210, 210, 210, 210, 210, 210, 211, 211, 211, 211, 211, 211, 211, 212, 212, 212, 212, 212, 212, 213,
	213, 213, 213, 213, 213, 213, 214, 214, 214, 214, 214, 214, 214, 215, 215, 215, 215, 215, 215, 215,
	216, 216, 216, 216, 216, 216, 217, 217, 217, 217, 217, 217, 217, 218, 218, 218, 218, 218, 218, 218,
	219, 219, 219, 219, 219, 219, 219, 220, 220, 220, 220, 220, 220, 220, 221, 221, 221, 221, 221, 221,
	221, 222, 222, 222, 222, 222, 222, 222, 222, 223, 223, 223, 223, 223, 223, 223, 224, 224, 224, 224,
	224, 224, 224, 225, 225, 225, 225, 225, 225, 225, 226, 226, 226, 226, 226, 226, 226, 227, 227, 227,
	227, 227, 227, 227, 227, 228, 228, 228, 228, 228, 228, 228, 229, 229, 229, 229, 229, 229, 229, 229,
	230, 230, 230, 230, 230, 230, 230, 231, 231, 231, 231, 231, 231, 231, 231, 232, 232, 232, 232, 232,
	232, 232, 233, 233, 233, 233, 233, 233, 233, 233, 234, 234, 234, 234, 234, 234, 234, 235, 235, 235,
	235, 235, 235, 235, 235, 236, 236, 236, 236, 236, 236, 236, 236, 237, 237, 237, 237, 237, 237, 237,
	237, 238, 238, 238, 238, 238, 238, 238, 239, 239, 239, 239, 239, 239, 239, 239, 240, 240, 240, 240,
	240, 240, 240, 240, 241, 241, 241, 241, 241, 241, 241, 241, 242, 242, 242, 242, 242, 242, 242, 242,
	243, 243, 243, 243, 243, 243, 243, 243, 244, 244, 244, 244, 244, 244, 244, 244, 245, 245, 245, 245,
	245, 245, 245, 245, 246, 246, 246, 246, 246, 246, 246, 246, 247, 247, 247, 247, 247, 247, 247, 247,
	247, 248, 248, 248, 248, 248, 248, 248, 248, 249, 249, 249, 249, 249, 249, 249, 249, 250, 250, 250,
	250, 250, 250, 250, 250, 251, 251, 251, 251, 251, 251, 251, 251, 251, 252, 252, 252, 252, 252, 252,
	252, 252, 253, 253, 253, 253, 253, 253, 253, 253, 253, 254, 254, 254, 254, 254, 254, 254, 254, 255,
	255, 255, 255, 255,
};

/* RAW10 packs four high bytes followed by their pairs of low bits,
 * least significant pair first. Each 2x2 cell supplies one output pixel.
 * Keep three 10-bit lanes above the Y accumulator for 2x2 chroma sums. */
/* The kernel build must specialize the Bayer order and the packed
 * offsets inside the unrolled IMX586 loop, even when sharing a quad. */
static inline __attribute__((always_inline)) uint64_t
venus_raw_cell(const uint8_t *top, const uint8_t *bottom, unsigned cx, bool grbg)
{
	unsigned group = (cx >> 1) * 5, o = (cx & 1) * 2;
	const uint8_t *a = top + group, *b = bottom + group;
	unsigned lo = a[4] >> (2 * o), hi = b[4] >> (2 * o);
	unsigned tl = (a[o] << 2) | (lo & 3);
	unsigned tr = (a[o+1] << 2) | ((lo >> 2) & 3);
	unsigned bl = (b[o] << 2) | (hi & 3);
	unsigned br = (b[o+1] << 2) | ((hi >> 2) & 3);
	unsigned red = grbg ? tr : tl, gr = grbg ? tl : tr;
	unsigned blue = grbg ? bl : br, gb = grbg ? br : bl;
	unsigned green = ((gr < 64 ? 64 : gr) + (gb < 64 ? 64 : gb)) >> 1;
	return ((1ull << 26) + 16829) * venus_raw_curve[red] +
	    ((1ull << 36) + 33039) * venus_raw_curve[green] +
	    ((1ull << 46) + 6416) * venus_raw_curve[blue] + (16 << 16) + (1 << 15);
}

static inline __attribute__((always_inline)) void
venus_raw_quad(uint8_t *luma, uint8_t *uv, unsigned x, const uint8_t *a, const uint8_t *b,
    uint32_t stride, unsigned left, unsigned right, bool grbg)
{
	enum { W = 1280 };
	uint64_t p = venus_raw_cell(a, a+stride, left, grbg);
	uint64_t q = venus_raw_cell(a, a+stride, right, grbg);
	uint64_t r = venus_raw_cell(b, b+stride, left, grbg);
	uint64_t s = venus_raw_cell(b, b+stride, right, grbg);
	luma[x] = (uint8_t)(p >> 16);
	luma[x+1] = (uint8_t)(q >> 16);
	luma[W+x] = (uint8_t)(r >> 16);
	luma[W+x+1] = (uint8_t)(s >> 16);
	/* Four Y accumulators fit below bit 26. Each RGB sum
	 * is at most 4 * 255. Match the 420v rounding in cepheus_720p. */
	uint64_t sum = p + q + r + s;
	int red = (sum >> 26) & 1023, green = (sum >> 36) & 1023, blue = (sum >> 46) & 1023;
	int bias = (128 << 18) + (1 << 17) - 1;
	uv[x] = (bias - 9714 * red - 19070 * green + 28784 * blue) >> 18;
	uv[x+1] = (bias + 28784 * red - 24103 * green - 4681 * blue) >> 18;
}

/* IMX481 crops 2328x1304 cells to 2318x1304, S5K3T1 crops 1296x970
 * to 1296x729. Match cepheus_720p's truncated Q16 horizontal step
 * and exact vertical ratio. Only the front module is upside down. */
static inline __attribute__((always_inline)) void
venus_raw_cropped_rows(uint8_t *dst, const uint8_t *src, uint32_t stride, bool front)
{
	enum { W = 1280, H = 720 };
	const unsigned x0 = front ? 0 : 5, y0 = front ? 120 : 0;
	const unsigned step = ((front ? 1296u : 2318u) << 16) / W, ch = front ? 729 : 1304;
	for (unsigned y = 0; y < H; y += 2) {
		unsigned ya = front ? H-1-y : y, yb = front ? H-2-y : y+1;
		const uint8_t *a = src + (y0 + ya * ch / H) * 2 * stride;
		const uint8_t *b = src + (y0 + yb * ch / H) * 2 * stride;
		uint8_t *luma = dst + y * W, *uv = dst + VENUS_HFI_UV_OFFSET + y / 2 * W;
		for (unsigned x = 0; x < W; x += 2) {
			unsigned xa = front ? W-1-x : x, xb = front ? W-2-x : x+1;
			unsigned left = x0 + ((xa * step) >> 16), right = x0 + ((xb * step) >> 16);
			venus_raw_quad(luma,uv,x,a,b,stride,left,right,front);
		}
	}
}

static inline void
venus_raw_imx586_rows(uint8_t *dst, const uint8_t *src, uint32_t stride)
{
	enum { W = 1280, H = 720, UV = VENUS_HFI_UV_OFFSET };
	/* The 2000x1500 cell grid crops to 2000x1125, starting at cell
	 * row 187. Both step sizes are exactly 25/16. The portrait rotation
	 * belongs to the MOV track. The sensor has turned=0. */
	for (unsigned y = 0; y < H; y += 2) {
		const uint8_t *a = src + (187 + y * 25 / 16) * 2 * stride;
		const uint8_t *b = src + (187 + (y+1) * 25 / 16) * 2 * stride;
		uint8_t *luma = dst + y * W, *uv = dst + UV + y / 2 * W;
		/* Every 32 output pixels advance exactly 50 Bayer cells (125
		 * bytes). Reuse the same unpacking shifts in each group. */
		for (unsigned bx = 0; bx < W; bx += 32) {
			unsigned off = bx / 32 * 125;
#if defined(__clang__) && defined(__OPTIMIZE__) && defined(KERNEL)
#pragma clang loop unroll(full)
#endif
			for (unsigned j = 0; j < 32; j += 2) {
				unsigned x = bx+j, left = j * 25 / 16, right = (j+1) * 25 / 16;
				venus_raw_quad(luma,uv,x,a+off,b+off,stride,left,right,false);
			}
		}
	}
}

static bool
venus_raw_nv12(uint8_t *dst, uint32_t capacity, const uint8_t *src, uint32_t bytes,
    uint32_t stride, uint32_t source)
{
	enum { W = 1280, H = 720, UV = VENUS_HFI_UV_OFFSET };
	_Static_assert(VENUS_HFI_STRIDE == W && VENUS_HFI_HEIGHT == H && UV == 736 * W &&
	    VENUS_HFI_NV12_BYTES == UV + W * 368 + 4096, "Review Venus NV12 padding");
	uint32_t width, height;
	switch (source) {
	case VENUS_RAW_IMX586: width = 4000; height = 3000; break;
	case VENUS_RAW_IMX481: width = 4656; height = 2608; break;
	case VENUS_RAW_S5K3T1: width = 2592; height = 1940; break;
	default: return false;
	}
	if (!dst || !src || capacity < VENUS_HFI_NV12_BYTES || stride < width / 4 * 5 ||
	    stride > bytes / height) return false;
	uintptr_t in = (uintptr_t)src, out = (uintptr_t)dst;
	uint32_t frame = stride * height;
	if (in > UINTPTR_MAX - frame || out > UINTPTR_MAX - VENUS_HFI_NV12_BYTES ||
	    (in < out + VENUS_HFI_NV12_BYTES && out < in + frame)) return false;

	if (source == VENUS_RAW_IMX586) venus_raw_imx586_rows(dst,src,stride);
	else if (source == VENUS_RAW_IMX481) venus_raw_cropped_rows(dst,src,stride,false);
	else venus_raw_cropped_rows(dst,src,stride,true);
	__builtin_memset(dst + W * H, 0, UV - W * H);
	__builtin_memset(dst + UV + W * (H/2), 128, W * (368 - H/2));
	__builtin_memset(dst + UV + W * 368, 0, 4096);
	return true;
}

#endif
