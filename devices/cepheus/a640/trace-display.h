/* Two high-contrast decimal digits at the centre of the cepheus GOP.
 * Pixel formats 0/1 have identical black and white. No Boot Service calls. */
static bool
trace_has_display(void)
{
	return GOP && GOP->mode && GOP->mode->info && GOP->mode->info->pixel_format <= 1 &&
	    SCREEN.base == 0x9c000000 && SCREEN.width == 1080 && SCREEN.height == 2340 &&
	    SCREEN.stride == 4320 && GOP->mode->fb_size >= (uint64_t)SCREEN.stride * SCREEN.height;
}

static void
trace_rect(unsigned x, unsigned y, unsigned w, unsigned h, uint32_t value)
{
	for (unsigned row = 0; row < h; row++) {
		volatile uint32_t *line = (volatile uint32_t *)(uintptr_t)
		    (SCREEN.base + (uint64_t)(y + row) * SCREEN.stride + x * 4);
		for (unsigned col = 0; col < w; col++) {
			line[col] = value;
		}
	}
}

static void
trace_digits(unsigned number)
{
	static const unsigned segments[10] = {63,6,91,79,102,109,125,7,127,111};
	static const unsigned rect[7][4] = {
		{20,0,120,20},{140,20,20,120},{140,160,20,120},{20,280,120,20},
		{0,160,20,120},{0,20,20,120},{20,140,120,20}
	};
	if (!trace_has_display() || number > 99) return;
	trace_rect(190,920,700,500,0);
	for (unsigned i = 0; i < 2; i++) {
		unsigned mask = segments[i ? number % 10 : number / 10];
		for (unsigned j = 0; j < 7; j++) {
			if (mask & (1u << j)) {
				trace_rect(340 + 240*i + rect[j][0],1020 + rect[j][1],
				    rect[j][2],rect[j][3],0xffffff);
			}
		}
	}
	clean_dcache(SCREEN.base + 920 * SCREEN.stride, SCREEN.base + 1420 * SCREEN.stride);
}
