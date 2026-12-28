/* Host-only. For a full pixel comparison define VENUS_RAW_COMPARE_ISP
 * and link camera_isp.c with -DHAKIOS_CEPHEUS_VIDEO -DHAKIOS_CEPHEUS_REAR.
 * Pass any verified RWCAM001 frame.raw files as optional arguments. */
#ifdef NDEBUG
#error "Run with assertions enabled"
#endif
#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "venus-raw.h"
#ifdef VENUS_RAW_COMPARE_ISP
#include "../../../components/camera/src/camera_isp.h"
#endif

enum { W = 1280, H = 720, N = VENUS_HFI_NV12_BYTES };
static uint8_t raw[5824*2608], nv12[N+1];
struct sensor {
	char chip[12];
	unsigned id, width, height, stride, bayer, x0, y0, cw, ch;
	bool turned;
};
static const struct sensor cameras[] = {
	{ "IMX586", 1, 4000, 3000, 5008, 0, 0, 187, 2000, 1125, false },
	{ "IMX481", 2, 4656, 2608, 5824, 0, 5, 0, 2318, 1304, false },
	{ "S5K3T1", 3, 2592, 1940, 3248, 1, 0, 120, 1296, 729, true },
};

/* Write one sensor photosite, preserving the other three low-bit pairs. */
static void put(unsigned stride, unsigned x, unsigned y, unsigned code)
{
	uint8_t *p = raw + y*stride + x/4*5;
	unsigned lane = x%4, shift = 2*lane;
	p[lane] = code >> 2;
	p[4] = (p[4] & ~(3u << shift)) | ((code & 3) << shift);
}

static void block(const struct sensor *s, unsigned x, unsigned y, unsigned r, unsigned g, unsigned b)
{
	for (unsigned j = y; j < y+2; j++) {
		for (unsigned i = x; i < x+2; i++) {
			unsigned col = s->turned ? W-1-i : i, row = s->turned ? H-1-j : j;
			unsigned sx = 2 * (s->x0 + col * (s->cw * 65536 / W) / 65536);
			unsigned sy = 2 * (s->y0 + row * s->ch / H);
			put(s->stride, sx+s->bayer, sy, r);
			put(s->stride, sx+1-s->bayer, sy, g);
			put(s->stride, sx+s->bayer, sy+1, g);
			put(s->stride, sx+1-s->bayer, sy+1, b);
		}
	}
}

static void check(unsigned x, unsigned y, unsigned luma, unsigned cb, unsigned cr)
{
	for (unsigned j = y; j < y+2; j++)
		for (unsigned i = x; i < x+2; i++)
			assert(nv12[j*W+i] == luma);
	const uint8_t *uv = nv12 + VENUS_HFI_UV_OFFSET + y/2*W + x;
	assert(uv[0] == cb && uv[1] == cr);
}

static void convert(const struct sensor *s, unsigned stride)
{
	memset(nv12, 0x5a, sizeof(nv12));
	assert(venus_raw_nv12(nv12, N, raw, stride*s->height, stride, s->id));
	for (unsigned i = W*H; i < VENUS_HFI_UV_OFFSET; i++) assert(!nv12[i]);
	for (unsigned i = VENUS_HFI_UV_OFFSET + W*H/2; i < N-4096; i++) assert(nv12[i] == 128);
	for (unsigned i = N-4096; i < N; i++) assert(!nv12[i]);
	assert(nv12[N] == 0x5a);
#ifdef VENUS_RAW_COMPARE_ISP
	struct isp isp;
	struct hakios_camera_frame f = { .width = s->width, .height = s->height, .stride = stride,
	    .format = 1, .bayer = s->bayer, .black = 64, .upside_down = s->turned };
	memcpy(f.chip, s->chip, sizeof(f.chip));
	static uint8_t expected[W*H*3/2];
	isp_init(&isp);
	isp.turned = f.upside_down;
	isp_render_nv12(&isp, &f, raw, expected, W, expected + W*H, W, W, H, 0, H, true);
	assert(!memcmp(nv12, expected, W*H));
	assert(!memcmp(nv12 + VENUS_HFI_UV_OFFSET, expected + W*H, W*H/2));
#endif
}

static void test_sensor(const struct sensor *s)
{
	unsigned stride = s->stride, bytes = stride*s->height, minimum = s->width/4*5, source = s->id;
	assert(bytes <= sizeof(raw));
	assert(!venus_raw_nv12(NULL, N, raw, bytes, stride, source));
	assert(!venus_raw_nv12(nv12, N, NULL, bytes, stride, source));
	assert(!venus_raw_nv12(nv12, N-1, raw, bytes, stride, source));
	assert(!venus_raw_nv12(nv12, N, raw, bytes-1, stride, source));
	assert(!venus_raw_nv12(nv12, N, raw, bytes, minimum-1, source));
	assert(!venus_raw_nv12(nv12, N, raw, UINT32_MAX, UINT32_MAX, source));
	assert(!venus_raw_nv12(raw + bytes - 1, N, raw, bytes, stride, source));
	assert(!venus_raw_nv12(raw, N, raw + N - 1, bytes, stride, source));
	assert(!venus_raw_nv12(raw, N, raw, bytes, stride, source));
	memset(raw, 0, bytes);
	block(s, 0, 0, 1023, 64, 64);
	block(s, W-2, 0, 64, 1023, 64);
	block(s, 0, H-2, 64, 64, 1023);
	block(s, W-2, H-2, 1023, 1023, 1023);
	block(s, 384, 200, 65, 65, 65);
	block(s, 130, 102, 67, 67, 67);
	convert(s, stride);
	check(0, 0, 81, 90, 240);
	check(W-2, 0, 145, 54, 34);
	check(0, H-2, 41, 240, 110);
	check(W-2, H-2, 235, 128, 128);
	check(384, 200, 19, 128, 128);
	check(130, 102, 25, 128, 128);
	check(2, 0, 16, 128, 128);
	uint32_t seed = 420;
	for (unsigned i = 0; i < bytes; i++) {
		seed = seed * 1664525u + 1013904223u;
		raw[i] = seed >> 24;
	}
	convert(s, minimum);
	convert(s, stride);
	printf("%s crop, orientation, Bayer order, video range, padding and bounds passed.\n", s->chip);
}

int main(int argc, char **argv)
{
	assert(!venus_raw_nv12(nv12, N, raw, sizeof(raw), 5824, 0));
	assert(!venus_raw_nv12(nv12, N, raw, sizeof(raw), 5824, 4));
	for (unsigned i = 0; i < sizeof(cameras)/sizeof(*cameras); i++) test_sensor(&cameras[i]);
	for (int arg = 1; arg < argc; arg++) {
		FILE *fp = fopen(argv[arg], "rb");
		uint32_t head[16];
		assert(fp && fread(head, 1, sizeof(head), fp) == sizeof(head));
		assert(!memcmp(head, "RWCAM001", 8));
		const struct sensor *s = NULL;
		for (unsigned i = 0; i < sizeof(cameras)/sizeof(*cameras); i++)
			if (!memcmp(head+10, cameras[i].chip, 7)) s = &cameras[i];
		assert(s && head[2] == s->width && head[3] == s->height && head[4] == s->stride &&
		    head[5] == 1 && head[6] == s->bayer && head[8] == s->stride*s->height);
		assert(!fseek(fp, 4096, SEEK_SET) && fread(raw, 1, head[8], fp) == head[8]);
		fclose(fp);
		convert(s, s->stride);
		printf("%s checked %s\n", s->chip, argv[arg]);
	}
#ifdef VENUS_RAW_COMPARE_ISP
	puts("Every active NV12 byte matched the neutral camera ISP.");
#endif
	return 0;
}
