#include "CDiskIO.h"
#include <CoreFoundation/CoreFoundation.h>
#include <IOKit/IOKitLib.h>
#include <IOKit/IOCFPlugIn.h>
#include <IOKit/scsi/SCSITaskLib.h>
#include <string.h>
#include <unistd.h>

// WD external drives block ATA SMART passthrough on the disk LUN, but expose a
// second LUN — an SES (SCSI Enclosure Services) device — that answers vendor
// RECEIVE DIAGNOSTIC RESULTS pages carrying the full 512-byte ATA SMART table
// (page 0x85) and the SMART pass/fail signature (page 0x84). This file reads
// those pages, mirroring what WD Drive Utilities does. Read-only.
//
// The SES diagnostic-page protocol (pages 0x84/0x85) and the bridge's SCSI
// quirks were reverse-engineered and documented by jyatesdotdev/wd-smart-reader
// (MIT): https://github.com/jyatesdotdev/wd-smart-reader

#define SES_MAX_PARENTS 16

static int reg_int(io_service_t s, CFStringRef key) {
    CFTypeRef ref = IORegistryEntryCreateCFProperty(s, key, kCFAllocatorDefault, 0);
    if (!ref) return -1;
    int v = -1;
    if (CFGetTypeID(ref) == CFNumberGetTypeID()) CFNumberGetValue(ref, kCFNumberIntType, &v);
    CFRelease(ref);
    return v;
}

static int reg_string(io_service_t s, CFStringRef key, char *out, int outSize) {
    if (!out || outSize <= 0) return -1;
    CFTypeRef ref = IORegistryEntrySearchCFProperty(
        s, kIOServicePlane, key, kCFAllocatorDefault,
        kIORegistryIterateRecursively | kIORegistryIterateParents);
    if (!ref) return -1;
    if (CFGetTypeID(ref) != CFStringGetTypeID()) { CFRelease(ref); return -1; }
    char buf[256];
    Boolean ok = CFStringGetCString((CFStringRef)ref, buf, sizeof(buf), kCFStringEncodingUTF8);
    CFRelease(ref);
    if (!ok) return -1;
    char *start = buf;
    while (*start == ' ' || *start == '\t') start++;
    size_t len = strlen(start);
    while (len > 0 && (start[len-1] == ' ' || start[len-1] == '\t' ||
                       start[len-1] == '\n' || start[len-1] == '\r')) start[--len] = '\0';
    strlcpy(out, start, outSize);
    return 0;
}

static int is_wd(const char *v) {
    return strcmp(v, "WD") == 0 || strcmp(v, "WDC") == 0;
}

static int hexval(char c) {
    if (c >= '0' && c <= '9') return c - '0';
    if (c >= 'a' && c <= 'f') return c - 'a' + 10;
    if (c >= 'A' && c <= 'F') return c - 'A' + 10;
    return -1;
}

// WD encodes the USB serial as hex ASCII ("5758..." == "WX..."). Decode when the
// string is even-length hex that decodes to printable ASCII; else pass through.
static void decode_wd_serial(const char *hex, char *out, int outSize) {
    if (!out || outSize <= 0) return;
    size_t n = strlen(hex);
    if (n < 2 || (n & 1)) { strlcpy(out, hex, outSize); return; }
    for (size_t i = 0; i < n; i++) if (hexval(hex[i]) < 0) { strlcpy(out, hex, outSize); return; }
    char *p = out;
    size_t cap = (size_t)outSize;
    for (size_t i = 0; i < n && cap > 1; i += 2) {
        int v = (hexval(hex[i]) << 4) | hexval(hex[i+1]);
        if (v < 0x20 || v > 0x7E) { strlcpy(out, hex, outSize); return; }
        *p++ = (char)v;
        cap--;
    }
    *p = '\0';
}

static uint64_t parent_id(io_service_t s) {
    io_registry_entry_t parent = IO_OBJECT_NULL;
    if (IORegistryEntryGetParentEntry(s, kIOServicePlane, &parent) != KERN_SUCCESS) return 0;
    uint64_t id = 0;
    IORegistryEntryGetRegistryEntryID(parent, &id);
    IOObjectRelease(parent);
    return id;
}

// Whole-disk BSD name (e.g. "disk4") under a disk LUN nub.
static int disk_bsd_name(io_service_t nub, char *out, int outSize) {
    io_iterator_t it;
    if (IORegistryEntryCreateIterator(nub, kIOServicePlane, kIORegistryIterateRecursively, &it) != KERN_SUCCESS)
        return -1;
    int found = 0;
    io_service_t child;
    while (!found && (child = IOIteratorNext(it)) != IO_OBJECT_NULL) {
        if (IOObjectConformsTo(child, "IOMedia")) {
            CFTypeRef wholeRef = IORegistryEntryCreateCFProperty(child, CFSTR("Whole"), kCFAllocatorDefault, 0);
            int whole = wholeRef && CFGetTypeID(wholeRef) == CFBooleanGetTypeID() && CFBooleanGetValue(wholeRef);
            if (wholeRef) CFRelease(wholeRef);
            if (whole) {
                CFTypeRef bsdRef = IORegistryEntryCreateCFProperty(child, CFSTR("BSD Name"), kCFAllocatorDefault, 0);
                if (bsdRef && CFGetTypeID(bsdRef) == CFStringGetTypeID()) {
                    CFStringGetCString((CFStringRef)bsdRef, out, outSize, kCFStringEncodingUTF8);
                    found = 1;
                }
                if (bsdRef) CFRelease(bsdRef);
            }
        }
        IOObjectRelease(child);
    }
    IOObjectRelease(it);
    return found ? 0 : -1;
}

// Returns 1 if disk bsd_name has a WD SES sibling. Fills the disk LUN's parent
// registry ID and identity strings (model / firmware / serial).
static int discover(const char *bsd_name, uint64_t *diskParent,
                    char *model, int modelSize,
                    char *firmware, int firmwareSize,
                    char *serial, int serialSize) {
    uint64_t sesParents[SES_MAX_PARENTS];
    int sesCount = 0;
    int foundDisk = 0;
    *diskParent = 0;

    io_iterator_t iter;
    CFMutableDictionaryRef match = IOServiceMatching("IOSCSIPeripheralDeviceNub");
    if (IOServiceGetMatchingServices(MACH_PORT_NULL, match, &iter) != KERN_SUCCESS)
        return 0;

    io_service_t service;
    while ((service = IOIteratorNext(iter)) != IO_OBJECT_NULL) {
        char vendor[32] = {0};
        char product[64] = {0};
        if (reg_string(service, CFSTR("Vendor Identification"), vendor, sizeof(vendor)) != 0 ||
            !is_wd(vendor)) {
            IOObjectRelease(service);
            continue;
        }
        reg_string(service, CFSTR("Product Identification"), product, sizeof(product));
        int type = reg_int(service, CFSTR("Peripheral Device Type"));

        if (type == 13 || strstr(product, "SES")) {
            if (sesCount < SES_MAX_PARENTS) sesParents[sesCount++] = parent_id(service);
        } else if (type == 0) {
            char bsd[64] = {0};
            if (disk_bsd_name(service, bsd, sizeof(bsd)) == 0 && strcmp(bsd, bsd_name) == 0) {
                *diskParent = parent_id(service);
                reg_string(service, CFSTR("Product Identification"), model, modelSize);
                reg_string(service, CFSTR("Product Revision Level"), firmware, firmwareSize);
                char rawSerial[64] = {0};
                if (reg_string(service, CFSTR("USB Serial Number"), rawSerial, sizeof(rawSerial)) == 0)
                    decode_wd_serial(rawSerial, serial, serialSize);
                foundDisk = 1;
            }
        }
        IOObjectRelease(service);
    }
    IOObjectRelease(iter);

    if (!foundDisk || *diskParent == 0) return 0;
    for (int i = 0; i < sesCount; i++) {
        if (sesParents[i] == *diskParent) return 1;
    }
    return 0;
}

// A handle mirroring ata_smart.c: the plugin interface is kept until teardown,
// because releasing it early leaks the SCSITaskUserClient.
typedef struct {
    IOCFPlugInInterface **plugin;
    SCSITaskDeviceInterface **dev;
} ses_handle;

// Open the SES nub under the given parent with exclusive access. Fills out and
// returns 0 on success; otherwise returns -1 and leaves out empty.
static int open_ses(uint64_t parent, ses_handle *out) {
    out->plugin = NULL;
    out->dev = NULL;
    io_iterator_t iter;
    CFMutableDictionaryRef match = IOServiceMatching("IOSCSIPeripheralDeviceNub");
    if (IOServiceGetMatchingServices(MACH_PORT_NULL, match, &iter) != KERN_SUCCESS)
        return -1;

    io_service_t service;
    while ((service = IOIteratorNext(iter)) != IO_OBJECT_NULL) {
        char vendor[32] = {0};
        char product[64] = {0};
        reg_string(service, CFSTR("Vendor Identification"), vendor, sizeof(vendor));
        reg_string(service, CFSTR("Product Identification"), product, sizeof(product));
        int type = reg_int(service, CFSTR("Peripheral Device Type"));
        int isSES = is_wd(vendor) && (type == 13 || strstr(product, "SES"));

        if (isSES && parent_id(service) == parent) {
            IOCFPlugInInterface **plugin = NULL;
            SInt32 score = 0;
            if (IOCreatePlugInInterfaceForService(service, kIOSCSITaskDeviceUserClientTypeID,
                                                  kIOCFPlugInInterfaceID, &plugin, &score) == kIOReturnSuccess && plugin) {
                SCSITaskDeviceInterface **dev = NULL;
                (*plugin)->QueryInterface(plugin, CFUUIDGetUUIDBytes(kIOSCSITaskDeviceInterfaceID), (LPVOID *)&dev);
                if (dev) {
                    if ((*dev)->ObtainExclusiveAccess(dev) == kIOReturnSuccess) {
                        out->plugin = plugin;
                        out->dev = dev;
                    } else {
                        (*dev)->Release(dev);
                        IODestroyPlugInInterface(plugin);
                    }
                } else {
                    IODestroyPlugInInterface(plugin);
                }
            }
            IOObjectRelease(service);
            break;
        }
        IOObjectRelease(service);
    }
    IOObjectRelease(iter);
    return out->dev ? 0 : -1;
}

static void close_ses(ses_handle *h) {
    if (h->dev) {
        (*h->dev)->ReleaseExclusiveAccess(h->dev);
        (*h->dev)->Release(h->dev);
        h->dev = NULL;
    }
    if (h->plugin) {
        IODestroyPlugInInterface(h->plugin);
        h->plugin = NULL;
    }
}

// RECEIVE DIAGNOSTIC RESULTS (0x1C) with a page code. Returns 0 on success.
static int ses_receive_diagnostic(SCSITaskDeviceInterface **dev, unsigned char page,
                                  unsigned char *buf, unsigned int size) {
    SCSICommandDescriptorBlock cdb = {0};
    cdb[0] = 0x1C;                    // RECEIVE DIAGNOSTIC RESULTS
    cdb[1] = 0x01;                    // PCV: page code valid
    cdb[2] = page;
    cdb[3] = (size >> 8) & 0xFF;      // allocation length MSB
    cdb[4] = size & 0xFF;             // allocation length LSB

    SCSITaskInterface **task = (*dev)->CreateSCSITask(dev);
    if (!task) return -1;
    (*task)->SetCommandDescriptorBlock(task, cdb, kSCSICDBSize_6Byte);
    IOVirtualRange range = { .address = (IOVirtualAddress)buf, .length = size };
    (*task)->SetScatterGatherEntries(task, &range, 1, size, kSCSIDataTransfer_FromTargetToInitiator);
    (*task)->SetTimeoutDuration(task, 10000);
    SCSI_Sense_Data sense = {0};
    SCSITaskStatus status = 0;
    UInt64 transferred = 0;
    IOReturn kr = (*task)->ExecuteTaskSync(task, &sense, &status, &transferred);
    (*task)->Release(task);
    if (kr != kIOReturnSuccess) return -2;
    if (status != kSCSITaskStatus_GOOD) return -3;
    return 0;
}

int cdiskio_has_ses_sibling(const char *bsd_name) {
    if (!bsd_name) return 0;
    uint64_t parent = 0;
    return discover(bsd_name, &parent, NULL, 0, NULL, 0, NULL, 0);
}

int cdiskio_read_ses_smart(const char *bsd_name,
                           unsigned char *smart_data, int smart_size,
                           int *threshold_exceeded,
                           char *model, int model_size,
                           char *firmware, int firmware_size,
                           char *serial, int serial_size) {
    if (!bsd_name || !smart_data || smart_size < 512 || !threshold_exceeded) return -1;

    uint64_t parent = 0;
    int hasSES = discover(bsd_name, &parent, model, model_size, firmware, firmware_size, serial, serial_size);
    if (!hasSES) return -4;

    ses_handle h = {0};
    // The SES device has a single exclusive holder; retry briefly when another
    // reader (e.g. a concurrent read in the app) currently holds it.
    for (int attempt = 0; attempt < 5; attempt++) {
        if (open_ses(parent, &h) == 0) break;
        if (attempt < 4) usleep(200 * 1000);
    }
    if (!h.dev) return -5;

    // Page 0x84: SMART pass/fail signature (ATA SMART RETURN STATUS bytes).
    *threshold_exceeded = -1;
    unsigned char statusPage[7] = {0};
    if (ses_receive_diagnostic(h.dev, 0x84, statusPage, sizeof(statusPage)) == 0) {
        unsigned char msb = statusPage[5];
        unsigned char lsb = statusPage[6];
        if (msb == 0xC2 && lsb == 0x4F) *threshold_exceeded = 0;       // passed
        else if (msb == 0x2C && lsb == 0xF4) *threshold_exceeded = 1;  // failed
    }

    // Page 0x85: 8-byte header + 512-byte ATA SMART data.
    unsigned char dataPage[520] = {0};
    int rc = ses_receive_diagnostic(h.dev, 0x85, dataPage, sizeof(dataPage));
    close_ses(&h);
    if (rc != 0) return -6;
    memcpy(smart_data, dataPage + 8, 512);
    return 0;
}
