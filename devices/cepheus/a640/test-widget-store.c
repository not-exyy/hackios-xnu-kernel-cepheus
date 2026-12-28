/* SPDX-License-Identifier: MIT
 * Run the LaunchServices portion of var_store.c against in-memory files only. */
#include <assert.h>
#include <fcntl.h>
#include <stdio.h>
#include <string.h>
#include <unistd.h>

#define ROOT "/private/var"
#define MAX_PATH 1024
static const char *image, *saved;
static char next[256];
static int discarded, writes;
static int fake_open(const char *, int, int);
static ssize_t fake_read(int, char *, size_t);
static ssize_t fake_write(int, const char *, size_t);
static int fake_unlink(const char *);
#define open fake_open
#define read fake_read
#define write fake_write
#define close(fd) ((void)(fd))
#define unlink fake_unlink
#include "widget-store.inc"

static int fake_open(const char *file, int flags, int mode)
{
    if (!strcmp(file, IMAGE_ID)) {
        assert(flags == O_RDONLY);
        return image ? 10 : -1;
    }
    assert(!strcmp(file, ROOT "/" IMAGE_ID_KEPT));
    if (flags == O_RDONLY) return saved ? 11 : -1;
    assert(flags == (O_WRONLY | O_CREAT | O_TRUNC) && mode == 0644);
    writes++;
    return 12;
}

static ssize_t fake_read(int fd, char *out, size_t count)
{
    assert(fd == 10 || fd == 11);
    const char *s = fd == 10 ? image : saved;
    size_t n = strlen(s);
    if (n > count) n = count;
    memcpy(out, s, n);
    return (ssize_t)n;
}

static ssize_t fake_write(int fd, const char *src, size_t count)
{
    const size_t off = strlen(next);
    assert(fd == 12 && off + count < sizeof(next));
    memcpy(next + off, src, count);
    next[off + count] = 0;
    return (ssize_t)count;
}

static int fake_unlink(const char *file)
{
    assert(!strcmp(file, ls_kept[0]) && is_launchservices_store(file));
    discarded++;
    return 0;
}

static void check(const char *current, const char *previous, const char *expected, int rebuild)
{
    image = current;
    saved = previous;
    next[0] = 0;
    writes = discarded = 0;
    launchservices_settle();
    assert(discarded == rebuild && writes == (expected != NULL));
    if (expected) assert(!strcmp(expected, next));
}

#define SYSTEM_ID "0D13C840-FE70-5DD0-9C45-BE336EE65AF2"
int main(void)
{
    strcpy(ls_kept[0], ROOT "/Library/Caches/com.apple.LaunchServices-001.csstore");
    ls_kept_count = 1;
    assert(!is_launchservices_store("db/hakios-image-id"));
#ifdef HAKIOS_LS_OVERLAY_ID
#define KEY SYSTEM_ID "+" HAKIOS_LS_OVERLAY_ID "\n"
    check(SYSTEM_ID "\n", SYSTEM_ID "\n", KEY, 1);
    check(SYSTEM_ID "\n", SYSTEM_ID "+older\n", KEY, 1);
    char oversized[129];
    memset(oversized, 'X', sizeof(oversized) - 1);
    oversized[sizeof(oversized) - 1] = 0;
    check(oversized, KEY, NULL, 1);
#else
#define KEY SYSTEM_ID "\n"
    check(SYSTEM_ID "\n", SYSTEM_ID "+removed\n", KEY, 1);
#endif
    check(SYSTEM_ID "\n", KEY, KEY, 0);
    check(SYSTEM_ID "\n", NULL, KEY, 1);
    check(SYSTEM_ID "\n", "different\n", KEY, 1);
    check(NULL, KEY, NULL, 1);
    ls_kept_lost = 1;
    check(SYSTEM_ID "\n", KEY, KEY, 1);
    ls_kept_count = ls_kept_lost = 0;
    check(SYSTEM_ID "\n", NULL, KEY, 0);
    puts("PASS LaunchServices identity and cache invalidation");
    return 0;
}
