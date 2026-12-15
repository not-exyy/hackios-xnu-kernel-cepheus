/* Qualcomm EFINpa.h rev 0x10002, npa.h. Read-only lookup before asking for
 * CURRENT_STATE. In resource mode only the preflight is run. The separate
 * state mode requires a registered resource. */
struct trace_state {
	uint32_t type;
	union { uint32_t state; uint64_t value64; const void *ref; } data;
};
struct trace_iface {
	uint64_t revision;
	void (EFIAPI *before_lookup[13])(void);
	efi_status (EFIAPI *available)(const char *, uint32_t *);
	void (EFIAPI *before_query[7])(void);
	efi_status (EFIAPI *query_name)(const char *, uint32_t, struct trace_state *, uint32_t *);
};
_Static_assert(offsetof(struct trace_iface, available) == 112, "public NPA lookup layout");
_Static_assert(offsetof(struct trace_iface, query_name) == 176, "public NPA state layout");
_Static_assert(offsetof(struct trace_state, data) == 8 && sizeof(struct trace_state) == 16, "NPA result layout");

static void
trace_resource_check(void)
{
	static const efi_guid guid = { 0x79d6c870, 0x725e, 0x489e, { 0xa0,0xa1,0x27,0xe7,0xa5,0xd0,0xcb,0x35 } };
	static const char cx[] = "/arc/client/rail_cx";
	const struct trace_iface *npa = NULL;
	if (BS->locate_protocol(&guid, NULL, (void **)&npa) || !npa || npa->revision != 0x10002 || !npa->available) {
		trace_digits(19);
		return;
	}
	uint32_t query_status = UINT32_MAX;
	trace_digits(20);
	BS->stall(2500000);
	trace_point(21);
	efi_status status = npa->available(cx, &query_status);
	trace_point(22);
	print("trace: QueryResourceAvailable returned efi=%x npa=%x\n",status,(uint64_t)query_status);
	if (status || (query_status != 0 && query_status != 2)) {
		trace_point(25);
		return;
	}
	trace_point(query_status == 2 ? 23 : 24);
#if TRACE_MODE == 3
	/* The tested Mi 9 reports UNKNOWN_RESOURCE on the public lookup. */
	if (query_status == 2) return;
	if (!npa->query_name) {
		trace_digits(39);
		return;
	}
	struct trace_state state = { .type = UINT32_MAX };
	query_status = UINT32_MAX;
	BS->stall(1500000);
	trace_digits(30);
	BS->stall(1500000);
	trace_point(31);
	efi_status query_efi = npa->query_name(cx, 0, &state, &query_status);
	/* Paint the return marker before any other EFI call or formatting. */
	trace_digits(32);
	BS->stall(1500000);
	print("trace: QueryByName returned efi=%x npa=%x result_type=%x\n",
	    query_efi, (uint64_t)query_status, (uint64_t)state.type);
	if (!query_efi && !query_status && !state.type) {
		print("trace: rail_cx CURRENT_STATE %x\n", (uint64_t)state.data.state);
		trace_point(34);
	} else {
		trace_point(!query_efi && query_status == 2 ? 33 : 35);
	}
#endif
}
