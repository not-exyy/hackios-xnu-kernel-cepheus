/* clang -std=c11 -Wall -Wextra -Werror -fsanitize=address,undefined
 * devices/cepheus/a640/test-trace-npa.c -o /tmp/trace-npa-test && /tmp/trace-npa-test */
#include <assert.h>
#include <string.h>
#include "../../../arch/arm64/boot/efi.h"

enum { TRACE_CALL, TRACE_RETURN, TRACE_META };
enum response { OK, NULL_INTERFACE, EFI_FAILURE, BAD_TYPE };
static enum response response;
static size_t count, calls;
static uint64_t marks[3][4];
static const uint64_t revision = 0x10002;
static int captioned;

static void
trace_mark(unsigned kind, uint64_t a, uint64_t b, uint64_t c)
{
	uint64_t mark[] = { kind, a, b, c };
	assert(count < 3);
	memcpy(marks[count++], mark, sizeof(mark));
}

#define TRACE_NPA_HOST_TEST
#include "trace-npa.h"

static efi_status
mock_locate(const efi_guid *guid, void *registration, void **interface)
{
	static const efi_guid expected = { 0x79d6c870, 0x725e, 0x489e,
	    { 0xa0, 0xa1, 0x27, 0xe7, 0xa5, 0xd0, 0xcb, 0x35 } };
	assert(!memcmp(guid, &expected, sizeof(expected)) && !registration);
	assert(count == 1 && marks[0][0] == TRACE_CALL && !captioned);
	calls++;
	if (response == EFI_FAILURE) {
		return EFI_ERROR_BIT | 14;
	}
	*interface = response == NULL_INTERFACE ? NULL : (void *)&revision;
	return 0;
}

static efi_status
mock_caption(efi_text_output *console, const char16 *line)
{
	assert(console && line[0] == 'N' && count >= 2 && marks[1][0] == TRACE_RETURN);
	captioned++;
	return 0;
}

static efi_status
mock_query(const char *name, uint32_t id, struct trace_npa_query_result *result, uint32_t *status)
{
	assert(!strcmp(name, "/trace/model") && !id && count == 1 && marks[0][0] == TRACE_CALL);
	calls++;
	if (response == EFI_FAILURE) {
		return EFI_ERROR_BIT | 14;
	}
	*status = response == NULL_INTERFACE ? 2 : 0;
	result->type = response == BAD_TYPE ? 1 : 0;
	result->data.state = 17;
	return 0;
}

int
main(void)
{
	efi_boot_services bs = { .locate_protocol = mock_locate };
	efi_text_output console = { .output_string = mock_caption };
	for (response = OK; response <= EFI_FAILURE; response++) {
		count = calls = captioned = 0;
		assert(trace_npa_locate_revision(&bs, &console) == (response == OK));
		assert(calls == 1 && captioned == 1 && marks[1][0] == TRACE_RETURN);
		assert(marks[1][1] == (response == EFI_FAILURE ? (EFI_ERROR_BIT | 14) : 0));
		assert(marks[1][3] == (response == OK));
		if (response == OK) {
			assert(count == 3 && marks[2][0] == TRACE_META && marks[2][2] == revision);
		} else {
			assert(count == 2);
		}
	}
	for (response = OK; response <= BAD_TYPE; response++) {
		count = calls = 0;
		assert(trace_npa_query_model(mock_query) == (response == OK));
		assert(calls == 1 && count == 3);
		assert(marks[1][0] == TRACE_RETURN && marks[2][0] == TRACE_META);
		assert(marks[2][2] == (response == OK ? 17 : 0));
	}
}
