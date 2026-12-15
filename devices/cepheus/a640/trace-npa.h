/* Include after efi.h and the recorder's trace_mark declaration.
 * CALL and META identify the operation. RETURN captures its status before
 * formatting, console output, or reading the returned protocol interface.
 * EFINpa.h: gEfiNpaProtocolGuid, EFI_NPA_PROTOCOL.Revision.
 * Source revision 20bb8ae36c93fc16bbadda0e0a83f930c0c8a271.
 */
#ifndef CEPHEUS_TRACE_NPA_H
#define CEPHEUS_TRACE_NPA_H

enum { TRACE_NPA_LOCATE = 1, TRACE_NPA_QUERY_MODEL = 2 };

static void
trace_npa_caption(efi_text_output *console, const char *message)
{
	char16 line[80];
	size_t n = 0;
	if (!console || !console->output_string) {
		return;
	}
	while (*message && n < sizeof(line) / sizeof(line[0]) - 3) {
		line[n++] = (unsigned char)*message++;
	}
	line[n++] = '\r';
	line[n++] = '\n';
	line[n] = 0;
	console->output_string(console, line);
}

/* Invoke once in the boot-time control mode. Firmware Boot Services are still
 * available. The caller supplies an independent GOP marker in trace_mark;
 * the ConOut caption is an optional fallback, independent of screen_quiet. */
static int
trace_npa_locate_revision(efi_boot_services *services, efi_text_output *console)
{
	static const efi_guid guid = { 0x79d6c870, 0x725e, 0x489e,
	    { 0xa0, 0xa1, 0x27, 0xe7, 0xa5, 0xd0, 0xcb, 0x35 } };
	void *interface = NULL;
	trace_mark(TRACE_CALL, TRACE_NPA_LOCATE, 0, 0);
	efi_status status = services->locate_protocol(&guid, NULL, &interface);
	trace_mark(TRACE_RETURN, status, 0, interface != NULL);
	if (status != 0 || !interface) {
		trace_npa_caption(console, "NPA LocateProtocol returned without an interface");
		return 0;
	}
	uint64_t revision = *(const uint64_t *)interface;
	trace_mark(TRACE_META, TRACE_NPA_LOCATE, revision, 0);
	trace_npa_caption(console, "NPA LocateProtocol returned; revision recorded");
	return 1;
}

#if defined(TRACE_NPA_HOST_TEST) && !defined(_WIN32)
/* Host simulation of the public query result. The production image only
 * contains the LocateProtocol control above. The mock supplies both EFI_STATUS
 * and the separate NPA query status just like EFI_NPA_QUERY_BY_NAME. */
struct trace_npa_query_result {
	uint32_t type;
	union { uint32_t state; uint64_t value64; void *reference; } data;
};
typedef efi_status (*trace_npa_mock_query_fn)(const char *, uint32_t,
    struct trace_npa_query_result *, uint32_t *);

static int
trace_npa_query_model(trace_npa_mock_query_fn mock)
{
	struct trace_npa_query_result result = { .type = UINT32_MAX };
	uint32_t query_status = UINT32_MAX;
	trace_mark(TRACE_CALL, TRACE_NPA_QUERY_MODEL, 0, 0);
	efi_status status = mock("/trace/model", 0, &result, &query_status);
	trace_mark(TRACE_RETURN, status, query_status, 0);
	int valid = status == 0 && query_status == 0 && result.type == 0;
	trace_mark(TRACE_META, result.type, valid ? result.data.state : 0, valid);
	return valid;
}
#endif
#endif
