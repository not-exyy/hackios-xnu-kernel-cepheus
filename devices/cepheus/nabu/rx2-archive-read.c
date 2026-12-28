/*
 * macOS. Read one RDWVAR slot from an idle Mi 9 RX2 over one USB connection.
 * No general fastboot command input, no device writes, resets or reconfiguration.
 * A .partial file is append-only. The caller publishes it only after verification.
 * clang -O2 rx2-archive-read.c -framework IOKit -framework CoreFoundation -lz -o rx2-archive-read
 */
#include <CommonCrypto/CommonDigest.h>
#include <err.h>
#include <fcntl.h>
#include <inttypes.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>
#include <zlib.h>

#ifndef CEPHEUS_GPT_SHA256
#define CEPHEUS_GPT_SHA256 "" /* No profile can never match a GPT. */
#endif
#define BLOCK 4096u
#define SLOT (2ULL << 30)
#define FIRST (8ULL << 30)
#define REQUEST (2u << 20)
#define TRANSFER (1u << 20)

static uint8_t data[REQUEST];
static uint64_t position;

/* IOKit */
#include <CoreFoundation/CFNumber.h>
#include <IOKit/IOCFPlugIn.h>
#include <IOKit/usb/IOUSBLib.h>

static IOUSBInterfaceInterface245 **usb;
static UInt8 in_pipe, out_pipe;

static int property(io_service_t service, CFStringRef key)
{
    CFTypeRef value = IORegistryEntryCreateCFProperty(service, key, kCFAllocatorDefault, 0);
    int64_t n = -1;
    if (value) {
        if (CFGetTypeID(value) == CFNumberGetTypeID())
            CFNumberGetValue(value, kCFNumberSInt64Type, &n);
        CFRelease(value);
    }
    return n == -1 ? -1 : (uint16_t)n;
}

static void *interface_for(io_service_t service, CFUUIDRef client, CFUUIDRef interface)
{
    IOCFPlugInInterface **plugin = NULL;
    SInt32 score;
    if (IOCreatePlugInInterfaceForService(service, client, kIOCFPlugInInterfaceID, &plugin, &score) || !plugin)
        errx(1, "Could not open RX2 plug-in");
    void *result = NULL;
    HRESULT rc = (*plugin)->QueryInterface(plugin, CFUUIDGetUUIDBytes(interface), (LPVOID *)&result);
    (*plugin)->Release(plugin);
    if (rc || !result) errx(1, "Missing RX2 USB interface");
    return result;
}

static void disconnect_rx2(void)
{
    (*usb)->USBInterfaceClose(usb);
    (*usb)->Release(usb);
}

static void connect_rx2(void)
{
    io_iterator_t iter;
    io_service_t candidate = IO_OBJECT_NULL, service;
    if (IOServiceGetMatchingServices(kIOMainPortDefault, IOServiceMatching("IOUSBHostDevice"), &iter))
        errx(1, "Cannot enumerate USB");
    while ((service = IOIteratorNext(iter))) {
        CFTypeRef serial = IORegistryEntryCreateCFProperty(service, CFSTR("USB Serial Number"), kCFAllocatorDefault, 0);
        int named = serial && CFEqual(serial, CFSTR("xnuloader"));
        if (serial) CFRelease(serial);
        int ids = property(service, CFSTR("idVendor")) == 0x18d1 && property(service, CFSTR("idProduct")) == 0xd00d;
        if (named || ids) {
            if (!named || !ids || candidate) errx(1, "Ambiguous RX2 device");
            candidate = service;
        } else IOObjectRelease(service);
    }
    if (!candidate || !IOIteratorIsValid(iter)) errx(1, "Expected exactly one RX2 device");
    IOObjectRelease(iter);
    IOUSBDeviceInterface245 **dev = interface_for(candidate, kIOUSBDeviceUserClientTypeID, kIOUSBDeviceInterfaceID245);
    IOObjectRelease(candidate);
    IOUSBFindInterfaceRequest req = {0xff, 0x42, 3, 0};
    if ((*dev)->CreateInterfaceIterator(dev, &req, &iter)) errx(1, "Cannot find fastboot interface");
    service = IOIteratorNext(iter);
    if (!service || IOIteratorNext(iter) || !IOIteratorIsValid(iter)) errx(1, "Expected one fastboot interface");
    usb = interface_for(service, kIOUSBInterfaceUserClientTypeID, kIOUSBInterfaceInterfaceID245);
    IOObjectRelease(service);
    IOObjectRelease(iter);
    (*dev)->Release(dev);
    UInt16 vid, pid;
    UInt8 endpoints;
    if ((*usb)->GetDeviceVendor(usb, &vid) || vid != 0x18d1 ||
        (*usb)->GetDeviceProduct(usb, &pid) || pid != 0xd00d ||
        (*usb)->USBInterfaceOpen(usb)) errx(1, "Cannot open RX2 exclusively");
    atexit(disconnect_rx2);
    if ((*usb)->GetNumEndpoints(usb, &endpoints) || endpoints != 2) errx(1, "Bad RX2 endpoints");
    for (UInt8 p = 1; p <= endpoints; p++) {
        UInt8 dir, ep, type, interval;
        UInt16 size;
        if ((*usb)->GetPipeProperties(usb, p, &dir, &ep, &type, &size, &interval) ||
            ep != 1 || type != kUSBBulk || (size != 512 && size != 1024)) errx(1, "Bad RX2 bulk pipe");
        if (dir == kUSBIn) in_pipe = p;
        if (dir == kUSBOut) out_pipe = p;
    }
    if (!in_pipe || !out_pipe) errx(1, "Missing RX2 pipes");
}

static void send_command(const char *command)
{
    IOReturn rc = (*usb)->WritePipeTO(usb, out_pipe, (void *)command, (UInt32)strlen(command), 5000, 10000);
    if (rc) errx(1, "RX2 command failed at %" PRIu64 " (%#x)", position, rc);
}

static unsigned receive(void *buffer, unsigned size)
{
    UInt32 got = size;
    IOReturn rc = (*usb)->ReadPipeTO(usb, in_pipe, buffer, &got, 5000, 12000);
    if (rc) errx(1, "RX2 read failed at %" PRIu64 " (%#x)", position, rc);
    return got;
}

/* Protocol */
static void expect(const char *prefix, int exact)
{
    char response[64];
    unsigned n = receive(response, sizeof(response));
    size_t len = strlen(prefix);
    if (n < len || (exact && n != len) || memcmp(response, prefix, len))
        errx(1, "Expected RX2 response %s at %" PRIu64, prefix, position);
}

static void upload(unsigned size)
{
    char reply[16];
    snprintf(reply, sizeof(reply), "DATA%08x", size);
    send_command("upload");
    expect(reply, 1);
    for (unsigned done = 0; done < size;) {
        unsigned wanted = size - done > TRANSFER ? TRANSFER : size - done;
        if (receive(data + done, wanted) != wanted) errx(1, "Short USB payload at %" PRIu64, position);
        done += wanted;
    }
    expect("OKAY", 1);
}

static void verify_rx2(void)
{
    send_command("getvar:board");
    expect("OKAYcepheus", 1);
    send_command("getvar:usb");
    expect("OKAYrx2 ", 0);
    send_command("getvar:result");
    expect("OKAYidle", 1);
    send_command("oem gpt 0");
    expect("OKAYvalidated primary and backup GPT; read only", 1);
    upload(5 * BLOCK);
    uint8_t digest[CC_SHA256_DIGEST_LENGTH];
    char hex[65];
    CC_SHA256(data, 5 * BLOCK, digest);
    for (int i = 0; i < 32; i++) snprintf(hex + 2 * i, 3, "%02x", digest[i]);
    if (strcmp(hex, CEPHEUS_GPT_SHA256))
        errx(1, "GPT differs from the Mi 9 installation");
}

static void read_slot(unsigned slot, uint64_t offset, unsigned size)
{
    if (slot > 1 || offset >= SLOT || !size || size > REQUEST || size > SLOT - offset ||
        size % BLOCK || offset % BLOCK) errx(1, "Invalid archive read");
    char command[64];
    uint64_t absolute = FIRST + slot * SLOT + offset;
    snprintf(command, sizeof(command), "oem darwin-read 0 %" PRIx64 " %x", absolute, size);
    send_command(command);
    expect("OKAYdarwin read only", 1);
    upload(size);
}

struct header {
    char magic[8];
    uint32_t version, slot;
    uint64_t generation, bytes, entries, epoch;
    uint32_t crc, head_crc;
};
_Static_assert(sizeof(struct header) == 56, "RDWVAR header layout");

static void exact_read(int fd, void *target, unsigned n, uint64_t at)
{
    if (pread(fd, target, n, (off_t)at) != (ssize_t)n) errx(1, "Could not read local partial file");
}

static void append(int fd, const uint8_t *src, unsigned n)
{
    while (n) {
        ssize_t written = write(fd, src, n);
        if (written <= 0) err(1, "Appending local backup");
        src += written;
        n -= written;
    }
}

static void snapshot(unsigned slot, int fd, uint64_t have)
{
    uint8_t head[BLOCK], zero[BLOCK] = {0};
    read_slot(slot, 0, BLOCK);
    memcpy(head, data, BLOCK);
    struct header h;
    memcpy(&h, head, sizeof(h));
    uint32_t expected = h.head_crc;
    h.head_crc = 0;
    if (memcmp(head, zero, BLOCK) && (memcmp(h.magic, "RDWVAR\0", 8) || h.version != 1 ||
        h.slot != slot || !h.generation || !h.entries || !h.bytes || h.bytes > SLOT - BLOCK ||
        crc32(0, (const Bytef *)&h, sizeof(h)) != expected ||
        memcmp(head + sizeof(h), zero, BLOCK - sizeof(h)))) errx(1, "Unrecognized archive header");
    uint64_t total = BLOCK + (h.bytes + BLOCK - 1) / BLOCK * BLOCK;
    if (have > total) errx(1, "Partial backup is too large");
    unsigned prefix = have < BLOCK ? (unsigned)have : BLOCK;
    exact_read(fd, data, prefix, 0);
    if (memcmp(data, head, prefix)) errx(1, "Slot header changed since partial backup");
    if (have < BLOCK) {
        append(fd, head + prefix, BLOCK - prefix);
        have = BLOCK;
    }
    fprintf(stderr, "Slot %u generation %" PRIu64 " resume at %" PRIu64 "/%" PRIu64 " bytes\n",
            slot, h.generation, have, total);
    position = have;
    while (position < total) {
        uint64_t start = position / BLOCK * BLOCK;
        unsigned n = total - start > REQUEST ? REQUEST : (unsigned)(total - start);
        unsigned skip = (unsigned)(position - start);
        read_slot(slot, start, n);
        if (skip) {
            exact_read(fd, zero, skip, start);
            if (memcmp(data, zero, skip)) errx(1, "Partial tail differs from device");
        }
        append(fd, data + skip, n - skip);
        position = start + n;
        if (position == total || position / (32 << 20) != start / (32 << 20))
            fprintf(stderr, "Slot %u saved %" PRIu64 "/%" PRIu64 " bytes\n", slot, position, total);
    }
    read_slot(slot, 0, BLOCK);
    if (memcmp(head, data, BLOCK)) errx(1, "Slot header changed during backup");
    if (fsync(fd)) err(1, "Syncing local backup");
    uint32_t crc = 0;
    for (uint64_t used = 0; used < h.bytes;) {
        unsigned n = h.bytes - used > REQUEST ? REQUEST : (unsigned)(h.bytes - used);
        exact_read(fd, data, n, BLOCK + used);
        crc = crc32(crc, data, n);
        used += n;
    }
    if (crc != h.crc) errx(1, "Local archive CRC mismatch, keep partial for inspection");
    fprintf(stderr, "Slot %u verified %" PRIu64 " bytes, CRC32 %08x\n", slot, h.bytes, crc);
}

int main(int argc, char **argv)
{
    if (argc != 3 || (strcmp(argv[1], "0") && strcmp(argv[1], "1")))
        errx(1, "Usage: rx2-archive-read SLOT DIRECTORY/slot-N.partial");
    unsigned slot = (unsigned)(argv[1][0] - '0');
    char *slash = strrchr(argv[2], '/');
    if (!slash) errx(1, "Use a private backup directory");
    const char *name = slash + 1;
    *slash = 0;
    char a[32], b[32];
    snprintf(a, sizeof(a), "slot-%u.partial", slot);
    snprintf(b, sizeof(b), "archive-%u.partial", slot);
    if (strcmp(a, name) && strcmp(b, name)) errx(1, "Wrong partial file name");
    int dir = open(argv[2], O_RDONLY | O_DIRECTORY | O_NOFOLLOW);
    struct stat st;
    if (dir < 0 || fstat(dir, &st) || st.st_uid != geteuid() || (st.st_mode & 077))
        errx(1, "Private backup directory required");
    int fd = openat(dir, name, O_RDWR | O_CREAT | O_APPEND | O_NOFOLLOW | O_EXLOCK | O_NONBLOCK, 0600);
    close(dir);
    if (fd < 0 || fstat(fd, &st) || st.st_uid != geteuid() || !S_ISREG(st.st_mode) || st.st_nlink != 1)
        errx(1, "Expected an unlocked regular partial backup");
    connect_rx2();
    verify_rx2();
    snapshot(slot, fd, (uint64_t)st.st_size);
    if (close(fd)) err(1, "Closing backup");
    return 0;
}
