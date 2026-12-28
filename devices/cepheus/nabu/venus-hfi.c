/*
 * SM8150 Venus HFI transport and encoder messages. ABI reference
 * MiCode/Xiaomi_Kernel_OpenSource 192eca8550f95c2eec58a474793d1d93fc1b3b67
 * drivers/media/platform/msm/vidc/{venus_hfi,vidc_hfi,vidc_hfi_helper}.h,
 * venus_hfi.c, hfi_packetization.c and hfi_response_handler.c
 * (The Linux Foundation, GPL-2.0-only). Independent implementation.
 */
#include "venus-hfi.h"

#if __BYTE_ORDER__ != __ORDER_LITTLE_ENDIAN__
#error "Venus HFI requires a little-endian host"
#endif

enum {
	TABLE_HEADER = 72, Q_HEADER = 14, Q_WORDS = VENUS_HFI_RING_BYTES / 4,
	Q_TYPE = 0x01010000, Q_RX = 8, Q_TX = 9, Q_READ = 12, Q_WRITE = 13
};

_Static_assert((TABLE_HEADER + 3 * Q_HEADER) * 4 == VENUS_HFI_TABLE_BYTES, "HFI table");
_Static_assert(VENUS_HFI_TABLE_BYTES + 3 * VENUS_HFI_RING_BYTES <= VENUS_HFI_QUEUE_BYTES,
    "HFI ring storage");

static void
hfi_barrier(void)
{
#if defined(__aarch64__) || defined(__arm64__)
	/* The VPU is outside the CPU's inner shareability domain. */
	__asm__ volatile ("dmb sy" ::: "memory");
#else
	__atomic_thread_fence(__ATOMIC_SEQ_CST);
#endif
}

static int
hfi_range(uint64_t iova, uint32_t bytes)
{
	return iova && iova <= 0xffffffffu && bytes && bytes - 1 <= 0xffffffffu - iova;
}

static uint32_t
hfi_ring_offset(uint32_t q)
{
	return VENUS_HFI_TABLE_BYTES + q * VENUS_HFI_RING_BYTES;
}

int
venus_hfi_init(struct venus_hfi *h, volatile void *base, uint32_t bytes, uint64_t iova)
{
	volatile uint32_t *p = base;
	if (!h || !p || ((uintptr_t)p & 3) || bytes < VENUS_HFI_QUEUE_BYTES ||
	    (iova & 4095) || !hfi_range(iova, VENUS_HFI_SHARED_BYTES))
		return VENUS_HFI_INVALID;

	/* Leave the downstream host pointer slot zero. Do not expose a kernel VA. */
	for (uint32_t i = 0; i < VENUS_HFI_TABLE_BYTES / 4; i++)
		p[i] = 0;
	p[1] = VENUS_HFI_TABLE_BYTES;
	p[2] = TABLE_HEADER * 4;
	p[3] = Q_HEADER * 4;
	p[4] = p[5] = 3;
	p[8] = 0x5f6d736d; /* "msm_v4l2_vidc" */
	p[9] = 0x326c3476;
	p[10] = 0x6469765f;
	p[11] = 'c';
	for (uint32_t i = 0; i < 3; i++) {
		volatile uint32_t *q = p + TABLE_HEADER + Q_HEADER * i;
		q[0] = 1;
		q[1] = (uint32_t)iova + hfi_ring_offset(i);
		q[2] = Q_TYPE | i;
		q[3] = Q_WORDS;
		q[6] = q[7] = 1;
		q[Q_RX] = i != VENUS_HFI_DBG;
	}
	hfi_barrier();
	h->base = p;
	h->iova = (uint32_t)iova;
	return VENUS_HFI_OK;
}

struct hfi_ring {
	volatile uint32_t *header, *data;
	uint32_t read, write;
};

static int
hfi_ring_open(const struct venus_hfi *h, uint32_t id, struct hfi_ring *r)
{
	if (!h || !h->base)
		return VENUS_HFI_INVALID;
	/* Bounds and pointers come exclusively from the host's fixed layout. */
	volatile uint32_t *q = h->base + TABLE_HEADER + id * Q_HEADER;
	if (q[0] != 1 || q[1] != h->iova + hfi_ring_offset(id) ||
	    q[2] != (Q_TYPE | id) || q[3] != Q_WORDS || q[4] != 0)
		return VENUS_HFI_CORRUPT;
	r->header = q;
	r->data = h->base + hfi_ring_offset(id) / 4;
	r->read = q[Q_READ];
	r->write = q[Q_WRITE];
	hfi_barrier();
	if (r->read >= Q_WORDS || r->write >= Q_WORDS)
		return VENUS_HFI_CORRUPT;
	return VENUS_HFI_OK;
}

static uint32_t
hfi_used(const struct hfi_ring *r)
{
	if (r->write >= r->read)
		return r->write - r->read;
	return Q_WORDS - r->read + r->write;
}

static int
hfi_packet_size(uint32_t bytes, uint32_t max)
{
	return bytes >= 8 && !(bytes & 3) && bytes <= max;
}

int
venus_hfi_send(struct venus_hfi *h, const struct venus_hfi_cmd *cmd, uint32_t *kick)
{
	struct hfi_ring r;
	if (!kick)
		return VENUS_HFI_INVALID;
	*kick = 0;
	if (!cmd || !hfi_packet_size(cmd->word[0], sizeof(cmd->word)))
		return VENUS_HFI_INVALID;
	uint32_t count = cmd->word[0] / 4;
	int rc = hfi_ring_open(h, VENUS_HFI_CMD, &r);
	if (rc)
		return rc;

	/* Keep one word free so equal indices always mean empty. Recheck after
	 * requesting a wakeup in case firmware already made progress. */
	if (count >= Q_WORDS - hfi_used(&r)) {
		r.header[Q_TX] = 1;
		hfi_barrier();
		r.read = r.header[Q_READ];
		hfi_barrier();
		if (r.read >= Q_WORDS)
			return VENUS_HFI_CORRUPT;
		if (count >= Q_WORDS - hfi_used(&r))
			return VENUS_HFI_AGAIN;
	}
	r.header[Q_TX] = 0;
	for (uint32_t i = 0; i < count; i++) {
		r.data[r.write] = cmd->word[i];
		if (++r.write == Q_WORDS)
			r.write = 0;
	}
	hfi_barrier();
	r.header[Q_WRITE] = r.write;
	hfi_barrier();
	*kick = r.header[Q_RX] == 1;
	return VENUS_HFI_OK;
}

int
venus_hfi_receive(struct venus_hfi *h, uint32_t id, uint32_t *dst,
    uint32_t capacity, uint32_t *kick)
{
	struct hfi_ring r;
	if (!kick)
		return VENUS_HFI_INVALID;
	*kick = 0;
	if (!dst || (id != VENUS_HFI_MSG && id != VENUS_HFI_DBG))
		return VENUS_HFI_INVALID;
	int rc = hfi_ring_open(h, id, &r);
	if (rc)
		return rc;
	if (r.read == r.write) {
		r.header[Q_RX] = id == VENUS_HFI_MSG;
		hfi_barrier();
		r.write = r.header[Q_WRITE];
		hfi_barrier();
		if (r.write >= Q_WORDS)
			return VENUS_HFI_CORRUPT;
		if (r.read == r.write)
			return VENUS_HFI_AGAIN;
	}

	uint32_t bytes = r.data[r.read];
	if (!hfi_packet_size(bytes, VENUS_HFI_RX_BYTES) || bytes / 4 > hfi_used(&r))
		return VENUS_HFI_CORRUPT;
	if (bytes > capacity)
		return VENUS_HFI_SPACE;
	/* Use the size already checked, even if the peer alters the first word. */
	dst[0] = bytes;
	for (uint32_t i = 1; i < bytes / 4; i++) {
		if (++r.read == Q_WORDS)
			r.read = 0;
		dst[i] = r.data[r.read];
	}
	if (++r.read == Q_WORDS)
		r.read = 0;
	hfi_barrier();
	r.header[Q_RX] = id == VENUS_HFI_MSG && r.read == r.write;
	r.header[Q_READ] = r.read;
	hfi_barrier();
	*kick = r.header[Q_TX] == 1;
	return VENUS_HFI_OK;
}

enum {
	SET_PROPERTY = 0x11001, BUFFER_REQUIREMENTS = 0x202001,
	EMPTY_BUFFER = 0x211004, FILL_BUFFER = 0x211005, FLUSH_ALL = 0x1000004
};

int
venus_hfi_sys_init(struct venus_hfi_cmd *cmd)
{
	if (!cmd)
		return VENUS_HFI_INVALID;
	*cmd = (struct venus_hfi_cmd){ { 12, 0x10001, 1 } }; /* OX */
	return VENUS_HFI_OK;
}

/* The host retains software control of both MVS domains. Match the
 * downstream SET_PROPERTY sizes, including the reserved trailing word. */
int
venus_hfi_host_power(struct venus_hfi_cmd *cmd)
{
	if (!cmd) return VENUS_HFI_INVALID;
	*cmd = (struct venus_hfi_cmd){ { 24, 0x10005, 1, 5, 0, 0 } };
	return VENUS_HFI_OK;
}

int
venus_hfi_error_log(struct venus_hfi_cmd *cmd)
{
	if (!cmd) return VENUS_HFI_INVALID;
	*cmd = (struct venus_hfi_cmd){ { 28, 0x10005, 1, 1, 0x18, 1, 0 } };
	return VENUS_HFI_OK;
}

int
venus_hfi_image_version(struct venus_hfi_cmd *cmd)
{
	if (!cmd)
		return VENUS_HFI_INVALID;
	*cmd = (struct venus_hfi_cmd){ { 16, 0x10006, 1, 6 } };
	return VENUS_HFI_OK;
}

int
venus_hfi_control(struct venus_hfi_cmd *cmd, uint32_t session, enum venus_hfi_control op)
{
	if (!cmd || !session)
		return VENUS_HFI_INVALID;
	uint32_t type;
	switch (op) {
	case VENUS_HFI_OPEN:
		*cmd = (struct venus_hfi_cmd){ { 20, 0x10007, session, 1, VENUS_HFI_H264 } };
		return VENUS_HFI_OK;
	case VENUS_HFI_GET_REQUIREMENTS:
		*cmd = (struct venus_hfi_cmd){ { 20, 0x211009, session, 1, BUFFER_REQUIREMENTS } };
		return VENUS_HFI_OK;
	case VENUS_HFI_REQUEST_IDR:
		*cmd = (struct venus_hfi_cmd){ { 20, SET_PROPERTY, session, 1, 0x2006004 } };
		return VENUS_HFI_OK;
	case VENUS_HFI_FLUSH:
		*cmd = (struct venus_hfi_cmd){ { 16, 0x211008, session, FLUSH_ALL } };
		return VENUS_HFI_OK;
	case VENUS_HFI_LOAD:   type = 0x211001; break;
	case VENUS_HFI_START:  type = 0x211002; break;
	case VENUS_HFI_STOP:   type = 0x211003; break;
	case VENUS_HFI_UNLOAD: type = 0x21100c; break;
	case VENUS_HFI_END:    type = 0x10008; break;
	case VENUS_HFI_ABORT:  type = 0x210001; break;
	default: return VENUS_HFI_INVALID;
	}
	*cmd = (struct venus_hfi_cmd){ { 12, type, session } };
	return VENUS_HFI_OK;
}

int
venus_hfi_avc(struct venus_hfi_cmd *cmd, uint32_t session, uint32_t step,
    uint32_t bitrate, uint32_t core_mask)
{
	/* Work route and mode follow the VPU 5 VBR policy in msm_vidc_clocks.c.
	 * The caller selects an available video core. This does not power it on. */
	enum { TARGET = 0x2006001, VIDEOCORES = 0x2002 };
	static const struct {
		uint32_t property, words, a, b, c;
	} setup[] = {
		{ 0x1001,    3, VENUS_HFI_OUTPUT, 1280, 720 },
		{ 0x1001,    3, VENUS_HFI_INPUT, 1280, 720 },
		{ 0x1003,    2, VENUS_HFI_INPUT, 2, 0 },        /* linear NV12 */
		{ 0x2001,    2, VENUS_HFI_OUTPUT, 30 << 16, 0 },
		{ 0x1005,    2, 1, 0x200, 0 },                  /* Baseline level 3.1 */
		{ 0x2005002, 2, 1, 1, 0 },                      /* CAVLC, model 0 */
		{ 0x100b,    1, 1, 0, 0 },                      /* Annex B */
		{ 0x2005004, 1, 0x1000003, 0, 0 },              /* VBR, constant fps */
		{ TARGET,    2, 0, 0xff, 0 },                   /* all layers */
		{ 0x2006003, 2, 29, 0, 0 },                     /* 29 P, no B */
		{ 0x2006002, 1, 1, 0, 0 },                      /* every I is IDR */
		{ 0x2006008, 1, 1, 0, 0 },                      /* SPS/PPS at sync */
		{ 0x1017,    1, 2, 0, 0 },                      /* work route */
		{ 0x1015,    1, 2, 0, 0 },                      /* work mode */
		{ 0x200600e, 1, 1, 0, 0 },                      /* max quality */
		{ VIDEOCORES,1, 0, 0, 0 }
	};
	_Static_assert(sizeof(setup) / sizeof(setup[0]) == VENUS_HFI_AVC_STEPS, "AVC steps");
	if (!cmd || !session || step >= VENUS_HFI_AVC_STEPS ||
	    bitrate < 32000 || bitrate > 14000000 || !core_mask || core_mask > 3)
		return VENUS_HFI_INVALID;
	*cmd = (struct venus_hfi_cmd){ { 20 + 4 * setup[step].words, SET_PROPERTY,
	    session, 1, setup[step].property, setup[step].a, setup[step].b, setup[step].c } };
	if (setup[step].property == TARGET)
		cmd->word[5] = bitrate;
	else if (setup[step].property == VIDEOCORES)
		cmd->word[5] = core_mask;
	return VENUS_HFI_OK;
}

int
venus_hfi_count(struct venus_hfi_cmd *cmd, uint32_t session, uint32_t port,
    uint32_t actual, uint32_t min_host)
{
	if (!cmd || !session || (port != VENUS_HFI_INPUT && port != VENUS_HFI_OUTPUT) ||
	    !min_host || actual < min_host)
		return VENUS_HFI_INVALID;
	*cmd = (struct venus_hfi_cmd){ { 32, SET_PROPERTY, session, 1, 0x201001,
	    port, actual, min_host } };
	return VENUS_HFI_OK;
}

int
venus_hfi_internal(struct venus_hfi_cmd *cmd, uint32_t session, uint32_t type,
    uint64_t iova, uint32_t bytes, uint32_t release)
{
	if (!cmd || !session || type < VENUS_HFI_PERSIST || type > VENUS_HFI_SCRATCH_2 ||
	    !hfi_range(iova, bytes) || release > 1)
		return VENUS_HFI_INVALID;
	/* Word 6 is either min_buffer_size or response_required. */
	*cmd = (struct venus_hfi_cmd){ { 36, release ? 0x21100b : 0x11002, session,
	    type, bytes, 0, release ? 1u : bytes, 1, (uint32_t)iova } };
	return VENUS_HFI_OK;
}

static int
hfi_plane_ok(void *dst, const void *src, uint32_t bytes, uint32_t stride, uint32_t rows)
{
	if (!src || stride < VENUS_HFI_STRIDE || bytes < VENUS_HFI_STRIDE ||
	    (bytes - VENUS_HFI_STRIDE) / (rows - 1) < stride)
		return 0;
	uintptr_t a = (uintptr_t)dst, b = (uintptr_t)src;
	if (a < b)
		return b - a >= VENUS_HFI_NV12_BYTES;
	return a - b >= stride * (rows - 1) + VENUS_HFI_STRIDE;
}

int
venus_hfi_pack_planes(void *dst, uint32_t dst_bytes, const void *y, uint32_t y_bytes,
    uint32_t y_stride, const void *uv, uint32_t uv_bytes, uint32_t uv_stride)
{
	enum { W = VENUS_HFI_STRIDE, H = VENUS_HFI_HEIGHT };
	uint8_t *out = dst;
	if (!out || dst_bytes < VENUS_HFI_NV12_BYTES ||
	    !hfi_plane_ok(dst, y, y_bytes, y_stride, H) ||
	    !hfi_plane_ok(dst, uv, uv_bytes, uv_stride, H/2))
		return VENUS_HFI_INVALID;
	for (uint32_t i = 0; i < H; i++)
		__builtin_memcpy(out + i * W, (const uint8_t *)y + i * y_stride, W);
	__builtin_memset(out + H * W, 0, VENUS_HFI_UV_OFFSET - H * W);
	out += VENUS_HFI_UV_OFFSET;
	for (uint32_t i = 0; i < H/2; i++)
		__builtin_memcpy(out + i * W, (const uint8_t *)uv + i * uv_stride, W);
	__builtin_memset(out + H/2 * W, 128, (368 - H/2) * W);
	__builtin_memset(out + 368 * W, 0, 4096);
	return VENUS_HFI_OK;
}

int
venus_hfi_pack_nv12(void *dst, uint32_t dst_bytes, const void *src,
    uint32_t src_bytes, uint32_t src_stride)
{
	if (!src || src_stride > src_bytes / VENUS_HFI_HEIGHT)
		return VENUS_HFI_INVALID;
	uint32_t y_bytes = VENUS_HFI_HEIGHT * src_stride;
	return venus_hfi_pack_planes(dst, dst_bytes, src, y_bytes, src_stride,
	    (const uint8_t *)src + y_bytes, src_bytes - y_bytes, src_stride);
}

int
venus_hfi_empty(struct venus_hfi_cmd *cmd, uint32_t session, uint64_t iova,
    uint32_t bytes, uint32_t tag, uint64_t timestamp_us, uint32_t eos)
{
	if (!cmd || !session || !hfi_range(iova, bytes) || eos > 1 ||
	    (!eos && bytes < VENUS_HFI_NV12_BYTES))
		return VENUS_HFI_INVALID;
	/* ETB for the encoder uses the uncompressed plane-0 form. The last
	 * command is an empty, separately mapped EOS buffer. */
	*cmd = (struct venus_hfi_cmd){ { 64, EMPTY_BUFFER, session, 0,
	    (uint32_t)(timestamp_us >> 32), (uint32_t)timestamp_us, eos, 0, 0,
	    bytes, eos ? 0u : VENUS_HFI_NV12_BYTES, 0, tag, (uint32_t)iova,
	    eos ? (uint32_t)iova : 0u, 0 } };
	return VENUS_HFI_OK;
}

int
venus_hfi_fill(struct venus_hfi_cmd *cmd, uint32_t session, uint64_t iova,
    uint32_t bytes, uint32_t tag)
{
	if (!cmd || !session || !hfi_range(iova, bytes))
		return VENUS_HFI_INVALID;
	*cmd = (struct venus_hfi_cmd){ { 44, FILL_BUFFER, session, 0, 0, bytes,
	    0, tag, (uint32_t)iova, 0, 0 } };
	return VENUS_HFI_OK;
}

static int
hfi_requirements(struct venus_hfi_reply *reply, const uint32_t *p, uint32_t n)
{
	if (n < 5 || p[3] != 1)
		return VENUS_HFI_CORRUPT;
	if (p[4] != BUFFER_REQUIREMENTS)
		return VENUS_HFI_UNSUPPORTED;
	if (n < 13 || (n - 5) % 8)
		return VENUS_HFI_CORRUPT;

	for (uint32_t i = 5; i < n; i += 8) {
		uint32_t type = p[i];
		if (!type || type >= sizeof(reply->req) / sizeof(reply->req[0]))
			return VENUS_HFI_UNSUPPORTED;
		if (reply->present & (1u << type))
			return VENUS_HFI_CORRUPT;
		reply->present |= 1u << type;
		reply->req[type] = (struct venus_hfi_requirement){
		    p[i+1], p[i+2], p[i+3], p[i+4], p[i+5], p[i+6], p[i+7] };
	}
	return VENUS_HFI_OK;
}

int
venus_hfi_decode(struct venus_hfi_reply *reply, const uint32_t *p, uint32_t bytes)
{
	if (!reply || !p)
		return VENUS_HFI_INVALID;
	*reply = (struct venus_hfi_reply){ 0 };
	if (!hfi_packet_size(bytes, VENUS_HFI_RX_BYTES) || p[0] != bytes)
		return VENUS_HFI_CORRUPT;

	uint32_t n = bytes / 4;
	reply->type = p[1];
	switch (reply->type) {
	case VENUS_HFI_SYS_INIT_DONE:
		if (n < 5 || p[3] > n - 4)
			return VENUS_HFI_CORRUPT;
		reply->error = p[2];
		if (reply->error)
			return VENUS_HFI_OK;
		/* Downstream reports decoder and encoder masks as the first property.
		 * Leave the variable-length capability records opaque. */
		if (!p[3] || n < 7 || p[3] - 1 > n - 7)
			return VENUS_HFI_CORRUPT;
		if (p[4] != 0x1009)
			return VENUS_HFI_UNSUPPORTED;
		reply->encoder_mask = p[6];
		return VENUS_HFI_OK;
	case VENUS_HFI_SYS_PROPERTY:
		if (n < 4 || p[2] != 1)
			return VENUS_HFI_CORRUPT;
		if (p[3] != 6)
			return VENUS_HFI_UNSUPPORTED;
		/* Binary version field at byte 16 contains embedded NULs. */
		return bytes >= 16 + 128 ? VENUS_HFI_OK : VENUS_HFI_CORRUPT;
	case VENUS_HFI_SYS_DEBUG:
		if (n < 6 || p[3] > bytes - 24)
			return VENUS_HFI_CORRUPT;
		reply->timestamp_us = ((uint64_t)p[4] << 32) | p[5];
		reply->offset = 24;
		reply->filled = p[3];
		return VENUS_HFI_OK;
	case VENUS_HFI_SYS_IDLE:
		return VENUS_HFI_OK;
	case VENUS_HFI_EVENT:
		if (n < 6)
			return VENUS_HFI_CORRUPT;
		reply->session = p[2];
		reply->event = p[3];
		reply->data1 = p[4];
		reply->data2 = p[5];
		if (p[3] == 1 || p[3] == 2) /* SYS_ERROR or SESSION_ERROR */
			reply->error = p[4];
		return VENUS_HFI_OK;
	}

	if (n < 4 || !p[2])
		return VENUS_HFI_CORRUPT;
	reply->session = p[2];
	switch (reply->type) {
	case VENUS_HFI_PROPERTY:
		return hfi_requirements(reply, p, n);
	case VENUS_HFI_OPEN_DONE:
		if (n < 6 || p[4] > n - 5)
			return VENUS_HFI_CORRUPT;
		break;
	case VENUS_HFI_START_DONE:
	case VENUS_HFI_STOP_DONE:
	case VENUS_HFI_LOAD_DONE:
	case VENUS_HFI_UNLOAD_DONE:
	case VENUS_HFI_END_DONE:
	case VENUS_HFI_ABORT_DONE:
		if (n != 4)
			return VENUS_HFI_CORRUPT;
		break;
	case VENUS_HFI_RELEASE_DONE:
		if (n < 6 || p[4] != 1)
			return VENUS_HFI_CORRUPT;
		reply->iova = p[5];
		break;
	case VENUS_HFI_FLUSH_DONE:
		if (n != 5 || p[4] != FLUSH_ALL)
			return VENUS_HFI_CORRUPT;
		break;
	case VENUS_HFI_EMPTY_DONE:
		if (n < 20 || (p[19] && n < 21))
			return VENUS_HFI_CORRUPT;
		reply->offset = p[4];
		reply->filled = p[5];
		reply->input_tag = p[6];
		reply->iova = p[7];
		reply->flags = p[9];
		if (p[19])
			reply->picture = p[20];
		break;
	case VENUS_HFI_FILL_DONE:
		/* Stock differentiates encoder and decoder by wire size. The
		 * compressed form has one trailing word after extra_data_buffer. */
		if (n != 19 || p[10] > p[11] || p[12] > p[11] - p[10])
			return VENUS_HFI_CORRUPT;
		reply->timestamp_us = ((uint64_t)p[3] << 32) | p[4];
		reply->error = p[5];
		reply->flags = p[6];
		reply->offset = p[10];
		reply->allocated = p[11];
		reply->filled = p[12];
		reply->input_tag = p[13];
		reply->output_tag = p[14];
		reply->picture = p[15];
		reply->iova = p[16];
		return VENUS_HFI_OK;
	default:
		return VENUS_HFI_UNSUPPORTED;
	}
	reply->error = p[3];
	return VENUS_HFI_OK;
}

int
venus_hfi_matches(const struct venus_hfi_reply *reply, const struct venus_hfi_cmd *cmd)
{
	if (!reply || !cmd || reply->session != cmd->word[2])
		return 0;
	const uint32_t *p = cmd->word;
	if (reply->type == VENUS_HFI_EMPTY_DONE)
		return p[0] == 64 && p[1] == EMPTY_BUFFER && reply->iova == p[13] &&
		    reply->input_tag == p[12] && reply->offset <= p[9] &&
		    reply->filled <= p[9] - reply->offset;
	if (reply->type == VENUS_HFI_FILL_DONE)
		return p[0] == 44 && p[1] == FILL_BUFFER && reply->iova == p[8] &&
		    reply->output_tag == p[7] && reply->allocated == p[5] &&
		    reply->offset <= p[5] && reply->filled <= p[5] - reply->offset;
	return 0;
}

int
venus_hfi_selftest(volatile void *base, uint32_t bytes)
{
	struct venus_hfi h;
	struct venus_hfi_cmd cmd;
	struct venus_hfi_reply reply;
	uint32_t kick, result[7];
	static const uint32_t done[] = { 28, 0x20001, 0, 1, 0x1009, 0, 2 };
	int rc = venus_hfi_init(&h, base, bytes, 0x10000000);
	if (rc)
		return rc;
	if (venus_hfi_sys_init(&cmd) || venus_hfi_send(&h, &cmd, &kick) || !kick ||
	    h.base[85] != 3 || h.base[114] != 12 || h.base[115] != 0x10001 ||
	    h.base[116] != 1)
		return VENUS_HFI_CORRUPT;

	/* Simulate the peer in private RAM, including a split incoming packet. */
	volatile uint32_t *msg = h.base + 114 + Q_WORDS;
	msg[Q_WORDS - 1] = done[0];
	for (uint32_t i = 1; i < 7; i++)
		msg[i - 1] = done[i];
	h.base[98] = Q_WORDS - 1;
	h.base[99] = 6;
	if (venus_hfi_receive(&h, VENUS_HFI_MSG, result, sizeof(result), &kick) ||
	    kick || h.base[98] != 6 || venus_hfi_decode(&reply, result, sizeof(result)) ||
	    reply.type != VENUS_HFI_SYS_INIT_DONE || reply.error ||
	    !(reply.encoder_mask & VENUS_HFI_H264))
		return VENUS_HFI_CORRUPT;
	return VENUS_HFI_OK;
}
