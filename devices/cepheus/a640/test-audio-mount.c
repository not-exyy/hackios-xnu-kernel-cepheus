/* SPDX-License-Identifier: MIT
 * Exercise the real readonly leaf helper with host-only filesystem doubles.
 * The only file opened is /dev/null, whose empty contents have a known hash. */
#include <CommonCrypto/CommonDigest.h>
#include <assert.h>
#include <errno.h>
#include <fcntl.h>
#include <setjmp.h>
#include <stdio.h>
#include <string.h>
#include <sys/mount.h>
#include <sys/stat.h>
#include <sys/sysctl.h>
#include <unistd.h>

enum scenario {
    OK, PRESENT, PRESENT_BAD, SYMLINK, INACCESSIBLE, NO_PARENT, NO_SOURCE,
    SYNTH_FAILED, MOUNT_FAILED, STATFS_FAILED, WRONG_FS, WRITABLE,
    PARENT_CHANGED, DEVICE_CHANGED, NOT_EXECUTABLE, TARGET_INVALID, ROLLBACK_FAILED
};
static enum scenario test;
static const char *parent;
static char destination[512], staged[512];
static int created, mounted, rolled_back, blocked, checked;
static jmp_buf rollback;

static int lookup(const char *path, struct stat *info) {
    assert(!strcmp(path, destination));
    if (test == PRESENT || test == PRESENT_BAD || test == SYMLINK) {
        info->st_mode = test == SYMLINK ? S_IFLNK : S_IFDIR;
        return 0;
    }
    errno = test == INACCESSIBLE ? EACCES : ENOENT;
    return -1;
}

static int inspect_parent(const char *path, struct stat *info) {
    assert(!strcmp(path, parent));
    info->st_ino = 20 + (mounted && test == PARENT_CHANGED);
    info->st_dev = 4 + (mounted && test == DEVICE_CHANGED);
    return test == NO_PARENT ? -1 : 0;
}

static int read_resource(const char *path, int flags) {
    assert(flags == (O_RDONLY | O_NOFOLLOW));
    char file[600];
    if (mounted || test == PRESENT || test == PRESENT_BAD) {
        snprintf(file, sizeof(file), "%s/fixture", destination);
        assert(!strcmp(path, file));
        checked++;
        if (test == PRESENT_BAD || test == TARGET_INVALID || test == ROLLBACK_FAILED) return -1;
    } else {
        snprintf(file, sizeof(file), "%s/fixture", staged);
        assert(!strcmp(path, file));
        if (test == NO_SOURCE) return -1;
    }
    return open("/dev/null", O_RDONLY);
}

static int synth(const char *key, void *old, size_t *len, void *path, size_t size) {
    assert(!strcmp(key, "kern.apfs_synthetic") && !old && !len);
    assert(!strcmp(path, destination) && size == strlen(destination));
    created++;
    return test == SYNTH_FAILED ? -1 : 0;
}

static int bind_leaf(const char *type, const char *path, int flags, const char *from) {
    assert(created == 1 && !strcmp(type, "bindfs") && flags == MNT_RDONLY);
    assert(!strcmp(path, destination) && !strcmp(from, staged));
    mounted++;
    return test == MOUNT_FAILED ? -1 : 0;
}

static int inspect_mount(const char *path, struct statfs *fs) {
    assert(mounted == 1 && !strcmp(path, destination));
    strcpy(fs->f_fstypename, test == WRONG_FS ? "apfs" : "bindfs");
    fs->f_flags = test == WRITABLE ? 0 : MNT_RDONLY;
    if (test == NOT_EXECUTABLE) fs->f_flags |= MNT_NOEXEC;
    return test == STATFS_FAILED ? -1 : 0;
}

static int revert(const char *path, int flags) {
    assert(mounted == 1 && !strcmp(path, destination) && !flags);
    rolled_back++;
    return test == ROLLBACK_FAILED ? -1 : 0;
}

#define open(...) read_resource(__VA_ARGS__)
#define lstat(...) lookup(__VA_ARGS__)
#define stat(...) inspect_parent(__VA_ARGS__)
#define sysctlbyname(...) synth(__VA_ARGS__)
#define mount(...) bind_leaf(__VA_ARGS__)
#define statfs(...) inspect_mount(__VA_ARGS__)
#define unmount(...) revert(__VA_ARGS__)
#define pause() longjmp(rollback, 1)
#define main unused_resource_main
#define A640_RINGTONE_RESOURCES 1
#include "native-ca-resources.c"
#undef main

static void exercise(const char *source, const char *base, const char *leaf, unsigned rejected) {
    parent = base;
    snprintf(destination, sizeof(destination), "%s/%s", parent, leaf);
    snprintf(staged, sizeof(staged), "%s/%s", source, leaf);
    char rel[128];
    snprintf(rel, sizeof(rel), "%s/fixture", leaf);
    struct resource_file fixture = {rel, "e3b0c44298fc1c149afbf4c8996fb92427ae41e4649b934ca495991b7852b855"};
    for (test = OK; test <= ROLLBACK_FAILED; test++) {
        created = mounted = rolled_back = blocked = checked = 0;
        if (!setjmp(rollback)) mount_resource_leaf(source, parent, leaf, leaf, &fixture, 1, rejected);
        else blocked = 1;
        assert(created == (test == OK || test >= SYNTH_FAILED));
        assert(mounted == (test == OK || test >= MOUNT_FAILED));
        int accepted = test == OK || (test == NOT_EXECUTABLE && !rejected);
        assert(rolled_back == (test >= STATFS_FAILED && !accepted));
        assert(blocked == (test == ROLLBACK_FAILED));
        assert(checked == (accepted || test == PRESENT || test == PRESENT_BAD || test >= TARGET_INVALID));
    }
}

int main(void) {
    const char *audio = "/private/preboot/cepheus-audio";
    exercise(audio, "/Library", "Ringtones", 0);
    exercise(audio, "/System/Library/PrivateFrameworks/ToneLibrary.framework/AlertTones", "EncoreInfinitum", 0);
    exercise("/hakios/overlays", "/Applications", "WidgetRenderer_Default.app", MNT_NOEXEC);
    return 0;
}
