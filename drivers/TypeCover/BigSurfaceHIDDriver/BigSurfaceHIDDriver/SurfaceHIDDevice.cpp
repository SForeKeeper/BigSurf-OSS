//
//  SurfaceHIDDevice.cpp
//  SurfaceHID
//
//  Created by Xavier on 2022/5/20.
//  Copyright © 2022 Xia Shangning. All rights reserved.
//

#include "SurfaceHIDDevice.hpp"
#include "KeyRemapRegistry.hpp"
#include "SurfaceMultitouch/Native/VoodooI2CNativeEngine.hpp"

#define super IOHIDDevice
OSDefineMetaClassAndStructors(SurfaceHIDDevice, IOHIDDevice);

// Pairing is a vendor control endpoint, not a keyboard or pointer. Require
// every top-level application collection to identify the observed vendor page.
// Keep this bounded and independent of IOHID's matching/publication side effects.
static bool pairingDescriptorIdentity(const UInt8* data, size_t length) {
    if (!data || !length) return false;
    UInt32 page = 0, stack[8] {};
    unsigned globals = 0, collections = 0;
    bool application = false;
    for (size_t offset = 0; offset < length;) {
        UInt8 prefix = data[offset++];
        if (prefix == 0xfe) return false;
        unsigned bytes = prefix & 3;
        if (bytes == 3) bytes = 4;
        if (bytes > length - offset) return false;
        UInt32 value = 0;
        for (unsigned i = 0; i < bytes; ++i)
            value |= UInt32(data[offset++]) << (8 * i);
        unsigned type = (prefix >> 2) & 3, tag = prefix >> 4;
        if (type == 1) {
            if (tag == 0) page = value;
            else if (tag == 10) {
                if (globals == 8) return false;
                stack[globals++] = page;
            } else if (tag == 11) {
                if (!globals) return false;
                page = stack[--globals];
            }
        } else if (type == 0 && tag == 10) {
            if (!collections) {
                if (value != 1 || page != 0xfff4) return false;
                application = true;
            }
            if (++collections > 32) return false;
        } else if (type == 0 && tag == 12) {
            if (!collections) return false;
            --collections;
        }
    }
    return application && !collections && !globals;
}

bool SurfaceHIDDevice::attachFailed(const char* stage, IOReturn status) {
    // Read by SurfaceHIDDriver::start and published on the nub.
    attach_failure = stage;
    if (status != kIOReturnSuccess) attach_status = status;
    else if (attach_status == kIOReturnSuccess) attach_status = kIOReturnError;
    return false;
}

bool SurfaceHIDDevice::attach(IOService* provider) {
    if (!super::attach(provider))
        return attachFailed("super-attach");
    
    api = OSDynamicCast(SurfaceHIDDriver, provider);
    if (!api)
        return attachFailed("provider-type");
    // Before IOHIDDevice::start and IOHIDLibUserClient::start read getWorkLoop()
    // (DeviceWorkLoop.hpp: never the platform-wide loop).
    if (!own_loop && !(own_loop = IOWorkLoop::workLoop()))
        return attachFailed("work-loop", kIOReturnNoMemory);
    
    attach_status = api->getHIDDescriptor(device, &descriptor);
    if (attach_status != kIOReturnSuccess) {
        LOG("Failed to get HID descriptor!");
        return attachFailed("hid-descriptor", attach_status);
    }
    if (descriptor.desc_len != sizeof(SurfaceHIDDescriptor)) {
        LOG("Unexpected HID descriptor length: got %u, expected %lu", descriptor.desc_len, sizeof(SurfaceHIDDescriptor));
        return attachFailed("hid-descriptor-length");
    }
    if (descriptor.desc_type != kIOUSBDecriptorTypeHID) {
        LOG("Unexpected HID descriptor type: got %#04x, expected %#04x", descriptor.desc_type, kIOUSBDecriptorTypeHID);
        return attachFailed("hid-descriptor-type");
    }
    if (descriptor.num_descriptors != 1) {
        LOG("Unexpected number of descriptors: got %u, expected 1", descriptor.num_descriptors);
        return attachFailed("hid-descriptor-count");
    }
    if (descriptor.report_desc_type != kIOUSBDecriptorTypeReport) {
        LOG("Unexpected report descriptor type: got %#04x, expected %#04x", descriptor.report_desc_type, kIOUSBDecriptorTypeReport);
        return attachFailed("report-descriptor-type");
    }
    
    attach_status = api->getHIDAttributes(device, &attributes);
    if (attach_status != kIOReturnSuccess) {
        LOG("Failed to get HID attributes!");
        return attachFailed("attributes", attach_status);
    }
    // Linux surface_hid_core.c accepts any 32-byte attribute block; SP8-11
    // Type Cover pen stash uses 045e:09b0 and SP11 Flex pen charger uses
    // 045e:0c8e (refs/sp11-linux/docs/BLUETOOTH.md).
    if (device == SurfacePenstashDevice && (attributes.vendor != 0x045e || (attributes.product != 0x09b0 && attributes.product != 0x0c8e))) return attachFailed("identity");
    if (device == SurfacePairingDevice && (attributes.vendor != 0x045e || attributes.product != 0x0c8f)) return attachFailed("identity");
    if (attributes.length != sizeof(SurfaceHIDAttributes)) {
        LOG("Unexpected attribute length: got %u, expected %lu\n", attributes.length, sizeof(SurfaceHIDAttributes));
        return attachFailed("attributes-length");
    }

    if (!descriptor.report_desc_len || descriptor.report_desc_len > 16384)
        return attachFailed("report-descriptor-length");
    const bool keyboardDevice = device == SurfaceKeyboardDevice || device == SurfaceLegacyKeyboardDevice;
    const size_t capacity = descriptor.report_desc_len + (keyboardDevice ? TypeCover::kAppleFnCollectionBytes : 0);
    report_descriptor = IOBufferMemoryDescriptor::withCapacity(capacity, kIODirectionNone);
    if (!report_descriptor)
        return attachFailed("report-descriptor-alloc", kIOReturnNoMemory);
    report_descriptor->setLength(descriptor.report_desc_len);
    UInt8* bytes = static_cast<UInt8*>(report_descriptor->getBytesNoCopy());
    attach_status = api->getReportDescriptor(device, bytes, descriptor.report_desc_len);
    served_descriptor_length = descriptor.report_desc_len;
    const char* failure = attach_status != kIOReturnSuccess ? "report-descriptor" :
        !input_layout.parse(bytes, descriptor.report_desc_len, device != SurfacePenstashDevice && device != SurfacePairingDevice) ? "report-layout" :
        (device == SurfacePairingDevice && !pairingDescriptorIdentity(bytes, descriptor.report_desc_len)) ? "pairing-identity" : nullptr;
    if (failure) {
        OSSafeReleaseNULL(report_descriptor);
        return attachFailed(failure, attach_status);
    }
    // #628 the identity is the cover's own descriptor.
    hid_identity = TypeCover::makeIdentity(attributes.vendor, attributes.product, attributes.version,
                                           bytes, descriptor.report_desc_len);
    if (keyboardDevice) {
        key_layout_valid = key_layout.parse(bytes, descriptor.report_desc_len);
        // #885 the keyboard serves one more report, Fn (Globe) as macOS reads
        // it; AppleVendorSupported (handleStart) lets the event driver keep it.
        // The input layout takes it too, so releaseInput neutralizes it.
        TypeCover::InputReportLayout served;
        TypeCover::KeyReportLayout keys;
        size_t length = key_layout_valid
            ? TypeCover::appendAppleFnCollection(bytes, descriptor.report_desc_len, bytes, capacity) : 0;
        if (length && served.parse(bytes, length, true) && keys.parse(bytes, length) && keys.appleFn.present) {
            input_layout = served;
            key_layout = keys;
            served_descriptor_length = length;
            report_descriptor->setLength(length);
        }
    }
    attach_failure = nullptr;
    attach_status = kIOReturnSuccess;
    return true;
}

void SurfaceHIDDevice::setParked(bool value) {
    parked = value;
    setProperty("TypeCoverParked", value);
}

IOWorkLoop* SurfaceHIDDevice::getWorkLoop() const {
    return TypeCover::deviceWorkLoop(own_loop, super::getWorkLoop());
}

void SurfaceHIDDevice::free() {
    // IOHIDDevice and its user clients hold their own references to the loop.
    IOWorkLoop* loop = own_loop;
    super::free();
    OSSafeReleaseNULL(loop);
}

void SurfaceHIDDevice::detach(IOService* provider) {
    OSSafeReleaseNULL(report_descriptor);
    api = nullptr;
    super::detach(provider);
}

bool SurfaceHIDDevice::handleStart(IOService *provider) {
    if (!super::handleStart(provider))
        return false;
    
    setName(device_name);
    setProperty("HIDInputReceived", input_received, 64);
    setProperty("HIDInputAccepted", input_accepted, 64);
    
    setProperty("AppleVendorSupported", kOSBooleanTrue);
    setProperty("Built-In", kOSBooleanTrue);
    setProperty("HIDDefaultBehavior", kOSBooleanTrue);
    if (key_layout_valid) {
        // #652: whether this cover declares Fn (Generic Desktop 0x97) and Fn
        // lock (0x98) as inputs; KeyboardFnPresses counts the Fn presses seen.
        setProperty("KeyboardFnDeclared", key_layout.fn.present);
        setProperty("KeyboardFnLockDeclared", key_layout.fnLock.present);
        // #885 the served Fn (Globe) report's ID, 0 when the descriptor has none.
        setProperty("KeyboardAppleFnReportID", key_layout.appleFn.present ? key_layout.appleFn.id : 0, 8);
        setProperty("KeyboardFnPresses", 0ULL, 32);
        setProperty("KeyboardFunctionKeysSeen", 0ULL, 32);
        // The Copilot key's form counters, published from the start.
        TypeCover::publishCopilotReadouts(this, key_remapper.copilot, published_copilot, true);
        // #703: published from the start, so a reading of 0 tells "no release
        // yet" from a driver without the counters.
        setProperty("KeyboardReleases", input_releases, 32);
        setProperty("KeyboardReleasedKeys", released_keys, 32);
        setProperty("KeyboardLastCompletedPressTimeNS", 0ULL, 64);
    }

    return true;
}

IOReturn SurfaceHIDDevice::getReport(IOMemoryDescriptor *report, IOHIDReportType reportType, IOOptionBits options) {
    if (reportType != kIOHIDReportTypeFeature) return kIOReturnUnsupported;
    if (!report || !report->getLength() || report->getLength() > 65535) return kIOReturnBadArgument;
    if (!api || parked) return kIOReturnNotReady;
    UInt8 report_id = options & 0xff;
    UInt16 capacity = static_cast<UInt16>(report->getLength()), actual = 0;
    UInt8 *buffer = new UInt8[capacity];
    if (!buffer) return kIOReturnNoMemory;
    IOReturn status = api->getRawReport(device, report_id, buffer, capacity, &actual);
    if (status == kIOReturnSuccess) {
        if (!actual || actual > capacity || buffer[0] != report_id) status = kIOReturnBadArgument;
        else {
            IOBufferMemoryDescriptor *sized = OSDynamicCast(IOBufferMemoryDescriptor, report);
            // IOHID normally supplies IOBufferMemoryDescriptor, whose length
            // communicates the actual reply. Generic descriptors have no public
            // length setter: preserve those callers and initialize their tail.
            if (!sized && actual < capacity) bzero(buffer + actual, capacity - actual);
            UInt16 copied = sized ? actual : capacity;
            if (report->writeBytes(0, buffer, copied) != copied) status = kIOReturnUnderrun;
            else if (sized) sized->setLength(actual);
        }
    }
    setProperty("FeatureReportID", report_id, 8);
    setProperty("FeatureReportCapacity", capacity, 16);
    setProperty("FeatureReportActual", actual, 16);
    setProperty("FeatureReportStatus", static_cast<UInt32>(status), 32);
    if (status != kIOReturnSuccess && (++feature_failures == 1 || !(feature_failures & (feature_failures - 1))))
        LOG("Feature report id %u capacity %u actual %u status %#x (failures %llu)", report_id, capacity, actual, status, feature_failures);
    delete[] buffer;
    return status;
}

IOReturn SurfaceHIDDevice::setReport(IOMemoryDescriptor *report, IOHIDReportType reportType, IOOptionBits options) {
    if (reportType != kIOHIDReportTypeFeature && reportType != kIOHIDReportTypeOutput) return kIOReturnUnsupported;
    if (!report || !report->getLength() || report->getLength() > 238) return kIOReturnBadArgument;
    if (!api || parked) return kIOReturnNotReady;
    UInt8 report_id = options & 0xff;
    UInt16 length = static_cast<UInt16>(report->getLength());
    UInt8 *buffer = new UInt8[length];
    if (!buffer) return kIOReturnNoMemory;
    IOReturn status = kIOReturnBadArgument;
    if (report->readBytes(0, buffer, length) == length && buffer[0] == report_id)
        status = api->setRawReport(device, report_id, reportType == kIOHIDReportTypeFeature, buffer, length);
    delete[] buffer;
    setProperty("SetReportID", report_id, 8);
    setProperty("SetReportLength", length, 16);
    setProperty("SetReportStatus", static_cast<UInt32>(status), 32);
    // Success means the SAM transport acknowledged this command. It does not
    // establish that firmware applied the feature or completed pairing.
    return status;
}

IOReturn SurfaceHIDDevice::newReportDescriptor(IOMemoryDescriptor **reportDescriptor) const {
    if (!reportDescriptor) return kIOReturnBadArgument;
    *reportDescriptor = nullptr;
    if (!report_descriptor)
        return kIOReturnNotReady;
    *reportDescriptor = IOBufferMemoryDescriptor::withBytes(report_descriptor->getBytesNoCopy(),
                                                          served_descriptor_length, kIODirectionNone);
    return *reportDescriptor ? kIOReturnSuccess : kIOReturnNoMemory;
}

// All input report IDs are neutralized before closing the device. This releases
// keyboard modifiers/buttons even if the last transport packet was a key-down.
void SurfaceHIDDevice::releaseInput(IOBufferMemoryDescriptor* report) {
    if (!report || device == SurfacePairingDevice || device == SurfacePenstashDevice)
        return;
    if (device == SurfaceTouchpadDevice) {
        // Snapshot the wire input before submitting the driver's neutral reports.
        setProperty("TouchpadWireReportsAtClose", input_received, 64);
        setProperty("TouchpadLastWireTimeAtCloseNS", last_wire_input_ns, 64);
    }
    // #703: the keyboard moved off the wire (detach) or closed; the keys
    // the remapper held get their key-up from the neutral reports below.
    if (key_layout_valid) {
        ++input_releases;
        released_keys += key_remapper.heldCount();
        setProperty("KeyboardReleases", input_releases, 32);
        setProperty("KeyboardReleasedKeys", released_keys, 32);
    }
    // Every report is neutralized below the remapper: nothing stays latched.
    key_remapper.reset();
    UInt8* bytes = static_cast<UInt8*>(report->getBytesNoCopy());
    for (unsigned id = 0; id < 256; ++id) {
        size_t length = input_layout.reportBytes(id);
        if (!length)
            continue;
        bzero(bytes, length);
        if (input_layout.numbered)
            bytes[0] = id;
        report->setLength(length);
        handleReport(report, kIOHIDReportTypeInput);
    }
    // A precision touchpad may split a frame across reports. Send an explicit
    // empty native frame too, so cached contacts from any fragment are released.
    IORegistryIterator* iterator = IORegistryIterator::iterateOver(this, gIOServicePlane, kIORegistryIterateRecursively);
    if (iterator) {
        while (IORegistryEntry* entry = iterator->getNextObject()) {
            VoodooI2CNativeEngine* engine = OSDynamicCast(VoodooI2CNativeEngine, entry);
            if (engine)
                engine->releaseContacts();
        }
        iterator->release();
    }
}

void SurfaceHIDDevice::noteInputReceived(const UInt8* buffer, UInt16 length) {
    ++input_received;
    UInt64 now, ns;
    clock_get_uptime(&now);
    absolutetime_to_nanoseconds(now, &ns);
    last_wire_input_ns = ns;
    if (!input_throttle.due(ns, 250000000ULL)) return;
    setProperty("HIDInputReceived", input_received, 64);
    setProperty("HIDInputAccepted", input_accepted, 64);
    setProperty("HIDLastInputReportID", input_layout.numbered && buffer && length ? buffer[0] : 0, 8);
    setProperty("HIDLastInputLength", length, 16);
    setProperty("HIDLastInputTimeNS", ns, 64);
}

void SurfaceHIDDevice::publishKeyReadouts() {
    TypeCover::publishCopilotReadouts(this, key_remapper.copilot, published_copilot);
    if (key_remapper.fnPresses != published_fn_presses) {
        published_fn_presses = key_remapper.fnPresses;
        setProperty("KeyboardFnPresses", published_fn_presses, 32);
    }
    if (key_remapper.fnLockKnown != published_fn_lock_known || key_remapper.fnLocked != published_fn_lock) {
        published_fn_lock_known = key_remapper.fnLockKnown;
        published_fn_lock = key_remapper.fnLocked;
        setProperty("KeyboardFnLock", published_fn_lock);
    }
    // Which top-row usages the cover sends (the KeyFunctionRow table is
    // checked against these); allocates only when a new one appears.
    if (key_remapper.functionKeysSeen != published_function_keys) {
        published_function_keys = key_remapper.functionKeysSeen;
        setProperty("KeyboardFunctionKeysSeen", published_function_keys, 32);
    }
    if (key_remapper.consumerSeenCount != published_consumer_seen) {
        published_consumer_seen = key_remapper.consumerSeenCount;
        OSArray* list = OSArray::withCapacity(published_consumer_seen ? published_consumer_seen : 1);
        for (unsigned i = 0; list && i < published_consumer_seen; ++i) {
            OSNumber* n = OSNumber::withNumber(key_remapper.consumerSeen[i], 16);
            if (n) { list->setObject(n); n->release(); }
        }
        if (list) { setProperty("KeyboardTopRowConsumerUsages", list); list->release(); }
    }
}

bool SurfaceHIDDevice::requestCoverReprobe() {
    return api && !parked && api->requestCoverReprobe();
}

OSString* SurfaceHIDDevice::newTransportString() const {
    return OSString::withCString("Surface Serial Hub");
}

OSString *SurfaceHIDDevice::newManufacturerString() const {
    return OSString::withCString("Microsoft Inc.");
}

OSNumber *SurfaceHIDDevice::newVendorIDNumber() const {
    return OSNumber::withNumber(attributes.vendor, 32);
}

OSNumber *SurfaceHIDDevice::newProductIDNumber() const {
    return OSNumber::withNumber(attributes.product, 32);
}

OSNumber *SurfaceHIDDevice::newLocationIDNumber() const {
    return OSNumber::withNumber(0x1000000, 32);
}

OSNumber *SurfaceHIDDevice::newCountryCodeNumber() const {
    return OSNumber::withNumber(descriptor.country_code, 32);
}

OSNumber *SurfaceHIDDevice::newVersionNumber() const {
    return OSNumber::withNumber(attributes.version, 32);
}

OSString *SurfaceHIDDevice::newProductString() const {
    return OSString::withCString(device_name);
}
