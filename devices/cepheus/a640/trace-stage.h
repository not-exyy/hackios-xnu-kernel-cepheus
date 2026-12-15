/* Runs on the main EFI application thread before USB initialization.
 * Only the HakiOS RAM reservation, GOP and public EFI Boot Services are used. */
#include <stdbool.h>
#include "trace-ram.h"
#include "trace-display.h"
enum trace_event { TRACE_CALL, TRACE_RETURN, TRACE_META };
static unsigned trace_count;
static bool trace_ram_ready;
static uint64_t confirmed_revision;
static void
trace_point(unsigned code)
{
	if (trace_ram_ready) {
		unsigned slot = ++trace_count;
		enum trace_ram_result s = trace_ram_mark(TRACE_NONCE, slot);
		if (s != TRACE_RAM_OK) trace_ram_ready = false;
		print("trace: code %d slot %d ram %d\n", (uint64_t)code, (uint64_t)slot, (uint64_t)s);
	}
	trace_digits(code);
}
static void
trace_mark(enum trace_event event, uint64_t a, uint64_t b, uint64_t c)
{
	if (event == TRACE_META) confirmed_revision = b;
	trace_point(11 + (unsigned)event);
	print("trace: locate event %d values %x %x %x\n", (uint64_t)event, a, b, c);
}
#include "trace-npa.h"
#if TRACE_MODE == 4
#include "trace-clock.h"
#elif TRACE_MODE >= 2
#include "trace-resource.h"
#endif

static void
trace_boot(void)
{
	if (!PLAT || !str_eq(PLAT->name, "cepheus") || !trace_has_display()) {
		print("trace: board or framebuffer does not match; stopped\n");
		return;
	}
	screen_quiet = 1; /* only our two digits occupy the middle of the display */
	unsigned before = 0;
	enum trace_ram_result prior = trace_ram_read(TRACE_NONCE, &before);
	print("trace: mode %d nonce %x previous %d steps %d before USB\n",
	    (uint64_t)TRACE_MODE, (uint64_t)TRACE_NONCE, (uint64_t)prior, (uint64_t)before);
#if TRACE_MODE == 0
	/* Reader never initializes the page. */
	trace_digits(prior == TRACE_RAM_OK ? 70 + before : prior == TRACE_RAM_ABSENT ? 80 : 81);
#else
	if (prior == TRACE_RAM_OK) {
		print("trace: nonce already used; use the reader or a fresh nonce\n");
		trace_digits(82);
		return;
	}
	trace_ram_ready = trace_ram_begin(TRACE_NONCE) == TRACE_RAM_OK;
#if TRACE_MODE == 4
	trace_clock_check();
#else
	trace_digits(10);
	BS->stall(1000000);
	if (!trace_npa_locate_revision(BS, ST->con_out) || confirmed_revision != 0x10002) {
		trace_digits(19);
		return;
	}
#if TRACE_MODE == 1
	trace_point(14);
	print("trace: control completed\n");
#else
	trace_resource_check();
#endif
#endif
#endif
}
