/* macOS only. Snapshot a single RX2 or recover the exact pre-stage service.
 * The caller checks the stock launch, RAM profile, RX2 idle state and GPT.
 * Never accept a caller-supplied USB serial, VID or PID. */
#include <CoreFoundation/CFNumber.h>
#include <IOKit/IOCFPlugIn.h>
#include <IOKit/usb/IOUSBLib.h>
#include <inttypes.h>
#include <stdio.h>
#include <string.h>

static int64_t number(io_service_t service, CFStringRef key)
{
    CFTypeRef value = IORegistryEntryCreateCFProperty(service, key, kCFAllocatorDefault, 0);
    int64_t result = -1;
    if (value) {
        if (CFGetTypeID(value) == CFNumberGetTypeID())
            CFNumberGetValue(value, kCFNumberSInt64Type, &result);
        CFRelease(value);
    }
    return result;
}

static int recover(io_service_t service)
{
    IOCFPlugInInterface **plugin = NULL;
    IOUSBDeviceInterface245 **device = NULL;
    SInt32 score;
    if (IOCreatePlugInInterfaceForService(service, kIOUSBDeviceUserClientTypeID,
        kIOCFPlugInInterfaceID, &plugin, &score) || !plugin) return 4;
    HRESULT error = (*plugin)->QueryInterface(plugin, CFUUIDGetUUIDBytes(kIOUSBDeviceInterfaceID245),
                                              (LPVOID *)&device);
    (*plugin)->Release(plugin);
    if (error || !device) return 5;
    UInt16 vid, pid;
    int result = 6;
    if (!(*device)->GetDeviceVendor(device, &vid) && !(*device)->GetDeviceProduct(device, &pid) &&
        vid == 0x18d1 && pid == 0xd00d && !(*device)->USBDeviceOpen(device)) {
        IOReturn rc = (*device)->USBDeviceReEnumerate(device, 0);
        if (rc) {
            fprintf(stderr, "RX2 USBDeviceReEnumerate failed (%#x)\n", rc);
            (*device)->USBDeviceClose(device);
        } else {
            result = 0;
        }
    }
    (*device)->Release(device);
    return result;
}

int main(int argc, char **argv)
{
    if (argc != 1 && (argc != 3 || strcmp(argv[1], "--recover"))) return 1;
    io_iterator_t iter = IO_OBJECT_NULL;
    if (IOServiceGetMatchingServices(kIOMainPortDefault, IOServiceMatching("IOUSBHostDevice"), &iter))
        return 1;
    int result = 2;  /* absent during re-enumeration */
    io_service_t candidate = IO_OBJECT_NULL, service;
    while ((service = IOIteratorNext(iter))) {
        CFTypeRef serial = IORegistryEntryCreateCFProperty(service, CFSTR("USB Serial Number"),
                                                          kCFAllocatorDefault, 0);
        bool rx2 = serial && CFEqual(serial, CFSTR("xnuloader"));
        if (serial) CFRelease(serial);
        bool ids = number(service, CFSTR("idVendor")) == 0x18d1 &&
                   (uint16_t)number(service, CFSTR("idProduct")) == 0xd00d;
        if (rx2 && ids && !candidate) {
            candidate = service;
        } else {
            IOObjectRelease(service);
            if (rx2 || ids) {
                result = 3;  /* wrong identity or ambiguous */
                goto done;
            }
        }
    }
    if (!IOIteratorIsValid(iter)) {
        result = 3;
        goto done;
    }
    if (candidate) {
        uint64_t id;
        int64_t port = number(candidate, CFSTR("locationID"));
        result = 3;
        if (port == -1 || !port || IORegistryEntryGetRegistryEntryID(candidate, &id) || !id)
            goto done;
        char identity[32];
        snprintf(identity, sizeof(identity), "%" PRIx64 ":%08" PRIx32, id, (uint32_t)port);
        if (argc == 1) {
            puts(identity);
            result = 0;
        } else if (!strcmp(identity, argv[2])) {
            result = recover(candidate);
        }
    }
done:
    if (candidate) IOObjectRelease(candidate);
    IOObjectRelease(iter);
    return result;
}
