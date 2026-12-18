// SPDX-License-Identifier: GPL-2.0-or-later
// bigsurf-btusb-libprobe: diagnostic for the bigsurf-btusb synthetic device.
// Repeats, through the legacy IOUSBLib interfaces, the sequence bluetoothd's
// bm3_usb FoundBluetoothInterfaces() performs (25G241 x86_64 0x1000ecc70 and
// 0x1000ed11c) and prints every return code: device open (seize), number of
// configurations, configuration descriptor, SetConfiguration, then for each
// interface open, number of endpoints and pipe properties; for interface 1 it
// walks alternate settings 0..6. Read-only apart from those standard requests.
#include <CoreFoundation/CoreFoundation.h>
#include <IOKit/IOCFPlugIn.h>
#include <IOKit/usb/IOUSBLib.h>
#include <stdio.h>
#include <stdlib.h>

static IOUSBDeviceInterface **open_device(io_service_t s) {
    IOCFPlugInInterface **plug = NULL; SInt32 score = 0;
    kern_return_t kr = IOCreatePlugInInterfaceForService(s, kIOUSBDeviceUserClientTypeID, kIOCFPlugInInterfaceID, &plug, &score);
    printf("device plugin kr=0x%08x\n", kr);
    if (kr || !plug) return NULL;
    IOUSBDeviceInterface **dev = NULL;
    HRESULT hr = (*plug)->QueryInterface(plug, CFUUIDGetUUIDBytes(kIOUSBDeviceInterfaceID), (LPVOID *)&dev);
    (*plug)->Release(plug);
    printf("device QueryInterface hr=0x%08x\n", (unsigned)hr);
    return hr ? NULL : dev;
}

static void interfaces(IOUSBDeviceInterface **dev) {
    IOUSBFindInterfaceRequest req = {kIOUSBFindInterfaceDontCare, kIOUSBFindInterfaceDontCare,
                                     kIOUSBFindInterfaceDontCare, kIOUSBFindInterfaceDontCare};
    io_iterator_t it = 0;
    kern_return_t kr = (*dev)->CreateInterfaceIterator(dev, &req, &it);
    printf("CreateInterfaceIterator kr=0x%08x\n", kr);
    if (kr) return;
    io_service_t s;
    while ((s = IOIteratorNext(it))) {
        IOCFPlugInInterface **plug = NULL; SInt32 score = 0;
        kr = IOCreatePlugInInterfaceForService(s, kIOUSBInterfaceUserClientTypeID, kIOCFPlugInInterfaceID, &plug, &score);
        IOObjectRelease(s);
        if (kr || !plug) { printf("  interface plugin kr=0x%08x\n", kr); continue; }
        IOUSBInterfaceInterface **intf = NULL;
        HRESULT hr = (*plug)->QueryInterface(plug, CFUUIDGetUUIDBytes(kIOUSBInterfaceInterfaceID), (LPVOID *)&intf);
        (*plug)->Release(plug);
        if (hr || !intf) { printf("  interface QueryInterface hr=0x%08x\n", (unsigned)hr); continue; }
        UInt8 number = 0xff, cls = 0, sub = 0, proto = 0;
        (*intf)->GetInterfaceNumber(intf, &number);
        (*intf)->GetInterfaceClass(intf, &cls);
        (*intf)->GetInterfaceSubClass(intf, &sub);
        (*intf)->GetInterfaceProtocol(intf, &proto);
        kr = (*intf)->USBInterfaceOpen(intf);
        printf("  interface %u class %02x/%02x/%02x open kr=0x%08x\n", number, cls, sub, proto, kr);
        if (!kr) {
            for (unsigned alt = 0; alt < (number == 1 ? 7u : 1u); ++alt) {
                if (number == 1) {
                    kr = (*intf)->SetAlternateInterface(intf, (UInt8)alt);
                    printf("    alt %u SetAlternateInterface kr=0x%08x\n", alt, kr);
                    if (kr) break;
                }
                UInt8 eps = 0;
                kr = (*intf)->GetNumEndpoints(intf, &eps);
                printf("    GetNumEndpoints kr=0x%08x n=%u\n", kr, eps);
                for (UInt8 p = 1; !kr && p <= eps; ++p) {
                    UInt8 dir = 0, num = 0, type = 0, interval = 0; UInt16 mps = 0;
                    kern_return_t pr = (*intf)->GetPipeProperties(intf, p, &dir, &num, &type, &mps, &interval);
                    printf("    pipe %u kr=0x%08x dir=%u ep=%u type=%u mps=%u interval=%u\n", p, pr, dir, num, type, mps, interval);
                }
            }
            (*intf)->USBInterfaceClose(intf);
        }
        (*intf)->Release(intf);
    }
    IOObjectRelease(it);
}

int main(void) {
    CFMutableDictionaryRef match = IOServiceMatching(kIOUSBDeviceClassName);
    SInt32 vid = 0x8087, pid = 0x0037;
    CFNumberRef v = CFNumberCreate(NULL, kCFNumberSInt32Type, &vid), p = CFNumberCreate(NULL, kCFNumberSInt32Type, &pid);
    CFDictionarySetValue(match, CFSTR(kUSBVendorID), v);
    CFDictionarySetValue(match, CFSTR(kUSBProductID), p);
    CFRelease(v); CFRelease(p);
    io_service_t s = IOServiceGetMatchingService(kIOMainPortDefault, match);
    if (!s) { printf("no 8087:0037 device\n"); return 1; }
    IOUSBDeviceInterface **dev = open_device(s);
    IOObjectRelease(s);
    if (!dev) return 1;
    UInt32 location = 0;
    printf("GetLocationID kr=0x%08x location=0x%08x\n", (*dev)->GetLocationID(dev, &location), location);
    kern_return_t kr = (*dev)->USBDeviceOpenSeize(dev);
    printf("USBDeviceOpenSeize kr=0x%08x\n", kr);
    if (!kr) {
        UInt8 configs = 0;
        printf("GetNumberOfConfigurations kr=0x%08x n=%u\n", (*dev)->GetNumberOfConfigurations(dev, &configs), configs);
        IOUSBConfigurationDescriptorPtr cd = NULL;
        kr = (*dev)->GetConfigurationDescriptorPtr(dev, 0, &cd);
        printf("GetConfigurationDescriptorPtr kr=0x%08x total=%u value=%u\n", kr, cd ? USBToHostWord(cd->wTotalLength) : 0,
               cd ? cd->bConfigurationValue : 0);
        if (!kr && cd) printf("SetConfiguration kr=0x%08x\n", (*dev)->SetConfiguration(dev, cd->bConfigurationValue));
        interfaces(dev);
        (*dev)->USBDeviceClose(dev);
    }
    (*dev)->Release(dev);
    return 0;
}
