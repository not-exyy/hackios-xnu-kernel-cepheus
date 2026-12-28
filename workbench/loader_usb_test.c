/* Run the actual loader transport against a USB controller with its own queue
 * and a virtual clock. A host OUT succeeds only when that controller has a
 * receive posted; a software flag alone cannot make a test pass. */
#include <assert.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "../arch/arm64/boot/efi.h"
#include "../arch/arm64/boot/src/block_page.h"

static efi_boot_services services, *BS = &services;
static const void *running_live;
static int block_enabled = 1;
static unsigned block_polls, pets;
static uint64_t ticks;
#define CNTFRQ_EL0 1000ull
#define CNTVCT_EL0 (ticks++)
#define READ_SYSREG(reg) (reg)
#define print(...) ((void)0)
static void wdt_pet(void) { ++pets; }
static void block_poll(void) { ++block_polls; }
static unsigned stages[WATCH_USB_WDT + 1], last_stage, last_detail;
static void watch_stage(uint32_t stage, uint32_t detail)
{
	assert(running_live && stage >= WATCH_USB_RX && stage <= WATCH_USB_WDT);
	++stages[stage];
	last_stage = stage;
	last_detail = detail;
}
#include "../arch/arm64/boot/src/usb.c"

static usb_device_protocol controller;
struct request { void *buf; uint64_t size; };
static struct request rx, tx;
struct event { uint32_t type; usb_device_event_data data; };
static struct event events[64];
static unsigned next_event, last_event, aborts_in, aborts_out, max_events, automatic_tx, rx_submissions;
static int configured, silent_cancel, race_cancel;
static char command[128];

static void push(uint32_t type, usb_device_event_data data)
{
	assert(last_event - next_event < 64);
	events[last_event++ % 64] = (struct event){ type, data };
}
static void notify(uint8_t ep, unsigned status, void *buf, uint64_t bytes)
{
	usb_device_event_data data = {0};
	data.transfer.endpoint_index = ep;
	data.transfer.status = status;
	data.transfer.data_buffer = buf;
	data.transfer.bytes_completed = bytes;
	push(UsbDeviceEventTransferNotification, data);
}
static void cable(int connected, int signal)
{
	configured = connected;
	if (!connected) { rx.buf = NULL; tx.buf = NULL; }
	if (signal) {
		usb_device_event_data data = {0};
		data.device_state = connected ? UsbDeviceStateConnected : UsbDeviceStateDisconnected;
		push(UsbDeviceEventDeviceStateChange, data);
	}
}
static efi_status event(uint32_t *tag, uint64_t *size, usb_device_event_data *data)
{
	++max_events;
	*tag = UsbDeviceEventNoEvent; *size = 0;
	if (next_event != last_event) {
		struct event e = events[next_event++ % 64];
		*tag = e.type; *size = sizeof(e.data); *data = e.data;
	}
	return 0;
}
static efi_status send(uint8_t ep, uint64_t n, void *buf)
{
	struct request *r = ep == USB_EP_OUT ? &rx : &tx;
	assert(ep == USB_EP_IN || ep == USB_EP_OUT);
	if (ep == USB_EP_OUT) ++rx_submissions;
	if (!configured || r->buf) return EFI_ERROR_BIT;
	*r = (struct request){ buf, n };
	if (ep == USB_EP_IN && automatic_tx) {
		notify(ep, UsbDeviceTransferStatusCompleteOK, buf, n);
		r->buf = NULL;
	}
	return 0;
}
static int host_write(const char *text)
{
	size_t n = strlen(text);
	if (!configured || !rx.buf) return 0;
	assert(n <= rx.size);
	memcpy(rx.buf, text, n);
	notify(USB_EP_OUT, UsbDeviceTransferStatusCompleteOK, rx.buf, n);
	rx.buf = NULL;
	return 1;
}
static efi_status abort_request(uint8_t ep)
{
	struct request *r = ep == USB_EP_OUT ? &rx : &tx;
	if (ep == USB_EP_IN) ++aborts_in; else ++aborts_out;
	if (!r->buf) return EFI_ERROR_BIT;
	if (race_cancel && ep == USB_EP_OUT) {
		assert(host_write("getvar:product"));
		return 0;
	}
	if (!silent_cancel) notify(ep, UsbDeviceTransferStatusCancelled, r->buf, 0);
	r->buf = NULL;
	return 0;
}
static efi_status allocate(uint64_t n, void **p)
{
	*p = calloc(1, n);
	assert(*p); return 0;
}
static efi_status freebuf(void *p) { free(p); return 0; }
static efi_status start(usb_device_descriptor_set *desc) { assert(desc->string_count == 5); return 0; }
static efi_status locate(const efi_guid *guid, void *registration, void **out)
{
	(void)guid; (void)registration; *out = &controller; return 0;
}
static int poll(void)
{
	unsigned before = max_events;
	int rc = usb_read_command(command, sizeof(command));
	assert(max_events - before == 1);
	return rc;
}
static void advance(uint64_t ms)
{
	uint64_t end = ticks + ms;
	while (ticks < end) {
		assert(!poll());
		ticks += 4;
	}
}
static void arm(void)
{
	for (unsigned i = 0; !rx.buf && i < 3000; ++i) assert(!poll());
	assert(rx.buf != NULL);
}
static void assert_received(const char *text)
{
	assert(host_write(text));
	for (unsigned i = 0; i < 32; ++i) {
		if (poll()) { assert(!strcmp(command, text)); return; }
	}
	assert(!"controller accepted OUT but loader did not deliver command");
}
static void setup(void)
{
	controller = (usb_device_protocol){ .send = send, .abort_xfer = abort_request, .handle_event = event,
	    .allocate_transfer_buffer = allocate, .free_transfer_buffer = freebuf, .start_ex = start };
	services.locate_protocol = locate;
	assert(usb_start());
	cable(1, 1); arm();
}

static void long_idle(void)
{
	running_live = &controller;
	advance(193000);
	arm(); assert_received("oem screenshot");
	arm(); assert_received("oem log");
	assert(usb_cmd_recoveries > 0);
}
static void silent_queue_loss(void)
{
	/* Controller forgets a request, sends neither disconnect nor cancellation.
	 * A 14-byte OUT now times out exactly as it did on the Mi 9. */
	rx.buf = NULL;
	assert(!host_write("getvar:product"));
	advance(2200);
	arm(); assert_received("getvar:product");
}
static void cable_loss(void)
{
	cable(0, 1); advance(6000);
	unsigned attempts = rx_submissions;
	advance(3000);
	assert(rx_submissions - attempts <= 4);
	cable(1, 0); /* connected notification lost */
	arm(); assert_received("getvar:screen");
}
static void replug(void)
{
	void *old = rx.buf;
	cable(0, 1); cable(1, 1); arm();
	assert(old != rx.buf);
	/* A terminal event for the old connection arrives late. */
	notify(USB_EP_OUT, UsbDeviceTransferStatusCompleteOK, old, 3);
	assert(!poll());
	assert_received("getvar:usb");
}
static void busy_on_reconnect(void)
{
	/* Reset notification arrives but the old transfer is still active. */
	cable(1, 1);
	assert(!poll());
	assert(!poll()); /* Send fails with busy; orphan must be retired. */
	assert(aborts_out > 0);
	arm(); assert_received("getvar:product");
}
static void cancelled(void)
{
	void *buf = rx.buf;
	notify(USB_EP_OUT, UsbDeviceTransferStatusActive, buf, 0);
	assert(!poll() && rx.buf == buf);
	rx.buf = NULL;
	notify(USB_EP_OUT, UsbDeviceTransferStatusCancelled, buf, 0);
	assert(!poll());
	arm(); assert_received("oem log");
}
static void cancel_race(void)
{
	race_cancel = 1; ticks += 2050;
	assert(!poll()); /* abort races a command that was accepted by hardware */
	assert(poll() && !strcmp(command, "getvar:product"));
	for (unsigned i = 0; i < 16; ++i) assert(!poll());
}
static void lost_cancel(void)
{
	silent_cancel = 1;
	ticks += 2050; assert(!poll());
	assert(!rx.buf);
	advance(25); arm();
	assert_received("getvar:result");
}
static void upload_timeout(void)
{
	assert_received("upload");
	running_live = &controller;
	silent_cancel = 1;
	assert(usb_tx((uint8_t *)"OKAY", 4) < 0);
	assert(aborts_in == 1 && !tx.buf && block_polls > 0 && pets > 0);
	assert(stages[WATCH_USB_WAIT] && stages[WATCH_USB_WDT] == pets);
	assert(last_stage == WATCH_USB_WAIT && last_detail == USB_EP_IN);
	/* A delayed completion for the abandoned IN must not finish a new send. */
	void *old = usb_tx_buf[usb_tx_slot ^ 1];
	notify(USB_EP_IN, UsbDeviceTransferStatusCompleteError, old, 0);
	automatic_tx = 1;
	assert(usb_tx((uint8_t *)"OKAY", 4) == 4);
	arm(); assert_received("oem screenshot");
}
static void live_watch(void)
{
	assert_received("getvar:product");
	assert(!last_stage);
	running_live = &controller;
	arm();
	assert(stages[WATCH_USB_EVENT] && last_stage == WATCH_USB_RX);
	assert_received("getvar:screen");
	assert(last_stage == WATCH_USB_COMMAND && last_detail == 0x76746567);
	arm();
	assert_received("x");
	assert(last_stage == WATCH_USB_COMMAND && last_detail == 'x');
}
static void blocking_download(void)
{
	assert_received("download:00000010");
	unsigned char *buffer = usb_rx_buf;
	/* A synchronous transfer must filter stale command completions on EP 1. */
	notify(USB_EP_OUT, UsbDeviceTransferStatusCompleteOK, usb_cmd_buf[0], 3);
	notify(USB_EP_OUT, UsbDeviceTransferStatusActive, buffer, 0);
	notify(USB_EP_OUT, UsbDeviceTransferStatusCompleteOK, buffer, 16);
	assert(usb_rx(buffer, 16) == 16);
}
int main(int argc, char **argv)
{
	static const struct { const char *name; void (*run)(void); } cases[] = {
		{"long_idle",long_idle}, {"silent_queue_loss",silent_queue_loss}, {"cable_loss",cable_loss},
		{"replug",replug}, {"busy_on_reconnect",busy_on_reconnect}, {"cancelled",cancelled},
		{"cancel_race",cancel_race}, {"lost_cancel",lost_cancel}, {"upload_timeout",upload_timeout},
		{"blocking_download",blocking_download}, {"live_watch",live_watch}
	};
	for (unsigned i = 0; i < sizeof(cases)/sizeof(cases[0]); ++i) {
		if (argc == 1) { puts(cases[i].name); continue; }
		if (!strcmp(argv[1], cases[i].name)) {
			setup(); cases[i].run();
			for (unsigned j=0; j<2; ++j) { free(usb_cmd_buf[j]); free(usb_tx_buf[j]); }
			free(usb_rx_buf);
			printf("%s ok\n", cases[i].name); return 0;
		}
	}
	return argc == 1 ? 0 : 2;
}
