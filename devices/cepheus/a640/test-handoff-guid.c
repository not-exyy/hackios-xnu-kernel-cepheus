/* Host test, using the public types from the loader under test. */
#include "efi.h"
#include <assert.h>
#include <stdarg.h>
#include <stdio.h>
#include <string.h>

static struct { const char *name; } platform = {"cepheus"}, *PLAT = &platform;
static int running_live, cores_left_on;
static const char *last_result = "idle";
static efi_system_table st, *ST = &st;
static efi_boot_services bs, *BS = &bs;
static char log_buf[32768], response[64], status[8];
static uint32_t log_len;
static int str_eq(const char *a, const char *b) { return strcmp(a, b) == 0; }
static void fb_reply(const char *code, const char *text)
{
    assert(strlen(text) < sizeof(response));
    strcpy(status, code);
    strcpy(response, text);
}
static void format_into(char *out, size_t n, const char *fmt, uint64_t a, uint64_t b, uint64_t c)
{
    snprintf(out, n, fmt, (int)a, (int)b, (int)c);
}
static void print(const char *fmt, ...)
{
    va_list ap;
    va_start(ap, fmt);
    int n = vsnprintf(log_buf + log_len, sizeof(log_buf) - log_len, fmt, ap);
    va_end(ap);
    assert(n >= 0 && (unsigned)n < sizeof(log_buf) - log_len);
    log_len += (unsigned)n;
}
#include "handoff-guid.h"

static _Alignas(4096) __typeof__(*st.tables) tables[128];
static _Alignas(4096) uint8_t arena[20480];
static efi_memory_descriptor descriptors[2];
static uint64_t stride;
static unsigned map_calls;
static efi_status map_status;
static efi_status get_map(uint64_t *sz, void *out, uint64_t *key, uint64_t *width, uint32_t *ver)
{
    ++map_calls;
    (void)key;
    assert(*sz >= sizeof(descriptors));
    memcpy(out, descriptors, sizeof(descriptors));
    *sz = sizeof(descriptors); *width = stride; *ver = 1;
    return map_status;
}
static void header(unsigned at, uint16_t type, uint16_t length)
{
    struct handoff_header h = {type, length, 0};
    memcpy(arena + at, &h, sizeof(h));
}
static void reset(void)
{
    efi_guid hob = {0x7739f24c,0x93d7,0x11d4,{0x9a,0x3a,0,0x90,0x27,0x3f,0xc1,0x4d}};
    efi_guid data = {0x90a49afd,0x422f,0x08ae,{0x96,0x11,0xe7,0x88,0xd3,0x80,0x48,0x45}};
    memset(arena, 0xff, sizeof(arena));
    st.tables = tables;
    st.nr_tables = 2;
    tables[0].guid = data;
    tables[0].table = (void *)1; /* Unrelated configuration payload must never be read. */
    tables[1].guid = hob;
    tables[1].table = arena;
    bs.get_memory_map = get_map;
    descriptors[0] = (efi_memory_descriptor){.type=4, .phys_start=(uintptr_t)tables, .pages=1};
    descriptors[1] = (efi_memory_descriptor){.type=4, .phys_start=(uintptr_t)arena, .pages=1};
    stride = sizeof(descriptors[0]);
    map_status = 0; map_calls = log_len = 0;
    running_live = cores_left_on = 0;
    platform.name = "cepheus"; last_result = "idle";
    log_buf[0] = 0;
    header(0, 1, 56);
    header(56, 4, 32);
    memcpy(arena + 64, &data, 16);
    header(88, 0xffff, 8);
}
static void failed(void)
{
    unsigned before = log_len;
    handoff_query();
    assert(strcmp(status, "FAIL") == 0 && log_len == before);
    reset();
}

int main(void)
{
    reset();
    handoff_query();
    assert(strcmp(response,"tables=2 hobs=3 guid_hobs=1")==0 && !strcmp(status,"OKAY"));
    assert(!strcmp(log_buf, "handoff: table 90a49afd-422f-08ae-9611-e788d3804845\n"
                            "handoff: table 7739f24c-93d7-11d4-9a3a-0090273fc14d\n"
                            "handoff: hob 90a49afd-422f-08ae-9611-e788d3804845\n"));
    reset(); st.nr_tables = 1; handoff_query(); assert(!strcmp(response,"tables=1 hobs=0 guid_hobs=0"));
    reset(); st.nr_tables = 0; st.tables = NULL; handoff_query(); assert(!strcmp(response,"tables=0 hobs=0 guid_hobs=0"));
    reset(); platform.name = "other"; handoff_query(); assert(!map_calls && !strcmp(status,"FAIL"));
    reset(); running_live = 1; handoff_query(); assert(!map_calls && !strcmp(status,"FAIL"));
    reset(); cores_left_on = 1; handoff_query(); assert(!map_calls && !strcmp(status,"FAIL"));
    reset(); last_result = "running"; handoff_query(); assert(!map_calls && !strcmp(status,"FAIL"));
    reset(); map_status = EFI_BUFFER_TOO_SMALL; failed();
    stride = 0; failed(); stride = 41; failed();
    st.nr_tables = 129; failed();
    st.tables = (void *)((uintptr_t)tables + 4096 - 8); failed();
    descriptors[0].attribute = 0x2000; failed();
    descriptors[1].type = 11; failed();
    descriptors[1].pages = UINT64_MAX; failed();
    tables[1].table = arena + 1; failed();
    tables[1].table = NULL; failed();
    tables[0] = tables[1]; failed();
    header(0, 4, 56); failed();
    header(56, 4, 0); failed();
    header(56, 4, 16); failed();
    header(56, 4, 0xfff8); failed();
    arena[60] = 1; failed();
    header(88, 1, 56); failed();
    header(88, 0xffff, 16); failed();
    header(88, 2, 4096-88); failed();
    descriptors[1].pages = 5;
    for (unsigned i = 0; i < 2048; ++i) header(56+8*i, 0xfffe, 8);
    failed();
    descriptors[1].pages = 5;
    for (unsigned i = 0; i < 256; ++i) header(56+24*i, 4, 24);
    failed();
    log_len = sizeof(log_buf)-4100; failed();
    puts("PASS: EFI table/HOB GUIDs, quiescence, missing list, bounds, type/protection, terminator, counts, log capacity");
}
