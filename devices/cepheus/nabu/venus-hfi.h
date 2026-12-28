/*
 * SM8150 Venus VPU 5, downstream HFI 4xx. See venus-hfi.md for ABI sources.
 * All sizes and offsets in this API are bytes. Values on the wire are LE32.
 */
#ifndef CEPHEUS_VENUS_HFI_H
#define CEPHEUS_VENUS_HFI_H

#include <stdint.h>

enum {
	VENUS_HFI_OK = 0,
	VENUS_HFI_AGAIN = -1,       /* Empty receive queue or full transmit queue. */
	VENUS_HFI_INVALID = -2,     /* Invalid caller argument. */
	VENUS_HFI_CORRUPT = -3,     /* Invalid queue or packet. Stop the transport. */
	VENUS_HFI_SPACE = -4,       /* Retry receive with a larger buffer. */
	VENUS_HFI_UNSUPPORTED = -5
};

enum {
	VENUS_HFI_CMD = 0, VENUS_HFI_MSG = 1, VENUS_HFI_DBG = 2,
	VENUS_HFI_TABLE_BYTES = 456,
	VENUS_HFI_RING_BYTES = 1024 * 50 * 16,
	VENUS_HFI_SHARED_BYTES = 3 * 1024 * 1024,
	VENUS_HFI_QUEUE_BYTES = VENUS_HFI_SHARED_BYTES - 2 * 4096,
	VENUS_HFI_RX_BYTES = 12 * 1024
};

struct venus_hfi {
	volatile uint32_t *base;
	uint32_t iova;
};

struct venus_hfi_cmd {
	uint32_t word[16];
};

/*
 * Supply private, zeroed, coherent or uncached memory before starting firmware.
 * Keep it mapped for the lifetime of the transport. Serialize callers per queue.
 * Signal Venus after a successful send/receive if *kick is 1. Drain both RX
 * queues until AGAIN. Use a separate, non-stack RX buffer for large messages.
 */
int venus_hfi_init(struct venus_hfi *h, volatile void *base, uint32_t bytes, uint64_t iova);
int venus_hfi_send(struct venus_hfi *h, const struct venus_hfi_cmd *cmd, uint32_t *kick);
int venus_hfi_receive(struct venus_hfi *h, uint32_t queue, uint32_t *dst,
    uint32_t capacity, uint32_t *kick);
/* Destructive offline test in private scratch RAM. Never use on a live queue. */
int venus_hfi_selftest(volatile void *base, uint32_t bytes);

enum {
	VENUS_HFI_H264 = 2,
	VENUS_HFI_INPUT = 1, VENUS_HFI_OUTPUT = 2,
	VENUS_HFI_PERSIST = 4, VENUS_HFI_PERSIST_1 = 5,
	VENUS_HFI_SCRATCH = 6, VENUS_HFI_SCRATCH_1 = 7, VENUS_HFI_SCRATCH_2 = 8,
	VENUS_HFI_EOS = 1, VENUS_HFI_DATA_CORRUPT = 8, VENUS_HFI_END_FRAME = 16,
	VENUS_HFI_SYNC = 32, VENUS_HFI_CODEC_CONFIG = 128,
	VENUS_HFI_STRIDE = 1280, VENUS_HFI_HEIGHT = 720,
	VENUS_HFI_UV_OFFSET = VENUS_HFI_STRIDE * 736,
	VENUS_HFI_NV12_BYTES = VENUS_HFI_UV_OFFSET + VENUS_HFI_STRIDE * 368 + 4096
};

enum venus_hfi_control {
	VENUS_HFI_OPEN, VENUS_HFI_GET_REQUIREMENTS, VENUS_HFI_LOAD,
	VENUS_HFI_START, VENUS_HFI_REQUEST_IDR, VENUS_HFI_FLUSH,
	VENUS_HFI_STOP, VENUS_HFI_UNLOAD, VENUS_HFI_END, VENUS_HFI_ABORT
};

int venus_hfi_sys_init(struct venus_hfi_cmd *cmd);
int venus_hfi_host_power(struct venus_hfi_cmd *cmd);
int venus_hfi_error_log(struct venus_hfi_cmd *cmd);
int venus_hfi_image_version(struct venus_hfi_cmd *cmd);
int venus_hfi_control(struct venus_hfi_cmd *cmd, uint32_t session, enum venus_hfi_control op);

/* Build one property per step, in order, for 720p30 Annex B AVC. */
enum { VENUS_HFI_AVC_STEPS = 16 };
int venus_hfi_avc(struct venus_hfi_cmd *cmd, uint32_t session, uint32_t step,
    uint32_t bitrate, uint32_t core_mask);
int venus_hfi_count(struct venus_hfi_cmd *cmd, uint32_t session, uint32_t port,
    uint32_t actual, uint32_t min_host);
/* Register or release one firmware-requested persist/scratch allocation. */
int venus_hfi_internal(struct venus_hfi_cmd *cmd, uint32_t session, uint32_t type,
    uint64_t iova, uint32_t bytes, uint32_t release);
/* CPU-visible NV12 planes, independent strides. Destination must be disjoint. */
int venus_hfi_pack_planes(void *dst, uint32_t dst_bytes, const void *y,
    uint32_t y_bytes, uint32_t y_stride, const void *uv, uint32_t uv_bytes, uint32_t uv_stride);
/* src has adjacent Y and UV planes, both with src_stride. Use disjoint buffers. */
int venus_hfi_pack_nv12(void *dst, uint32_t dst_bytes, const void *src,
    uint32_t src_bytes, uint32_t src_stride);
int venus_hfi_empty(struct venus_hfi_cmd *cmd, uint32_t session, uint64_t iova,
    uint32_t bytes, uint32_t tag, uint64_t timestamp_us, uint32_t eos);
int venus_hfi_fill(struct venus_hfi_cmd *cmd, uint32_t session, uint64_t iova,
    uint32_t bytes, uint32_t tag);

enum {
	VENUS_HFI_SYS_INIT_DONE = 0x20001, VENUS_HFI_SYS_DEBUG = 0x20004,
	VENUS_HFI_OPEN_DONE = 0x20006, VENUS_HFI_END_DONE = 0x20007,
	VENUS_HFI_SYS_IDLE = 0x20008, VENUS_HFI_SYS_PROPERTY = 0x2000a,
	VENUS_HFI_EVENT = 0x21001, VENUS_HFI_ABORT_DONE = 0x220004,
	VENUS_HFI_LOAD_DONE = 0x221001, VENUS_HFI_START_DONE = 0x221002,
	VENUS_HFI_STOP_DONE = 0x221003, VENUS_HFI_FLUSH_DONE = 0x221006,
	VENUS_HFI_EMPTY_DONE = 0x221007, VENUS_HFI_FILL_DONE = 0x221008,
	VENUS_HFI_PROPERTY = 0x221009, VENUS_HFI_UNLOAD_DONE = 0x22100a,
	VENUS_HFI_RELEASE_DONE = 0x22100c
};

struct venus_hfi_requirement {
	uint32_t bytes, region, minimum, min_host, actual, contiguous, alignment;
};

struct venus_hfi_reply {
	uint32_t type, session, error;
	uint32_t encoder_mask, event, data1, data2;
	uint32_t flags, input_tag, output_tag, iova, offset, allocated, filled, picture;
	uint64_t timestamp_us;
	/* On PROPERTY, bit i indicates a returned entry for firmware type i. */
	uint32_t present;
	struct venus_hfi_requirement req[13];
};

/* A parsed reply can carry a firmware error. Check type/session/error before use. */
int venus_hfi_decode(struct venus_hfi_reply *reply, const uint32_t *packet, uint32_t bytes);
/* Check an EMPTY_DONE or FILL_DONE against the saved outstanding command. */
int venus_hfi_matches(const struct venus_hfi_reply *reply, const struct venus_hfi_cmd *cmd);

#endif
