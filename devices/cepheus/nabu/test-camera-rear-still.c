/* Host comparison for the private RGGB demosaic and the complete still render.
 * cc -O2 -DHAKIOS_CEPHEUS_REAR -Icomponents/camera/src \
 *    cepheus/nabu/test-camera-rear-still.c -o /tmp/test-camera-rear-still -lm
 * Optionally supply two RWCAM001 frame.raw files (IMX586 then IMX481). */
#if !defined(HAKIOS_CEPHEUS_REAR) || defined(NDEBUG)
#error "Use the Mi 9 rear profile with assertions enabled"
#endif
#include <assert.h>
#include <stdio.h>
#include <time.h>
#include "camera_isp.c"

static void
compare(struct isp *isp, const struct hakios_camera_frame *f, const uint8_t *raw, unsigned w, unsigned h, bool video_range)
{
	size_t ys = w + 19, uvs = w + 29, n = ys * h + uvs * ((h + 1) / 2);
	uint8_t *reference = malloc(n), *result = malloc(n);
	assert(reference && result);
	memset(reference, 0x5a, n);
	memset(result, 0x5a, n);
	isp_reference = true;
	clock_t start = clock();
	isp_render_still_nv12(isp, f, raw, reference, ys, reference + ys*h, uvs, w, h, 0, h, video_range);
	clock_t middle = clock();
	isp_reference = false;
	/* Render the same strips as the application, including even rounding at joins. */
	unsigned rows = (h + 7) / 8;
	for (unsigned i = 0; i < 8; i++) {
		unsigned first = i*rows & ~1u, end = i == 7 ? h : (i+1)*rows & ~1u;
		isp_render_still_nv12(isp, f, raw, result, ys, result + ys*h, uvs, w, h, first, end, video_range);
	}
	clock_t finish = clock();
	assert(!memcmp(reference, result, n));
	printf("%s %ux%u matched including padding, reference %.1f ms, strips %.1f ms\n", f->chip, w, h,
	    (middle - start) * 1000.0 / CLOCKS_PER_SEC, (finish - middle) * 1000.0 / CLOCKS_PER_SEC);
	free(result);
	free(reference);
}

static void
check_sensor(struct hakios_camera_frame f, const char *path)
{
	struct isp isp;
	struct pipe p;
	struct still_rggb state;
	size_t bytes = (size_t)f.stride * f.height;
	uint8_t *raw = malloc(bytes);
	assert(raw);
	isp_init(&isp);
	isp.wb[0] = 2.1623f;
	isp.wb[2] = 1.5432f;
	isp.digital = 1.185f;
	pipe_init(&isp, &p);
	assert(still_rggb_init(&state, &isp, &f, &p));
	isp_reference = true;
	assert(!still_rggb_init(&state, &isp, &f, &p));
	isp_reference = false;
	isp.lsc.on = true;
	assert(!still_rggb_init(&state, &isp, &f, &p));
	isp.lsc.on = false;
	p.identity = false;
	assert(!still_rggb_init(&state, &isp, &f, &p));
	p.identity = true;
	f.bayer = 1;
	assert(!still_rggb_init(&state, &isp, &f, &p));
	f.bayer = 0;
	f.black = 0;
	assert(!still_rggb_init(&state, &isp, &f, &p));
	f.black = 64;

	uint32_t seed = 0x481586;
	for (size_t i = 0; i < bytes; i++) {
		seed = seed * 1664525u + 1013904223u;
		raw[i] = seed >> 24;
	}
	/* Cover the exact sensor edges, black clipping and the last LUT entry. */
	memset(raw + 2*f.stride, 0xff, f.stride * 3);
	memset(raw + 5*f.stride, 0, f.stride * 3);
	compare(&isp, &f, raw, f.width, f.height, false);
	isp.turned = true;
	isp.zoom = 1.713f;
	isp.digital = 3.27f;
	compare(&isp, &f, raw, 987, 743, true);
	if (path) {
		struct {
			char magic[8];
			uint32_t width, height, stride, format, bayer, frames, bytes, source;
			char chip[16];
			uint32_t last;
		} info;
		FILE *file = fopen(path, "rb");
		assert(file && fread(&info, 1, sizeof(info), file) == sizeof(info));
		assert(!memcmp(info.magic, "RWCAM001", 8) && !memcmp(info.chip, f.chip, sizeof(f.chip)) &&
		    info.width == f.width && info.height == f.height && info.stride == f.stride &&
		    info.format == 1 && info.source == 1 && !info.bayer && info.bytes == bytes && info.last < info.frames);
		assert(!fseek(file, 4096 + info.last * bytes, SEEK_SET) && fread(raw, 1, bytes, file) == bytes);
		fclose(file);
	}
	isp.turned = false;
	isp.zoom = 1;
	isp.digital = 1;
	compare(&isp, &f, raw, 4224, 2376, false);
	free(raw);
}

int main(int argc, char **argv)
{
	assert(argc == 1 || argc == 3);
	check_sensor((struct hakios_camera_frame){ .width = 4000, .height = 3000, .stride = 5008,
	    .format = 1, .bayer = 0, .black = 64, .chip = "IMX586" }, argc == 3 ? argv[1] : NULL);
	check_sensor((struct hakios_camera_frame){ .width = 4656, .height = 2608, .stride = 5824,
	    .format = 1, .bayer = 0, .black = 64, .chip = "IMX481" }, argc == 3 ? argv[2] : NULL);
}
