/* Read the DT candidates stored in Android boot and dtbo on cepheus. The host
 * selects one index to export per partition; all candidates get SHA-256.
 * All offsets in the log are relative to the named partition. */
#include <CommonCrypto/CommonDigest.h>
#include <errno.h>
#include <fcntl.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <zlib.h>

enum { MAX_IMAGE = 128 * 1024 * 1024, MAX_TREE = 8 * 1024 * 1024 };
static const unsigned char magic[] = { 0xd0, 0x0d, 0xfe, 0xed };
static uint32_t be(const unsigned char *p)
{
    return (uint32_t)p[0]<<24 | (uint32_t)p[1]<<16 | (uint32_t)p[2]<<8 | p[3];
}
static uint32_t le(const unsigned char *p)
{
    return (uint32_t)p[3]<<24 | (uint32_t)p[2]<<16 | (uint32_t)p[1]<<8 | p[0];
}
static int read_at(int fd, unsigned char *p, size_t n, uint64_t off)
{
    while (n) {
        ssize_t got = pread(fd, p, n, off);
        if (got < 0 && errno == EINTR) continue;
        if (got <= 0) return -1;
        p += got;
        n -= got;
        off += got;
    }
    return 0;
}
static int tree(const unsigned char *p, size_t avail)
{
    if (avail < 40 || memcmp(p, magic, 4)) return 0;
    uint32_t size = be(p + 4);
    if (size < 40 || size > avail || size > MAX_TREE || be(p + 20) != 17 ||
        be(p + 8) < 40 || be(p + 8) > size - 4 || be(p + 36) > size - be(p + 8) ||
        be(p + 12) > size || be(p + 32) > size - be(p + 12) || be(p + be(p + 8)) != 1) return 0;
    return (int)size;
}
static int record(const char *name, unsigned i, uint64_t offset,
                  const unsigned char *data, int size, int selected)
{
    unsigned char digest[CC_SHA256_DIGEST_LENGTH];
    CC_SHA256(data, (CC_LONG)size, digest);
    char hash[65];
    for (unsigned j = 0; j < sizeof(digest); j++) snprintf(hash + j*2, 3, "%02x", digest[j]);
    printf("DTBFILE %s %u %llu %d %s\n", name, i, (unsigned long long)offset, size, hash);
    if ((int)i != selected) return 0;
    unsigned long bytes = compressBound(size);
    unsigned char *wire = malloc(bytes);
    if (!wire || compress2(wire, &bytes, data, size, 6) != Z_OK) { free(wire); return -1; }
    /* Keep each console write within the loader's line size. Number chunks
     * so a dropped line cannot silently become a valid readback. */
    for (unsigned long at = 0; at < bytes; at += 80) {
        char line[161];
        unsigned long count = bytes-at < 80 ? bytes-at : 80;
        for (unsigned long j = 0; j < count; j++) snprintf(line + 2*j, 3, "%02x", wire[at+j]);
        printf("DTBDATA %s %u %lu %s\n", name, i, at, line);
    }
    free(wire);
    return 0;
}
static int scan(int fd, uint64_t off, size_t len, unsigned *count, int selected)
{
    if (!len || len > MAX_IMAGE || off > MAX_IMAGE || len > MAX_IMAGE-off) return -1;
    unsigned char *data = malloc(len);
    if (!data || read_at(fd, data, len, off)) { free(data); return -1; }
    int result = 0;
    for (size_t at = 0; at + 40 <= len;) {
        const unsigned char *start = memchr(data+at, magic[0], len-at-39);
        if (!start) break;
        at = start-data;
        int size = tree(start, len-at);
        if (!size) { at++; continue; }
        if (record("boot", (*count)++, off+at, start, size, selected)) { result = -1; break; }
        at += size;
    }
    free(data);
    return result;
}
static uint64_t rounded(uint64_t size, uint32_t page)
{
    return (size + page-1) & ~(uint64_t)(page-1);
}
static int inspect_boot(int fd, const unsigned char *h, int selected)
{
    uint32_t page = le(h+36), version = le(h+40);
    if (memcmp(h, "ANDROID!", 8) || version > 2 || page < 2048 ||
        page > 65536 || (page & (page-1))) return -1;
    printf("DTBHEADER boot v%u page=%u kernel=%u\n", version, page, le(h+8));
    unsigned count = 0;
    if (scan(fd, page, le(h+8), &count, selected)) return -1;
    if (version == 2 && le(h+1648)) {
        uint64_t at = page + rounded(le(h+8),page) + rounded(le(h+16),page) +
                      rounded(le(h+24),page) + rounded(le(h+1632),page);
        if (scan(fd, at, le(h+1648), &count, selected)) return -1;
    }
    return count && (selected < 0 || (unsigned)selected < count) ? 0 : -1;
}
static int inspect_dtbo(int fd, const unsigned char *h, int selected)
{
    uint32_t total=be(h+4), width=be(h+12), count=be(h+16), entries=be(h+20);
    if (be(h)!=0xd7b7ab1e || total<32 || total>MAX_IMAGE || be(h+8)<32 ||
        entries<be(h+8) || entries>total || width<32 || !count || count>(total-entries)/width ||
        count>512 || be(h+28)!=0) return -1;
    printf("DTBHEADER dtbo entries=%u total=%u\n", count, total);
    for (unsigned i=0; i<count; i++) {
        unsigned char entry[32];
        if (read_at(fd, entry, sizeof(entry), entries+(uint64_t)i*width)) return -1;
        uint32_t size=be(entry), at=be(entry+4);
        if (at<entries+(uint64_t)width*count || at>total || size<40 || size>MAX_TREE || size>total-at) return -1;
        unsigned char *data=malloc(size);
        if (!data || read_at(fd,data,size,at)) { free(data); return -1; }
        int len=tree(data,size);
        int failed=!len || record("dtbo", i, at, data, len, selected);
        free(data);
        if (failed) return -1;
    }
    return selected < 0 || (unsigned)selected < count ? 0 : -1;
}
int main(int argc, char **argv)
{
    if (argc != 4) return 2;
    int boot = !strcmp(argv[1],"boot");
    if (!boot && strcmp(argv[1],"dtbo")) return 2;
    char *end;
    long selected=strtol(argv[3],&end,10);
    if (end==argv[3] || *end || selected < -1 || selected>511) return 2;
    int fd=open(argv[2], O_RDONLY);
    unsigned char header[2048];
    int result=-1;
    if (fd >= 0 && !read_at(fd,header,sizeof(header),0))
        result=boot ? inspect_boot(fd,header,(int)selected) : inspect_dtbo(fd,header,(int)selected);
    if (fd >= 0) close(fd);
    printf("DTBRESULT %s %s\n", argv[1], result ? "failed" : "ok");
    return result ? 1 : 0;
}
