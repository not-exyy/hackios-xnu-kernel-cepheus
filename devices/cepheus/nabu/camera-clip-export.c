/*
 * One opt-in Camera.app run on Mi 9. Start before launchd alongside rwtouch.
 * The resident loader can read its live console while Metal owns the GPU.
 * Never open a movie from the restored archive, or send an arbitrary path.
 */
#include <CommonCrypto/CommonDigest.h>
#include <sys/mount.h>
#include <sys/stat.h>
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <time.h>
#include <unistd.h>
#include <zlib.h>

#define VAR_ROOT "/private/var"
#define HANDOFF "RWCAM-TEST.MOV"
enum { ROW = 672, GROUP = 16, PASSES = 3 };
#ifdef CEPHEUS_TRIO
enum { MAX_BYTES = 240 * 1024 * 1024, WATCH_SEC = 350 + 3 * CEPHEUS_TRIO };
#else
enum { MAX_BYTES = 160 * 1024 * 1024, WATCH_SEC = 540 };
#endif
#ifdef CEPHEUS_TRIO
#include "camera-clip-fec.h"
_Static_assert(ROW == FEC_ROW && MAX_BYTES <= FEC_LIMIT * FEC_COLUMNS * FEC_ROW, "VCLIP2 capacity");
#define CLIP_PREFIX "VCLIP2 "
#else
#define CLIP_PREFIX "VCLIP1 "
#endif
static int console = -1;
static struct timespec started;
static fsid_t var_fsid;
static ino_t existing[4096];
static size_t baseline;
static bool handoff_existed;

static bool
send_line(const char *text)
{
    size_t left = strlen(text);
    while (left) {
        ssize_t n = write(console, text, left);
        if (n < 0 && errno == EINTR) continue;
        if (n <= 0) return false;
        text += n;
        left -= (size_t)n;
    }
    return true;
}

/* Keep each record below the 1 KiB console write boundary. */
static bool
send_row(char kind, const char *digest, size_t seq, const uint8_t *p, size_t n)
{
    char line[1024];
    static const char alphabet[] = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
    unsigned crc = (unsigned)crc32(0, p, (uInt)n);
    int k = snprintf(line, sizeof(line), CLIP_PREFIX "%c %s %zu %08x ", kind, digest, seq, crc);
    if (k < 0 || (size_t)k + (n + 2) / 3 * 4 + 2 > sizeof(line)) return false;
    for (size_t i = 0; i < n; i += 3) {
        unsigned v = (unsigned)p[i] << 16;
        if (i + 1 < n) v |= (unsigned)p[i + 1] << 8;
        if (i + 2 < n) v |= p[i + 2];
        line[k++] = alphabet[v >> 18];
        line[k++] = alphabet[v >> 12 & 63];
        line[k++] = i + 1 < n ? alphabet[v >> 6 & 63] : '=';
        line[k++] = i + 2 < n ? alphabet[v & 63] : '=';
    }
    line[k++] = '\n';
    line[k] = 0;
    if (!send_line(line)) return false;
#if defined(CEPHEUS_TRIO)
    /* A lost snapshot can exceed the ring. Interleave across 2048 columns. */
    usleep(850);
#elif defined(CEPHEUS_FAST_EXPORT)
    /* Shorter interval on a stable host; still send parity and all three
     * passes, and require the complete digest on the receiver. */
    usleep(2200);
#else
    /* Retain over four seconds of rows in the RX2 ring. */
    usleep(4200);
#endif
    return true;
}

static bool
send_clip(const uint8_t *data, size_t size)
{
    uint8_t hash[CC_SHA256_DIGEST_LENGTH];
    char digest[sizeof(hash) * 2 + 1], line[1024];
    size_t rows = (size + ROW - 1) / ROW;
    if (!CC_SHA256(data, (CC_LONG)size, hash)) return false;
    for (size_t i = 0; i < sizeof(hash); ++i) snprintf(digest + 2 * i, 3, "%02x", hash[i]);
#ifdef CEPHEUS_TRIO
    if (size > MAX_BYTES) return false;
    static struct clip_fec fec;
    uint8_t parity[ROW];
    for (unsigned pass = 1; pass <= 1 + FEC_PLANES; ++pass) {
        if (pass > 1) clip_fec_prepare(&fec, pass - 2, size);
        size_t count = pass == 1 ? rows : FEC_COLUMNS;
        for (size_t i = 0; i < count; ++i) {
            if (i % 256 == 0) {
                snprintf(line, sizeof(line), "VCLIP2 B %s %zu %zu %u\n", digest, size, rows, pass);
                if (!send_line(line)) return false;
            }
            if (pass == 1) {
                size_t n = size - i * ROW;
                if (!send_row('D', digest, i, data + i * ROW, n > ROW ? ROW : n)) return false;
            } else {
                /* Continue cycling columns even at the boundary with the last D. */
                size_t col = (rows + i) % FEC_COLUMNS;
                size_t seq = (pass - 2) * FEC_COLUMNS + col;
                clip_fec_row(&fec, data, size, col, parity);
                if (!send_row('P', digest, seq, parity, ROW)) return false;
            }
        }
        snprintf(line, sizeof(line), "VCLIP2 E %s %zu %zu %u\n", digest, size, rows, pass);
        if (!send_line(line)) return false;
    }
    for (unsigned i = 0; i < 3; ++i) {
        usleep(100000);
        if (!send_line(line)) return false;
    }
#else
    for (unsigned pass = 1; pass <= PASSES; ++pass) {
        uint8_t parity[ROW] = {0};
        for (size_t seq = 0; seq < rows; ++seq) {
            /* Repeat the descriptor so a late reader can join a pass. */
            if (seq % 256 == 0) {
                snprintf(line, sizeof(line), "VCLIP1 B %s %zu %zu %u\n", digest, size, rows, pass);
                if (!send_line(line)) return false;
            }
            const uint8_t *p = data + seq * ROW;
            size_t n = size - seq * ROW;
            if (n > ROW) n = ROW;
            if (!send_row('D', digest, seq, p, n)) return false;
            /* Repair one torn console write per group, including a short tail. */
            for (size_t i = 0; i < n; ++i) parity[i] ^= p[i];
            if ((seq + 1) % GROUP == 0 || seq + 1 == rows) {
                if (!send_row('P', digest, seq / GROUP, parity, ROW)) return false;
                memset(parity, 0, ROW);
            }
        }
        snprintf(line, sizeof(line), "VCLIP1 E %s %zu %zu %u\n", digest, size, rows, pass);
        if (!send_line(line)) return false;
    }
#endif
    return true;
}

static uint32_t
big32(const uint8_t *p)
{
    return (uint32_t)p[0] << 24 | (uint32_t)p[1] << 16 | (uint32_t)p[2] << 8 | p[3];
}

/* Consume a complete atom, including the 64-bit extended-size form. */
static bool
atom(const uint8_t **at, size_t *left, const uint8_t **type, const uint8_t **payload, size_t *n)
{
    const uint8_t *p = *at;
    if (*left < 8) return false;
    uint64_t size = big32(p), header = 8;
    if (size == 1) {
        if (*left < 16) return false;
        size = (uint64_t)big32(p + 8) << 32 | big32(p + 12);
        header = 16;
    } else if (size == 0) {
        size = *left;
    }
    if (size < header || size > *left) return false;
    *type = p + 4;
    *payload = p + header;
    *n = (size_t)(size - header);
    *at += size;
    *left -= size;
    return true;
}

static bool
has_video(const uint8_t *p, size_t len, unsigned depth)
{
    static const char *path[] = { "trak", "mdia", "hdlr" };
    bool found = false;
    while (len) {
        const uint8_t *key, *body;
        size_t n;
        if (!atom(&p, &len, &key, &body, &n)) return false;
        if (memcmp(key, path[depth], 4)) continue;
        if (depth < 2) found |= has_video(body, n, depth + 1);
        else if (n >= 12 && !memcmp(body + 8, "vide", 4)) found = true;
    }
    return found;
}

static bool
movie_complete(const uint8_t *p, size_t len)
{
    bool ftyp = false, moov = false, mdat = false;
    while (len) {
        const uint8_t *key, *body;
        size_t n;
        if (!atom(&p, &len, &key, &body, &n)) return false;
        if (!memcmp(key, "ftyp", 4)) {
            if (ftyp || n < 8) return false;
            ftyp = true;
        } else if (!memcmp(key, "moov", 4)) {
            if (moov || !has_video(body, n, 0)) return false;
            moov = true;
        } else if (!memcmp(key, "mdat", 4) && n) {
            mdat = true;
        }
    }
    return ftyp && moov && mdat;
}

static bool
ramfs(int fd, bool root)
{
    struct statfs fs;
    if (fstatfs(fd, &fs) || strcmp(fs.f_fstypename, "ramfs") ||
        strcmp(fs.f_mntonname, VAR_ROOT)) return false;
    if (root) var_fsid = fs.f_fsid;
    return !memcmp(&var_fsid, &fs.f_fsid, sizeof(var_fsid));
}

static int
open_dir(int parent, const char *name)
{
    int fd = openat(parent, name, O_RDONLY | O_CLOEXEC | O_DIRECTORY | O_NOFOLLOW);
    if (fd >= 0 && !ramfs(fd, false)) {
        close(fd);
        errno = EXDEV;
        return -1;
    }
    return fd;
}

static bool
camera_dir(const char *s)
{
    return strlen(s) == 8 && strspn(s, "0123456789") == 3 && !strcmp(s + 3, "APPLE");
}

static bool
clip_name(const char *s)
{
    return strlen(s) == 12 && !memcmp(s, "IMG_", 4) && strspn(s + 4, "0123456789") == 4 &&
        !strcasecmp(s + 8, ".MOV");
}

static bool
fresh(const struct stat *st)
{
    for (size_t i = 0; i < baseline; ++i) if (existing[i] == st->st_ino) return false;
    struct timespec b = st->st_birthtimespec;
    return st->st_nlink == 1 && (b.tv_sec > started.tv_sec ||
        (b.tv_sec == started.tv_sec && b.tv_nsec > started.tv_nsec));
}

static bool
same_file(const struct stat *a, const struct stat *b)
{
    return S_ISREG(b->st_mode) && b->st_nlink == 1 && a->st_dev == b->st_dev &&
        a->st_ino == b->st_ino && a->st_size == b->st_size &&
        a->st_mtimespec.tv_sec == b->st_mtimespec.tv_sec &&
        a->st_mtimespec.tv_nsec == b->st_mtimespec.tv_nsec &&
        a->st_ctimespec.tv_sec == b->st_ctimespec.tv_sec &&
        a->st_ctimespec.tv_nsec == b->st_ctimespec.tv_nsec;
}

struct candidate {
    struct stat st;
    char folder[9], name[sizeof(HANDOFF)];
    bool present;
};

/* An empty or missing DCIM at boot is normal. Fail closed if a baseline
 * directory could not be enumerated or more than one new clip appears. */
static bool
scan(int fd, bool top, const char *folder, struct candidate *out)
{
    DIR *dir = fdopendir(fd);
    if (!dir) { close(fd); return false; }
    fd = dirfd(dir);
    bool ok = true;
    while (ok) {
        errno = 0;
        struct dirent *entry = readdir(dir);
        if (!entry) { ok = errno == 0; break; }
        const char *name = entry->d_name;
        if (top) {
            if (!camera_dir(name)) continue;
            int child = open_dir(fd, name);
            ok = child >= 0 && scan(child, false, name, out);
            continue;
        }
        if (!clip_name(name)) continue;
        struct stat st;
        if (fstatat(fd, name, &st, AT_SYMLINK_NOFOLLOW)) { ok = false; break; }
        if (!S_ISREG(st.st_mode)) continue;
        if (!out) {
            if (baseline == sizeof(existing) / sizeof(existing[0])) { ok = false; break; }
            existing[baseline++] = st.st_ino;
        } else if (fresh(&st)) {
            if (out->present) { ok = false; break; }
            out->present = true;
            out->st = st;
            memcpy(out->folder, folder, sizeof(out->folder));
            memcpy(out->name, name, strlen(name) + 1);
        }
    }
    closedir(dir);
    return ok;
}

static int
open_media(int root)
{
    static const char *names[] = { "mobile", "Media" };
    int last = root;
    for (size_t i = 0; i < sizeof(names) / sizeof(names[0]); ++i) {
        int fd = open_dir(last, names[i]);
        int err = errno;
        if (last != root) close(last);
        if (fd < 0) { errno = err; return -1; }
        last = fd;
    }
    return last;
}

/* Camera.app can hand off the completed recording before the Photos import
 * finishes. Prefer its exact private test name, even if DCIM also gains a copy.
 * A name already present at launch is never accepted as that handoff. */
static bool
observe(int root, struct candidate *clip)
{
    int media = open_media(root);
    if (media < 0) return errno == ENOENT;
    struct stat st;
    if (fstatat(media, HANDOFF, &st, AT_SYMLINK_NOFOLLOW) == 0) {
        if (!clip) {
            handoff_existed = true;
            existing[baseline++] = st.st_ino;
        } else if (!handoff_existed && S_ISREG(st.st_mode) && fresh(&st)) {
            clip->present = true;
            clip->st = st;
            memcpy(clip->name, HANDOFF, sizeof(HANDOFF));
            close(media);
            return true;
        }
    } else if (errno != ENOENT) {
        close(media);
        return false;
    }
    int dcim = open_dir(media, "DCIM");
    int err = errno;
    close(media);
    return dcim < 0 ? err == ENOENT : scan(dcim, true, NULL, clip);
}

static uint8_t *
snapshot(int root, const struct candidate *clip)
{
    int folder = open_media(root);
    if (folder < 0) return NULL;
    if (clip->folder[0]) {
        int dcim = open_dir(folder, "DCIM");
        close(folder);
        if (dcim < 0) return NULL;
        folder = open_dir(dcim, clip->folder);
        close(dcim);
        if (folder < 0) return NULL;
    }
    int fd = openat(folder, clip->name, O_RDONLY | O_NOFOLLOW | O_NONBLOCK | O_CLOEXEC);
    struct stat st;
    uint8_t *data = NULL;
    if (fd < 0 || fstat(fd, &st) || !same_file(&clip->st, &st) || !ramfs(fd, false) ||
        st.st_size <= 0 || st.st_size > MAX_BYTES) goto done;
    size_t size = (size_t)st.st_size;
    data = malloc(size);
    if (!data) goto done;
    for (size_t pos = 0; pos < size;) {
        ssize_t n = read(fd, data + pos, size - pos);
        if (n < 0 && errno == EINTR) continue;
        if (n <= 0) { free(data); data = NULL; goto done; }
        pos += (size_t)n;
    }
    if (fstat(fd, &st) || !same_file(&clip->st, &st) ||
        fstatat(folder, clip->name, &st, AT_SYMLINK_NOFOLLOW) || !same_file(&clip->st, &st) ||
        !movie_complete(data, size)) {
        free(data);
        data = NULL;
    }
done:
    if (fd >= 0) close(fd);
    close(folder);
    return data;
}

#ifdef CEPHEUS_TRIO
/* A single checked transfer keeps console traffic out of every recording.
 * The header contains three lengths and three device-side SHA-256 digests.
 * Only private names absent at launch can enter the transfer. */
static bool
trio(int root)
{
    struct candidate clips[3] = {0};
    for (unsigned i = 0; i < 3; i++)
        snprintf(clips[i].name, sizeof(clips[i].name), "RWCAM-TST%u.MOV", i+1);
    for (unsigned t = 0; t < WATCH_SEC; t++) {
        int dir = open_media(root);
        if (dir < 0 && errno != ENOENT) return false;
        size_t bytes = 128;
        unsigned count = 0;
        for (unsigned i = 0; dir >= 0 && i < 3; i++) {
            struct candidate *c = &clips[i];
            if (fstatat(dir, c->name, &c->st, AT_SYMLINK_NOFOLLOW)) {
                if (errno == ENOENT && !c->present) continue;
                close(dir);
                return false;
            }
            if (!t || !S_ISREG(c->st.st_mode) || !fresh(&c->st) || c->st.st_size <= 0 ||
                (uint64_t)c->st.st_size > MAX_BYTES - bytes) {
                close(dir);
                return false;
            }
            c->present = true;
            bytes += (size_t)c->st.st_size;
            count++;
        }
        if (dir >= 0) close(dir);
        if (count < 3 && t < 252 + 3 * CEPHEUS_TRIO) { sleep(1); continue; }
        if (!count) return false;
        sleep(5);
        uint8_t *bundle = malloc(bytes);
        if (!bundle) return false;
        memset(bundle, 0, 128);
        memcpy(bundle, "VNTRIO01", 8);
        size_t pos = 128;
        for (unsigned i = 0; i < 3; i++) {
            if (!clips[i].present) continue;
            uint64_t len = clips[i].st.st_size;
            uint8_t *part = snapshot(root, &clips[i]);
            if (!part || !CC_SHA256(part, (CC_LONG)len, bundle+32+i*32)) {
                free(part);
                free(bundle);
                return false;
            }
            memcpy(bundle+8+i*8, &len, sizeof(len));
            memcpy(bundle+pos, part, len);
            pos += len;
            free(part);
        }
        bool ok = pos == bytes && send_clip(bundle, bytes);
        free(bundle);
        return ok;
    }
    return false;
}
#endif

int
main(void)
{
    console = open("/dev/console", O_WRONLY | O_NOCTTY | O_CLOEXEC);
    if (console < 0) return 1;
    int root = open(VAR_ROOT, O_RDONLY | O_NOFOLLOW_ANY | O_DIRECTORY | O_CLOEXEC);
    if (root < 0 || !ramfs(root, true) || clock_gettime(CLOCK_REALTIME, &started)) {
        send_line("VCLIP1 S refused RAM mount check\n");
        return 1;
    }
    if (!observe(root, NULL)) {
        send_line("VCLIP1 S baseline unavailable\n");
        return 1;
    }
    char status[128];
    snprintf(status, sizeof(status), "VCLIP1 S watching ramfs baseline=%zu\n", baseline);
    if (!send_line(status)) return 1;
#ifdef CEPHEUS_TRIO
    if (!trio(root)) {
        send_line("VCLIP1 S failed three-movie handoff\n");
        return 1;
    }
    return 0;
#endif
    struct candidate last = { 0 };
    unsigned stable = 0;
    for (unsigned second = 0; second < WATCH_SEC; ++second) {
        sleep(1);
        struct candidate clip = { 0 };
        if (!observe(root, &clip)) {
            send_line("VCLIP1 S ambiguous or inaccessible media\n");
            return 1;
        }
        if (!clip.present) { last.present = false; stable = 0; continue; }
        if (clip.st.st_size > MAX_BYTES) {
            send_line("VCLIP1 S over 160 MiB\n");
            return 1;
        }
        if (!last.present || !same_file(&last.st, &clip.st)) {
            snprintf(status, sizeof(status), "VCLIP1 S candidate source=%s bytes=%lld\n",
                clip.folder[0] ? "dcim" : "handoff", (long long)clip.st.st_size);
            send_line(status);
            last = clip;
            stable = 0;
            continue;
        }
        if (++stable < 3) continue;
        uint8_t *data = snapshot(root, &clip);
        if (!data) {
            if (stable == 3 || stable % 20 == 0) send_line("VCLIP1 S waiting for complete video\n");
            continue;
        }
        close(root);
        bool sent = send_clip(data, (size_t)clip.st.st_size);
        free(data);
        close(console);
        return sent ? 0 : 1;
    }
    send_line("VCLIP1 S timed out\n");
    return 1;
}
