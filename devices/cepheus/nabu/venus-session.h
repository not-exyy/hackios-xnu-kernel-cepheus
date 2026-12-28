/* One serialized, nonblocking AVC session on an exclusive SM8150 HFI transport. */
#ifndef CEPHEUS_VENUS_SESSION_H
#define CEPHEUS_VENUS_SESSION_H

#include <stdbool.h>
#include "venus-hfi.h"

#define VENUS_IOVA_FIRST 0x25800000u
#define VENUS_IOVA_END   0xe0000000u
#define VENUS_CP_IOVA    0x01000000u
#define VENUS_CP_BYTES   65536u
#define VENUS_SESSION_SLOTS 50u

struct venus_session_config {
	uint64_t queues_iova; /* Start of the whole 3 MiB UC region. */
	uint32_t session, bitrate, core_mask, inputs, outputs;
};

enum venus_session_state {
	VENUS_NEW, VENUS_SYS, VENUS_OPEN, VENUS_SETUP, VENUS_REQUIREMENTS,
	VENUS_BIND, VENUS_OUTPUT_SIZE, VENUS_REGISTER, VENUS_LOAD, VENUS_START,
	VENUS_RUNNING, VENUS_DRAINING, VENUS_EOS, VENUS_FLUSH, VENUS_STOP,
	VENUS_UNLOAD, VENUS_RELEASE, VENUS_END, VENUS_CLOSED, VENUS_FAILED
};

struct venus_slot {
	uint32_t type, minimum_bytes, alignment, contiguous;
	uint32_t iova, bytes;
	struct venus_hfi_cmd pending; /* word[0] != 0 while owned by firmware */
};

/* Store outside the kernel stack. After init the owner may set cp_persist
 * before the requirements reply if it holds a separate CP_NON_PIXEL mapping
 * for the whole session. Otherwise treat the fields as read-only. */
struct venus_session {
	struct venus_hfi hfi;
	struct venus_session_config config;
	enum venus_session_state state;
	uint32_t expected, cursor, count, bound, next_tag;
	uint64_t last_input, last_output;
	uint32_t have_input, have_output;
	bool cp_persist;
	struct venus_slot slot[VENUS_SESSION_SLOTS];
};

/* Supply a freshly initialized HFI table and mapped nonsecure IOVAs. Init only
 * validates host state. The first step sends SYS_INIT after firmware boot. */
int venus_session_init(struct venus_session *s, const struct venus_hfi *h,
    const struct venus_session_config *config);
/* At most one MSG read or CMD write. On success a nonzero reply->type
 * identifies a decoded message. Honor *kick, drain DBG separately and bound
 * the wait externally. AGAIN means no progress. Only RUNNING permits input. */
int venus_session_step(struct venus_session *s, uint32_t *rx, uint32_t capacity,
    struct venus_hfi_reply *reply, uint32_t *kick);
/* In BIND supply caller-owned slots 0..count-1. Retain all mappings until
 * CLOSED. On FAILED or timeout, quiesce hardware before reclaiming memory. */
int venus_session_bind(struct venus_session *s, uint32_t index, uint64_t iova, uint32_t bytes);
/* Queue an output with pts_us=eos=0, an input with a monotonic timestamp,
 * or a final empty input with pts_us=0 and eos=1 to request a drain. */
int venus_session_queue(struct venus_session *s, uint32_t index, uint64_t pts_us,
    uint32_t eos, uint32_t *kick);
/* Call after EOS for lossless teardown, or in RUNNING to discard pending work.
 * Continue stepping until CLOSED, including matching each RELEASE_DONE. */
int venus_session_close(struct venus_session *s);

#endif
