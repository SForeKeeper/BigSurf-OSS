// SPDX-License-Identifier: BSD-3-Clause
// One read-only Contact Count Maximum feature GET_REPORT. No event subscription,
// report writes, device seizure, driver installation, or implicit privacy prompt.
#include <CoreFoundation/CoreFoundation.h>
#include <IOKit/hid/IOHIDManager.h>
#include <IOKit/hidsystem/IOHIDLib.h>
#include <cstdio>
#include <cstring>
#include <cstdint>
#include "../SyntheticDigitizer.hpp"

static bool validMaximum(CFIndex value, CFIndex minimum, CFIndex maximum) {
    return minimum >= 0 && maximum >= minimum && value >= minimum && value <= maximum && value > 0 && value <= UINT16_MAX;
}
static bool touchscreenElement(IOHIDElementRef element) {
    for (unsigned depth = 0; element && depth < 32; ++depth, element = IOHIDElementGetParent(element))
        if (IOHIDElementGetType(element) == kIOHIDElementTypeCollection &&
            IOHIDElementGetUsagePage(element) == 0x0d && IOHIDElementGetUsage(element) == 0x04) return true;
    return false;
}
// Two IOHIDDevices carry the Elan 04f3:4374 IDs: BigSurfI2CHIDDevice (Transport "I2C",
// the touchscreen itself) and BigSurfNativePen, the pen event bridge (Transport "BigSurf",
// NativePen.cpp). The probe reads the I2C transport device and nothing else.
struct ProbeCandidate { long vendor, product; const char *transport; };
enum { kNoTouchDevice = -1, kAmbiguousTouchDevice = -2 };
static long selectTouchDevice(const ProbeCandidate *candidates, long count) {
    long chosen = kNoTouchDevice;
    for (long i = 0; i < count; ++i) {
        const ProbeCandidate &c = candidates[i];
        if (c.vendor != 0x04f3 || c.product != 0x4374 || !c.transport || std::strcmp(c.transport, "I2C")) continue;
        if (chosen != kNoTouchDevice) return kAmbiguousTouchDevice;
        chosen = i;
    }
    return chosen;
}
static bool selectionTests() {
    const ProbeCandidate touch{0x04f3, 0x4374, "I2C"}, pen{0x04f3, 0x4374, "BigSurf"}, other{0x045e, 0x0922, "I2C"};
    const ProbeCandidate both[] = {pen, touch}, bothReversed[] = {touch, pen}, one[] = {touch}, penOnly[] = {pen},
                         untyped[] = {{0x04f3, 0x4374, nullptr}}, twoTouch[] = {touch, pen, touch}, foreign[] = {other, pen};
    return selectTouchDevice(both, 2) == 1 && selectTouchDevice(bothReversed, 2) == 0 && selectTouchDevice(one, 1) == 0 &&
           selectTouchDevice(penOnly, 1) == kNoTouchDevice && selectTouchDevice(nullptr, 0) == kNoTouchDevice &&
           selectTouchDevice(untyped, 1) == kNoTouchDevice && selectTouchDevice(twoTouch, 3) == kAmbiguousTouchDevice &&
           selectTouchDevice(foreign, 2) == kNoTouchDevice;
}
// Where one Feature field sits in its report, from the report descriptor: the
// HID 1.11 item walk (6.2.2) for the subset IOHIDFamily builds elements from.
struct FieldLocation { unsigned reportID = 0, bitOffset = 0, bitSize = 0, matches = 0; size_t reportBytes = 0; };
struct FeatureReport { uint8_t bytes[64] = {}; };
static bool locateTouchFeature(const uint8_t *d, size_t n, uint32_t page, uint32_t usage, FieldLocation &out) {
    struct Globals { uint32_t page = 0, size = 0, count = 0, id = 0; } g, stack[8];
    unsigned depth = 0, collections = 0, touchDepth = 0;
    uint32_t usages[64]; unsigned usageCount = 0; uint32_t usageMin = 0, usageMax = 0; bool range = false;
    uint32_t bits[256] = {};
    out = FieldLocation();
    if (!d || !n) return false;
    for (size_t i = 0; i < n;) {
        const uint8_t prefix = d[i];
        if (prefix == 0xfe) return false; // long items carry no IOHIDFamily element
        const size_t len = (prefix & 3) == 3 ? 4 : (prefix & 3);
        if (i + 1 + len > n) return false;
        uint32_t v = 0;
        for (size_t k = 0; k < len; ++k) v |= uint32_t(d[i + 1 + k]) << (8 * k);
        i += 1 + len;
        const uint8_t tag = prefix & 0xfc;
        auto full = [&](uint32_t u) { return len == 4 ? u : (g.page << 16) | u; };
        switch (tag) {
        case 0x04: g.page = v; break;
        case 0x74: g.size = v; break;
        case 0x94: g.count = v; break;
        case 0x84: if (!v || v > 255) return false; g.id = v; break;
        case 0xa4: if (depth == 8) return false; stack[depth++] = g; break;
        case 0xb4: if (!depth) return false; g = stack[--depth]; break;
        case 0x08: if (usageCount < 64) usages[usageCount++] = full(v); break;
        case 0x18: usageMin = full(v); range = true; break;
        case 0x28: usageMax = full(v); range = true; break;
        case 0xa0: // collection: the touchscreen is application 0x0d:0x04
            ++collections;
            if (!touchDepth && v == 1 && usageCount && usages[0] == 0x000d0004) touchDepth = collections;
            usageCount = 0; range = false; break;
        case 0xc0:
            if (!collections) return false;
            if (touchDepth == collections) touchDepth = 0;
            --collections; usageCount = 0; range = false; break;
        case 0x80: case 0x90: case 0xb0: {
            const uint64_t width = uint64_t(g.size) * g.count;
            if (tag == 0xb0) {
                if (uint64_t(bits[g.id]) + width > 8u * 16384u) return false; // Linux HID_MAX_BUFFER_SIZE
                if ((v & 3) == 2 && touchDepth) // data, variable: one usage per field
                    for (uint32_t f = 0; f < g.count; ++f) {
                        const uint32_t u = range ? (usageMin + f <= usageMax ? usageMin + f : usageMax)
                                                 : usageCount ? usages[f < usageCount ? f : usageCount - 1] : 0;
                        if (u == ((page << 16) | usage)) {
                            if (!out.matches++) { out.reportID = g.id; out.bitOffset = bits[g.id] + f * g.size; out.bitSize = g.size; }
                        }
                    }
                bits[g.id] += uint32_t(width);
            }
            usageCount = 0; range = false; break;
        }
        default: break; // logical/physical/unit and other locals do not move fields
        }
    }
    if (!out.matches || collections) { out.matches = 0; return false; }
    out.reportBytes = (bits[out.reportID] + 7) / 8 + (out.reportID ? 1 : 0);
    return true;
}
// The report as GET_REPORT returns it: a numbered report starts with its ID.
static bool extractField(const uint8_t *report, size_t length, const FieldLocation &field, uint32_t &value) {
    if (!report || !field.bitSize || field.bitSize > 32) return false;
    const size_t base = field.reportID ? 8 : 0, first = base + field.bitOffset, end = first + field.bitSize;
    if (field.reportID && (!length || report[0] != field.reportID)) return false;
    if ((end + 7) / 8 > length) return false;
    value = 0;
    for (size_t b = first; b < end; ++b) value |= uint32_t((report[b / 8] >> (b % 8)) & 1) << (b - first);
    return true;
}
static bool fieldTests() {
    FieldLocation f;
    // Synthetic Elan-layout 04f3:4374 descriptor: Contact Count Maximum is feature 0x0a's only field.
    if (!locateTouchFeature(syntheticDigitizer, sizeof(syntheticDigitizer), 0x0d, 0x55, f) ||
        f.matches != 1 || f.reportID != 10 || f.bitOffset != 0 || f.bitSize != 8 || f.reportBytes != 2) return false;
    uint32_t v = 0;
    const uint8_t elan[] = {0x0a, 10};
    if (!extractField(elan, 2, f, v) || v != 10) return false;
    const uint8_t wrongID[] = {0x0b, 10};
    if (extractField(wrongID, 2, f, v) || extractField(elan, 1, f, v) || extractField(elan, 0, f, v)) return false;
    // Synthetic: report 5 = 8-bit field, 4-bit maximum, 4-bit constant pad.
    const uint8_t packed[] = {0x05,0x0d,0x09,0x04,0xa1,0x01,0x85,0x05,0x09,0x56,0x75,0x08,0x95,0x01,0xb1,0x02,
                              0x09,0x55,0x75,0x04,0xb1,0x02,0x75,0x04,0xb1,0x03,0xc0};
    if (!locateTouchFeature(packed, sizeof(packed), 0x0d, 0x55, f) || f.reportID != 5 || f.bitOffset != 8 ||
        f.bitSize != 4 || f.reportBytes != 3) return false;
    const uint8_t packedReport[] = {0x05, 0xaa, 0x37};
    if (!extractField(packedReport, 3, f, v) || v != 7) return false;
    // Outside the touchscreen application collection (here a touch pad, 0x0d:0x05): not found.
    uint8_t pad[sizeof(packed)]; std::memcpy(pad, packed, sizeof(packed)); pad[3] = 0x05;
    if (locateTouchFeature(pad, sizeof(pad), 0x0d, 0x55, f)) return false;
    // Two maxima in the touchscreen: located but ambiguous; truncated or unbalanced: refused.
    const uint8_t twice[] = {0x05,0x0d,0x09,0x04,0xa1,0x01,0x85,0x05,0x09,0x55,0x09,0x55,0x75,0x08,0x95,0x02,0xb1,0x02,0xc0};
    if (!locateTouchFeature(twice, sizeof(twice), 0x0d, 0x55, f) || f.matches != 2) return false;
    if (locateTouchFeature(packed, sizeof(packed) - 1, 0x0d, 0x55, f) || locateTouchFeature(packed, 3, 0x0d, 0x55, f)) return false;
    return !locateTouchFeature(nullptr, 0, 0x0d, 0x55, f);
}
static long numberProperty(IOHIDDeviceRef device, CFStringRef key) {
    long value = -1;
    CFTypeRef ref = IOHIDDeviceGetProperty(device, key);
    if (ref && CFGetTypeID(ref) == CFNumberGetTypeID() && !CFNumberGetValue((CFNumberRef)ref, kCFNumberLongType, &value)) value = -1;
    return value;
}
static int readMaximum(IOHIDDeviceRef device) {
    CFArrayRef elements = IOHIDDeviceCopyMatchingElements(device, nullptr, 0);
    if (!elements) { std::fprintf(stderr, "No HID elements available\n"); return 3; }
    IOHIDElementRef chosen = nullptr;
    unsigned matches = 0;
    const CFIndex count = CFArrayGetCount(elements);
    if (count > 8192) { CFRelease(elements); std::fprintf(stderr, "Element count exceeds probe bound\n"); return 3; }
    for (CFIndex i = 0; i < count; ++i) {
        auto element = (IOHIDElementRef)CFArrayGetValueAtIndex(elements, i);
        if (IOHIDElementGetType(element) == kIOHIDElementTypeFeature &&
            IOHIDElementGetUsagePage(element) == 0x0d && IOHIDElementGetUsage(element) == 0x55 &&
            touchscreenElement(element)) { chosen = element; ++matches; }
    }
    if (matches != 1) {
        std::fprintf(stderr, "Expected one touchscreen Contact Count Maximum feature; found %u\n", matches);
        CFRelease(elements); return 3;
    }
    if (IOHIDElementGetReportCount(chosen) != 1 || IOHIDElementGetReportSize(chosen) == 0 || IOHIDElementGetReportSize(chosen) > 32) {
        std::fprintf(stderr, "Contact maximum is not a supported scalar feature\n");
        CFRelease(elements); return 3;
    }
    // The field's place in its report comes from the device's own report descriptor;
    // it must name the same report and width as the element chosen above.
    CFTypeRef descriptor = IOHIDDeviceGetProperty(device, CFSTR(kIOHIDReportDescriptorKey));
    FieldLocation field;
    if (!descriptor || CFGetTypeID(descriptor) != CFDataGetTypeID() ||
        !locateTouchFeature(CFDataGetBytePtr((CFDataRef)descriptor), size_t(CFDataGetLength((CFDataRef)descriptor)), 0x0d, 0x55, field) ||
        field.matches != 1 || field.reportID != IOHIDElementGetReportID(chosen) || field.bitSize != IOHIDElementGetReportSize(chosen) ||
        field.reportBytes > sizeof(FeatureReport{}.bytes)) {
        std::fprintf(stderr, "Report descriptor does not place one Contact Count Maximum matching the element (matches=%u report=%u bits=%u bytes=%zu)\n",
                     field.matches, field.reportID, field.bitSize, field.reportBytes);
        CFRelease(elements); return 3;
    }
    IOReturn status = IOHIDDeviceOpen(device, kIOHIDOptionsTypeNone); // never seize
    if (status != kIOReturnSuccess) {
        std::fprintf(stderr, "Nonexclusive device open failed: 0x%08x\n", unsigned(status));
        CFRelease(elements); return 4;
    }
    int result = 5;
    // One GET_REPORT(Feature) with a buffer of exactly this report's length, as Linux
    // hid-core sizes a feature read (hid_report_len). Not an element transaction:
    // IOHIDDevice::runElementValues passes the device's largest report (7488 bytes,
    // Elan input 0x36) for every element update. Never a SET_REPORT.
    FeatureReport report;
    report.bytes[0] = uint8_t(field.reportID);
    CFIndex length = CFIndex(field.reportBytes);
    status = IOHIDDeviceGetReport(device, kIOHIDReportTypeFeature, CFIndex(field.reportID), report.bytes, &length);
    if (status == kIOReturnSuccess) {
        uint32_t raw = 0;
        const CFIndex minimum = IOHIDElementGetLogicalMin(chosen), maximum = IOHIDElementGetLogicalMax(chosen);
        // Do not infer a measured maximum from the descriptor's logical max.
        if (length > 0 && size_t(length) <= sizeof(report.bytes) && extractField(report.bytes, size_t(length), field, raw) &&
            validMaximum(CFIndex(raw), minimum, maximum)) {
            uint64_t registryID = 0;
            status = IORegistryEntryGetRegistryEntryID(IOHIDDeviceGetService(device), &registryID);
            if (status == kIOReturnSuccess) {
                std::printf("{\"source\":\"feature_get_report\",\"vendor_id\":1267,\"product_id\":17268,"
                            "\"registry_id\":%llu,\"report_id\":%u,\"report_length\":%ld,\"bit_offset\":%u,\"bit_size\":%u,"
                            "\"element_cookie\":%u,\"hardware_maximum\":%ld,"
                            "\"logical_minimum\":%ld,\"logical_maximum\":%ld,\"software_capacity\":10,"
                            "\"physical_contact_test\":false}\n", static_cast<unsigned long long>(registryID),
                            field.reportID, long(length), field.bitOffset, field.bitSize, unsigned(IOHIDElementGetCookie(chosen)),
                            long(raw), long(minimum), long(maximum));
                result = 0;
            } else std::fprintf(stderr, "Registry identity failed: 0x%08x\n", unsigned(status));
        } else std::fprintf(stderr, "Missing or invalid measured maximum: length=%ld id=%u value=%lu logical=[%ld,%ld]\n",
                            long(length), unsigned(report.bytes[0]), static_cast<unsigned long>(raw), long(minimum), long(maximum));
    } else std::fprintf(stderr, "Read-only feature GET_REPORT 0x%02x failed: 0x%08x\n", field.reportID, unsigned(status));
    IOHIDDeviceClose(device, kIOHIDOptionsTypeNone);
    CFRelease(elements);
    return result;
}
int main(int argc, const char *argv[]) {
    if (argc == 2 && !std::strcmp(argv[1], "--self-test")) {
        if (!validMaximum(10, 0, 255) || !validMaximum(20, 0, 255) ||
            validMaximum(0, 0, 255) || validMaximum(-1, 0, 255) || validMaximum(11, 0, 10) ||
            validMaximum(10, 20, 10) || validMaximum(10, -1, 255) || validMaximum(65536, 0, 65536)) return 1;
        if (!selectionTests() || !fieldTests()) return 1;
        std::fprintf(stderr, "PASS ContactProbe measured-capability validation, I2C touch device selection (touch+pen bridge, touch only, pen bridge only, none, two touch) and Contact Count Maximum placement (Elan feature 0x0a: 2 bytes, bits 0-7; packed, outside the touchscreen, duplicate, truncated); no HID opened or report requested\n");
        return 0;
    }
    if (argc == 2 && !std::strcmp(argv[1], "--request-access"))
        return IOHIDRequestAccess(kIOHIDRequestTypeListenEvent) ? 0 : 2;
    if (argc != 2 || std::strcmp(argv[1], "--read")) {
        std::fprintf(stderr, "usage: bigsurf-contact-probe --read | --self-test | --request-access\n");
        return 64;
    }
    if (IOHIDCheckAccess(kIOHIDRequestTypeListenEvent) != kIOHIDAccessTypeGranted) {
        std::fprintf(stderr, "Input Monitoring permission is not granted. No device opened. Use --request-access only from an attended GUI session.\n");
        return 2;
    }
    IOHIDManagerRef manager = IOHIDManagerCreate(kCFAllocatorDefault, kIOHIDOptionsTypeNone);
    CFMutableDictionaryRef match = CFDictionaryCreateMutable(kCFAllocatorDefault, 2, &kCFTypeDictionaryKeyCallBacks, &kCFTypeDictionaryValueCallBacks);
    int vid = 0x04f3, pid = 0x4374;
    CFNumberRef vendor = CFNumberCreate(kCFAllocatorDefault, kCFNumberIntType, &vid);
    CFNumberRef product = CFNumberCreate(kCFAllocatorDefault, kCFNumberIntType, &pid);
    int result = 3;
    if (manager && match && vendor && product) {
        CFDictionarySetValue(match, CFSTR(kIOHIDVendorIDKey), vendor);
        CFDictionarySetValue(match, CFSTR(kIOHIDProductIDKey), product);
        IOHIDManagerSetDeviceMatching(manager, match);
        // Enumeration does not open every matched device. Require one I2C-transport
        // Elan device (not the pen bridge), then nonexclusively open just that one above.
        CFSetRef devices = IOHIDManagerCopyDevices(manager);
        const CFIndex count = devices ? CFSetGetCount(devices) : 0;
        if (count > 0 && count <= 16) {
            const void *refs[16] = {}; char transports[16][32] = {}; ProbeCandidate candidates[16] = {};
            CFSetGetValues(devices, refs);
            for (CFIndex i = 0; i < count; ++i) {
                auto device = (IOHIDDeviceRef)refs[i];
                CFTypeRef transport = IOHIDDeviceGetProperty(device, CFSTR(kIOHIDTransportKey));
                const bool named = transport && CFGetTypeID(transport) == CFStringGetTypeID() &&
                                   CFStringGetCString((CFStringRef)transport, transports[i], sizeof(transports[i]), kCFStringEncodingUTF8);
                candidates[i] = {numberProperty(device, CFSTR(kIOHIDVendorIDKey)), numberProperty(device, CFSTR(kIOHIDProductIDKey)),
                                 named ? transports[i] : nullptr};
            }
            const long chosen = selectTouchDevice(candidates, long(count));
            if (chosen >= 0) result = readMaximum((IOHIDDeviceRef)refs[chosen]);
            else std::fprintf(stderr, "Expected one I2C Elan 04f3:4374 device among %ld matched, found %s\n", long(count),
                              chosen == kAmbiguousTouchDevice ? "more than one" : "none");
        } else std::fprintf(stderr, "Expected one I2C Elan 04f3:4374 device, %ld matched\n", long(count));
        if (devices) CFRelease(devices);
    } else std::fprintf(stderr, "Unable to allocate HID matching objects\n");
    if (product) CFRelease(product);
    if (vendor) CFRelease(vendor);
    if (match) CFRelease(match);
    if (manager) CFRelease(manager);
    return result;
}
