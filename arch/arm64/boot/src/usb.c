/* Part of the loader (included by loader.c, not compiled alone): the USB command channel: a small server of the fastboot protocol. */
/* ------------------------------------------------------------------------ */
/* USB command channel: a small fastboot-protocol server.                    */
/*                                                                          */
/* Host side (stock `fastboot` tool):                                        */
/*   fastboot stage payload.bin    download a new "XNUP" payload            */
/*   fastboot oem run [N]          run its kernel (optionally stop at N)    */
/*   fastboot getvar result        blocks until the kernel is back          */
/*   fastboot get_staged log.txt   fetch loader + kernel log                */
/*   fastboot oem hang             stop petting the watchdog (test)         */
/*   fastboot reboot               cold reset                               */

#define USB_EP_OUT   0x01
#define USB_EP_IN    0x81
#define USB_CHUNK    (1024 * 1024)

static usb_device_protocol *USB;
static int download_to_ramdisk;     /* set by "oem ramdisk" for the one download that follows */
static int download_ramdisk_append; /* ... "oem ramdisk append": after what is there (an image over 4 GB, in pieces) */
static uint8_t *usb_rx_buf, *usb_tx_buf[2], *usb_cmd_buf[2];
static unsigned usb_tx_slot, usb_cmd_slot;
static int usb_connected, usb_seen_connected;
enum { CMD_IDLE, CMD_PENDING, CMD_CANCELLING };
static int usb_cmd_state;
static uint64_t usb_cmd_since, usb_retry_at;
static uint64_t usb_cmd_arms, usb_cmd_recoveries, usb_aborts, usb_errors;
static uint64_t usb_last_rx_ms, usb_last_rx_state;

static const uint8_t usb_dev_desc[18] = { 18, 1, 0x10, 0x02, 0, 0, 0, 64, 0xd1, 0x18, 0x0d, 0xd0, 0x00, 0x01, 1, 2, 3, 1 };
static const uint8_t usb_ss_dev_desc[18] = { 18, 1, 0x00, 0x03, 0, 0, 0, 9, 0xd1, 0x18, 0x0d, 0xd0, 0x00, 0x01, 1, 2, 3, 1 };
static const uint8_t usb_cfg_desc[32] = {
	9, 2, 32, 0, 1, 1, 0, 0x80, 0x50,
	9, 4, 0, 0, 2, 0xff, 0x42, 0x03, 4,   /* fastboot interface */
	7, 5, USB_EP_IN, 2, 0x00, 0x02, 0,
	7, 5, USB_EP_OUT, 2, 0x00, 0x02, 0,
};
static const uint8_t usb_ss_cfg_desc[44] = {
	9, 2, 44, 0, 1, 1, 0, 0x80, 0x10,
	9, 4, 0, 0, 2, 0xff, 0x42, 0x03, 4,
	7, 5, USB_EP_IN, 2, 0x00, 0x04, 0,   6, 0x30, 4, 0, 0, 0,
	7, 5, USB_EP_OUT, 2, 0x00, 0x04, 0,  6, 0x30, 4, 0, 0, 0,
};
static const uint8_t usb_qualifier[10] = { 10, 6, 0x00, 0x02, 0xff, 0xff, 0xff, 64, 1, 0 };
static const uint8_t usb_bos[42] = {
	5, 0x0f, 42, 0, 3,
	7, 0x10, 0x02, 0x06, 0, 0, 0,
	10, 0x10, 0x03, 0x00, 0x0e, 0x00, 0x01, 0x07, 0x65, 0x00,
	20, 0x10, 0x0a, 0x00, 0x01, 0, 0, 0, 0x00, 0x11, 0, 0, 0x30, 0x40, 0x0a, 0x00, 0xb0, 0x40, 0x0a, 0x00,
};
static const uint8_t usb_str0[4] = { 4, 3, 0x09, 0x04 };
static const uint8_t usb_str_mfr[8] = { 8, 3, 'X', 0, 'N', 0, 'U', 0 };
static const uint8_t usb_str_prod[20] = { 20, 3, 'x', 0, 'n', 0, 'u', 0, 'l', 0, 'o', 0, 'a', 0, 'd', 0, 'e', 0, 'r', 0 };
static const uint8_t usb_str_serial[20] = { 20, 3, 'x', 0, 'n', 0, 'u', 0, 'l', 0, 'o', 0, 'a', 0, 'd', 0, 'e', 0, 'r', 0 };
static const uint8_t usb_str_iface[18] = { 18, 3, 'f', 0, 'a', 0, 's', 0, 't', 0, 'b', 0, 'o', 0, 'o', 0, 't', 0 };

static void EFIAPI
usb_dummy_notify(void *event, void *ctx)
{
}

static int
usb_start(void)
{
	static const efi_guid usb_guid = HAKIOS_USB_DEVICE_GUID;
	static const efi_guid qcom_usb_guid = QCOM_USB_DEVICE_GUID;
	static const efi_guid init_guid = QCOM_USB_INIT_EVENT_GUID;
	static const void *cfg = usb_cfg_desc, *ss_cfg = usb_ss_cfg_desc;
	static const void *strings[5] = { usb_str0, usb_str_mfr, usb_str_prod, usb_str_serial, usb_str_iface };
	static usb_device_descriptor_set set;
	void *event;

	if (EFI_ERROR(BS->locate_protocol(&usb_guid, NULL, (void **)&USB))) {
		/* Stock Qualcomm UEFI uses its private protocol and event to enable device mode. */
		if (!EFI_ERROR(BS->create_event_ex(0x200 /* EVT_NOTIFY_SIGNAL */, 8 /* TPL_CALLBACK */, usb_dummy_notify, NULL,
		    &init_guid, &event))) {
			BS->signal_event(event);
			BS->close_event(event);
		}
		if (EFI_ERROR(BS->locate_protocol(&qcom_usb_guid, NULL, (void **)&USB))) {
			print("usb: HakiOS and vendor device protocols not found\n");
			return 0;
		}
	}
	set.device_descriptor = usb_dev_desc;
	set.descriptors = &cfg;
	set.ss_device_descriptor = usb_ss_dev_desc;
	set.ss_descriptors = &ss_cfg;
	set.device_qualifier = usb_qualifier;
	set.bos = usb_bos;
	set.string_count = 5;
	set.strings = strings;
	efi_status s = USB->start_ex(&set);
	if (EFI_ERROR(s)) {
		print("usb: start failed %x\n", s);
		return 0;
	}
	/* Keep command DMA distinct from downloads. Alternating buffers distinguish a delayed
	 * completion after cancellation from the replacement on the same endpoint. */
	uint8_t **buffers[] = { &usb_rx_buf, &usb_tx_buf[0], &usb_tx_buf[1], &usb_cmd_buf[0], &usb_cmd_buf[1] };
	for (unsigned i = 0; i < sizeof(buffers) / sizeof(buffers[0]); i++) {
		uint64_t size = i < 3 ? USB_CHUNK : 4096;
		if (EFI_ERROR(USB->allocate_transfer_buffer(size, (void **)buffers[i]))) {
			while (i) { USB->free_transfer_buffer(*buffers[--i]); }
			USB->stop();
			USB = NULL;
			print("usb: no transfer buffers\n");
			return 0;
		}
	}
	print("usb: started\n");
	return 1;
}

static void
usb_abort(uint8_t endpoint)
{
	usb_aborts++;
	if (EFI_ERROR(USB->abort_xfer(endpoint))) { usb_errors++; }
}

static void
usb_drop_command(void)
{
	if (usb_cmd_state != CMD_IDLE) {
		usb_cmd_slot ^= 1;
		usb_cmd_state = CMD_IDLE;
	}
}

static uint32_t
usb_event(usb_device_event_data *data)
{
	uint32_t msg = UsbDeviceEventNoEvent;
	uint64_t size = 0;
	if (EFI_ERROR(USB->handle_event(&msg, &size, data))) {
		usb_errors++;
		return UsbDeviceEventNoEvent;
	}
	if (msg == UsbDeviceEventDeviceStateChange) {
		usb_connected = data->device_state == UsbDeviceStateConnected;
		if (usb_connected) { usb_seen_connected = 1; }
		usb_drop_command();
		usb_retry_at = usb_connected ? 0 : READ_SYSREG(CNTVCT_EL0) + READ_SYSREG(CNTFRQ_EL0);
	}
	return msg;
}

/* One event per pass: the same CPU services live UFS requests between passes. The
 * vendor protocol has no "is the receive still armed?" query. Renew an idle receive
 * periodically, even if a cable or terminal transfer notification went missing. */
static int
usb_read_command(char *cmd, unsigned capacity)
{
	uint64_t now = READ_SYSREG(CNTVCT_EL0), freq = READ_SYSREG(CNTFRQ_EL0);
	usb_device_event_data data = {0};
	if (running_live) { watch_stage(WATCH_USB_EVENT, 0); }
	uint32_t msg = usb_event(&data);
	if (msg == UsbDeviceEventDeviceStateChange) { return 0; }
	if (msg == UsbDeviceEventTransferNotification && data.transfer.endpoint_index == USB_EP_OUT &&
	    usb_cmd_state != CMD_IDLE && (data.transfer.data_buffer == usb_cmd_buf[usb_cmd_slot] ||
	    (data.transfer.data_buffer == NULL && (usb_cmd_state == CMD_CANCELLING || usb_cmd_buf[usb_cmd_slot][0]))) &&
	    data.transfer.status != UsbDeviceTransferStatusActive) {
		uint64_t n = data.transfer.bytes_completed;
		if (data.transfer.status == UsbDeviceTransferStatusCompleteOK && n > 0 && n < capacity && usb_cmd_buf[usb_cmd_slot][0]) {
			memcpy(cmd, usb_cmd_buf[usb_cmd_slot], n);
			cmd[n] = 0;
			if (running_live) {
				uint32_t detail = 0;
				memcpy(&detail, cmd, n < sizeof(detail) ? n : sizeof(detail));
				watch_stage(WATCH_USB_COMMAND, detail);
			}
			usb_last_rx_state = usb_cmd_state;
			usb_last_rx_ms = (now - usb_cmd_since) * 1000 / freq;
			usb_connected = 1;
			usb_drop_command();
			usb_retry_at = 0;
			return 1;
		}
		usb_drop_command();
	}
	if (usb_cmd_state == CMD_PENDING && now - usb_cmd_since >= 2 * freq) {
		usb_cmd_state = CMD_CANCELLING;
		usb_cmd_since = now;
		usb_cmd_recoveries++;
		usb_abort(USB_EP_OUT);
		return 0;
	}
	/* Some devices deliver the cancel completion later, or none if the queue
	 * disappeared on reset. Allow a racing successful command to finish first. */
	if (usb_cmd_state == CMD_CANCELLING && now - usb_cmd_since >= freq / 50) {
		usb_drop_command();
	}
	if (usb_cmd_state != CMD_IDLE || !usb_seen_connected || now < usb_retry_at) { return 0; }
	/* After the first configuration, let Send test readiness if a subsequent
	 * Connected notification was lost. Back off while the cable is absent. */
	memset(usb_cmd_buf[usb_cmd_slot], 0, capacity);
	if (running_live) { watch_stage(WATCH_USB_RX, 0); }
	if (EFI_ERROR(USB->send(USB_EP_OUT, 511, usb_cmd_buf[usb_cmd_slot]))) {
		usb_errors++;
		usb_retry_at = now + (usb_connected ? freq / 4 : freq);
		/* Send may report busy for an old receive that survived bus reset. */
		usb_abort(USB_EP_OUT);
		return 0;
	}
	usb_cmd_arms++;
	usb_cmd_state = CMD_PENDING;
	usb_cmd_since = now;
	return 0;
}

/* For synchronous data transfers. A live kernel needs this CPU back for UFS;
 * never leave an uncollected DMA request behind on timeout. */
static int64_t
usb_wait(uint8_t endpoint, const void *buffer, uint64_t limit)
{
	static uint64_t last_pet;
	uint64_t freq = READ_SYSREG(CNTFRQ_EL0), began = READ_SYSREG(CNTVCT_EL0);
	for (;;) {
		usb_device_event_data data = {0};
		if (running_live) { watch_stage(WATCH_USB_WAIT, endpoint); }
		uint32_t msg = usb_event(&data);
		if (msg == UsbDeviceEventDeviceStateChange) {
			usb_abort(endpoint);
			return -1;
		}
		if (msg == UsbDeviceEventTransferNotification && data.transfer.endpoint_index == endpoint &&
		    (data.transfer.data_buffer == buffer || data.transfer.data_buffer == NULL) && data.transfer.status != UsbDeviceTransferStatusActive) {
			return data.transfer.status == UsbDeviceTransferStatusCompleteOK && data.transfer.bytes_completed <= limit
			    ? (int64_t)data.transfer.bytes_completed : -1;
		}
		uint64_t now = READ_SYSREG(CNTVCT_EL0);
		if (now - began >= (running_live ? 3 : 30) * freq) {
			usb_abort(endpoint);
			return -1;
		}
		if (running_live && block_enabled) { block_poll(); }
		if (now - last_pet > freq) {
			last_pet = now;
			if (running_live) { watch_stage(WATCH_USB_WDT, 0); }
			wdt_pet();
		}
	}
}

static int64_t
usb_rx(uint8_t *buf, uint64_t len)
{
	if (EFI_ERROR(USB->send(USB_EP_OUT, len, buf))) { return -1; }
	return usb_wait(USB_EP_OUT, buf, len);
}

static int64_t
usb_tx(const uint8_t *data, uint64_t len)
{
	uint8_t *buf = usb_tx_buf[usb_tx_slot];
	memcpy(buf, data, len);
	if (EFI_ERROR(USB->send(USB_EP_IN, len, buf))) {
		usb_abort(USB_EP_IN);
		usb_tx_slot ^= 1;
		return -1;
	}
	int64_t n = usb_wait(USB_EP_IN, buf, len);
	if (n != (int64_t)len) {
		usb_tx_slot ^= 1;
		return -1;
	}
	return n;
}

static void
fb_reply(const char *code, const char *text)
{
	uint8_t reply[64];
	uint32_t n = 0;
	for (; *code; code++) {
		reply[n++] = (uint8_t)*code;
	}
	for (; *text && n < 63; text++) {
		reply[n++] = (uint8_t)*text;
	}
	usb_tx(reply, n);
}

static int
fb_reply_data(uint64_t len)
{
	char msg[13] = "DATA00000000";
	for (int i = 0; i < 8; i++) {
		msg[4 + i] = "0123456789abcdef"[(len >> (28 - 4 * i)) & 0xf];
	}
	return usb_tx((const uint8_t *)msg, 12) == 12;
}

static int
starts_with(const char *s, const char *prefix)
{
	while (*prefix) {
		if (*s++ != *prefix++) {
			return 0;
		}
	}
	return 1;
}

/*
 * One command from the host. While a kernel runs on another core (running_live) only what does
 * not disturb it: questions, the screen, the log so far, and "oem stop".
 */
