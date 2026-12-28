/* Host regression test. Compile with camera_isp.c and the Mi 9 rear or front video flags.
 * Optionally pass a verified RWCAM001 frame.raw to also exercise a sensor capture. */
#if !defined(HAKIOS_CEPHEUS_VIDEO) || (!defined(HAKIOS_CEPHEUS_FRONT_ONLY) && !defined(HAKIOS_CEPHEUS_REAR))
#error "Use the Mi 9 video flags for this test"
#endif
#ifdef NDEBUG
#error "Run camera regression tests with assertions enabled"
#endif
#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "camera_isp.h"
#include "camera_cepheus.h"

enum { W = 1280, H = 720, S = W + 64, SIZE = S * (H + H/2) };

static void check_frame_period(void)
{
	struct hakios_camera_frame f = { .width = 2592, .height = 1940, .stride = 3248,
	    .format = 1, .bayer = 1, .chip = "S5K3T1", .frame_lines_min = 2032,
	    .frame_lines = 2780, .margin = 40, .gain = 512, .gain_max = 512,
	    .gain_unity = 32, .exposure_lines = 2740 };
	struct isp isp;
	struct isp_stats st = { .mean = {0, 144, 0} };
	struct hakios_camera_command cmd;
	isp_init(&isp);
	/* Previously exposed correctly, but at only 22 fps. */
	assert(isp_ae(&isp, &f, &st, &cmd));
	assert(cmd.a == 1992 && cmd.b == 512 && cmd.c == 2032);
	assert(isp.digital > 1.375f && isp.digital < 1.376f);
	f.frame_lines = cmd.c;
	f.exposure_lines = cmd.a;
	st.mean[1] = 144 / isp.digital;
	assert(!isp_ae(&isp, &f, &st, &cmd));
	st.mean[1] = 1;
	assert(isp_ae(&isp, &f, &st, &cmd));
	assert(cmd.a == 1992 && cmd.b == 512 && cmd.c == 2032 && isp.digital > 3.62f && isp.digital < 3.64f);
	f.chip[0] = 'X';
	isp_init(&isp);
	assert(isp_ae(&isp, &f, &st, &cmd) && cmd.c == 2 * f.frame_lines_min);
}

static void check_sensor(struct hakios_camera_frame f, const char *path)
{
	char prefix = f.chip[0];
	assert(cepheus_video_frame(&f));
	struct isp isp;
	struct isp_stats st;
	uint32_t dma_stride = f.stride;
	size_t n = (size_t)dma_stride * f.height;
	uint8_t *raw = malloc(n), *expected = malloc(SIZE), *actual = malloc(SIZE);
	assert(raw && expected && actual);
	isp_init(&isp);
	for (int scene = 0; scene < (path ? 2 : 1); scene++) {
		/* The last vector must work even when a row has no spare bytes. */
		f.stride = scene ? dma_stride : f.width / 4 * 5;
		if (scene) {
			FILE *file = fopen(path, "rb");
			char magic[8];
			assert(file && fread(magic, 1, 8, file) == 8 && !memcmp(magic, "RWCAM001", 8));
			assert(!fseek(file, 4096, SEEK_SET) && fread(raw, 1, n, file) == n);
			fclose(file);
		} else {
			uint32_t seed = 420;
			for (size_t i = 0; i < n; i++) {
				seed = seed * 1664525u + 1013904223u;
				raw[i] = seed >> 24;
			}
		}
#ifdef HAKIOS_CEPHEUS_REAR
		/* BGGR places both greens at the same sites as RGGB and takes the
		 * general path. Include odd starts, short tails and right edge. */
		for (unsigned left = 0; left < 12; left++) {
			float x0 = (left + 0.25f) / (f.width / 2), x1 = 1;
			if (left >= 4 && left < 8) x1 = 0.043f;
			if (left >= 8) x0 = 0.95f + x0;
			float a, b;
			float sharp = isp_sharpness(&f, raw, x0, 0.37f, x1, 0.42f, &a);
			f.bayer = 3;
			assert(sharp == isp_sharpness(&f, raw, x0, 0.37f, x1, 0.42f, &b));
			assert(a == b);
			f.bayer = 0;
		}
#endif
		isp_measure(&isp, &f, raw, &st);
		assert(st.cells == (f.width / 2 + 15) / 16 * ((f.height / 2 + 15) / 16));
		double green = st.mean[1];
		f.chip[0] = 'X';
		isp_measure(&isp, &f, raw, &st);
		assert(st.cells == (f.width / 2 + 7) / 8 * ((f.height / 2 + 7) / 8));
		printf("Green level, 8 vs 16 cell spacing: %.3f vs %.3f\n", st.mean[1], green);
		for (int test = 0; test < (f.bayer == 0 ? 16 : 8); test++) {
			isp.zoom = (test & 8) ? 1.418f : 1;
			isp.turned = test & 1;
			isp.digital = (test & 2) ? 4 : 1;
			isp.wb[0] = (test & 4) ? 2.21f : 1;
			isp.wb[2] = (test & 4) ? 1.46f : .5f;
			memset(expected, 0x5a, SIZE);
			memset(actual, 0x5a, SIZE);
			f.chip[0] = 'X'; /* Same cell layout, general-purpose renderer. */
			isp_render_nv12(&isp, &f, raw, expected, S, expected + S*H, S, W, H, 0, H, true);
			f.chip[0] = prefix;
			for (unsigned row = 0; row < H; row += 45)
				isp_render_nv12(&isp, &f, raw, actual, S, actual + S*H, S,
				    W, H, row & ~1u, (row + 45) & ~1u, true);
			assert(!memcmp(expected, actual, SIZE));
		}
		/* First frame is unfiltered. Then check each branch of the temporal
		 * filter, padded rows, separate render strips and abrupt changes. */
		uint8_t *history = malloc(W * (H + H/2));
		assert(history);
		isp.video_history = history;
		isp.history_valid = false;
		isp_render_nv12(&isp, &f, raw, actual, S, actual + S*H, S, W, H, 0, H, true);
		assert(!memcmp(expected, actual, SIZE));
		/* All rounding residues around the two blending thresholds. */
		for (unsigned y = 0; y < H + H/2; y++) {
			for (unsigned x = 0; x < W; x++) {
				unsigned a = expected[S*y + x];
				assert(a == history[W*y + x]);
				unsigned d = x % 128;
				unsigned b = a < 128 ? a + d : a - d;
				history[W*y + x] = b;
				expected[S*y + x] = d > 48 ? a : d > 24 ? (a+b+1)/2 : (a+3*b+2)/4;
			}
		}
		isp.history_valid = true;
		for (unsigned y = 0; y < H; y += 40)
			isp_render_nv12(&isp, &f, raw, actual, S, actual + S*H, S, W, H, y, y+40, true);
		assert(!memcmp(expected, actual, SIZE));
		for (unsigned y = 0; y < H + H/2; y++)
			assert(!memcmp(expected + S*y, history + W*y, W));
		isp.video_history = NULL;
		free(history);
	}
	free(expected);
	free(actual);
	free(raw);
	puts("720p strips, padding, luma and chroma match");
}

int main(int argc, char **argv)
{
	check_frame_period();
#ifdef HAKIOS_CEPHEUS_REAR
	assert(cepheus_avc_cores(CEPHEUS_FRONT) == 0 && cepheus_avc_cores(3) == 0);
#ifdef HAKIOS_CEPHEUS_AVC_AUTO
	assert(cepheus_avc_cores(CEPHEUS_WIDE) == 6);
	assert(cepheus_avc_cores(CEPHEUS_ULTRA) == 5);
#endif
	check_sensor((struct hakios_camera_frame){ .width = 4000, .height = 3000, .stride = 5008,
	    .format = 1, .bayer = 0, .black = 64, .chip = "IMX586" }, argc > 1 ? argv[1] : NULL);
	check_sensor((struct hakios_camera_frame){ .width = 4000, .height = 2250, .stride = 5008,
	    .format = 1, .bayer = 0, .black = 64, .chip = "IMX586" }, NULL);
	check_sensor((struct hakios_camera_frame){ .width = 4656, .height = 2608, .stride = 5824,
	    .format = 1, .bayer = 0, .black = 64, .chip = "IMX481" }, argc > 2 ? argv[2] : NULL);
#else
	check_sensor((struct hakios_camera_frame){ .width = 2592, .height = 1940, .stride = 3248,
	    .format = 1, .bayer = 1, .black = 64, .chip = "S5K3T1" }, argc > 1 ? argv[1] : NULL);
#endif
}
