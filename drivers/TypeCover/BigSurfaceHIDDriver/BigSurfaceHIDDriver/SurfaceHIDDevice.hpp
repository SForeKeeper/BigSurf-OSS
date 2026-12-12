//
//  SurfaceHIDDevice.hpp
//  SurfaceHID
//
//  Created by Xavier on 2022/5/20.
//  Copyright © 2022 Xia Shangning. All rights reserved.
//

#ifndef SurfaceHIDDevice_hpp
#define SurfaceHIDDevice_hpp

#include <IOKit/hid/IOHIDDevice.h>
#include <IOKit/usb/AppleUSBDefinitions.h>

#include "SurfaceHIDDriver.hpp"
#include "InputReportLayout.hpp"
#include "CoverIdentity.hpp"
#include "KeyRemap.hpp"
#include "DeviceWorkLoop.hpp"
#include "../../BigSurface/BigSurface/BigSurface/SurfaceSerialHub/EventTrace.hpp"

class EXPORT SurfaceHIDDevice : public IOHIDDevice {
    OSDeclareDefaultStructors(SurfaceHIDDevice);
    
    friend class SurfaceHIDDriver;

public:
    bool attach(IOService *provider) override;
    
    void detach(IOService* provider) override;

    // #790, #863: each device's own loop (DeviceWorkLoop.hpp).
    IOWorkLoop* getWorkLoop() const override;

    void free() override;
    
    bool handleStart(IOService *provider) override;

    size_t inputCapacity() const { return input_layout.capacity(); }
    const TypeCover::InputReportLayout& inputLayout() const { return input_layout; }
    // Exact per-device counts of every packet SAM delivered, before validation.
    // Published at most every 250 ms, and immediately after a quiet interval,
    // so a single report after reattach is always visible. Report ID and
    // length only: payloads (keystrokes, coordinates) are never published.
    void noteInputReceived(const UInt8* buffer, UInt16 length);
    void noteInputAccepted() { ++input_accepted; }
    // Forwarded to the SAM hub: terminate and re-create the cover's HID nub.
    bool requestCoverReprobe();
    void releaseInput(IOBufferMemoryDescriptor* report);
    // #628: vendor/product/version and report descriptor read at attach.
    const TypeCover::HIDIdentity& identity() const { return hid_identity; }
    // A parked device belongs to a cover that is not attached: it stays
    // started (never terminated, #288) but gets no input and no SAM I/O.
    void setParked(bool value);
    // #652: a keyboard's input report through the driver's remap table and
    // built-in rewrites (KeyModifierSwap, KeyFunctionRow, KeyCopilotTarget);
    // emit gets each report to deliver. True when a non-modifier key went
    // down. The Copilot chord window uses delivery time. The completed
    // wire press readout uses the producer's uptime from the SAM work loop.
    template<class Emit>
    bool remapInput(const TypeCover::KeyMapping& table, const UInt8* bytes, size_t length,
                    Emit emit, UInt64 ns, UInt64 queued_ns) {
        if (!key_layout_valid) { emit(bytes, length); return false; }
        auto result = key_remapper.processWire(key_layout, table, bytes, length, emit, ns, queued_ns);
        if (result.completedPressNs)
            setProperty("KeyboardLastCompletedPressTimeNS", result.completedPressNs, 64);
        publishKeyReadouts();
        return result.typed;
    }
    // #642: the touchpad's typing quiet time reads the cover keyboard's last
    // non-modifier press, set by SurfaceHIDDriver on its input gate.
    void noteKeyPress(UInt64 ns) { last_key_press_ns = ns; }
    // #883 the Copilot presses under the "action" target since the last call.
    TypeCover::CopilotKeyState& copilotState() { return key_remapper.copilot; }
    UInt64 lastKeyPressNS() const { return last_key_press_ns; }
    
    IOReturn getReport(IOMemoryDescriptor *report, IOHIDReportType reportType, IOOptionBits options) override;
    
    IOReturn setReport(IOMemoryDescriptor * report, IOHIDReportType reportType, IOOptionBits options=0) override;

    IOReturn newReportDescriptor(IOMemoryDescriptor **descriptor) const override;
    
    OSString *newTransportString() const override;
    OSString *newManufacturerString() const override;
    OSNumber *newVendorIDNumber() const override;
    OSNumber *newProductIDNumber() const override;
    OSNumber *newLocationIDNumber() const override;
    OSNumber *newCountryCodeNumber() const override;
    OSNumber *newVersionNumber() const override;
    OSString *newProductString() const override;
    
private:
    // Why attach() failed, for SurfaceHIDStartFailure on the nub.
    const char* attach_failure {nullptr};
    IOReturn attach_status {kIOReturnSuccess};
    bool attachFailed(const char* stage, IOReturn status = kIOReturnSuccess);
    UInt64 input_received {0}, input_accepted {0};
    UInt64 last_wire_input_ns {0};
    BigSurfSAM::PublishThrottle input_throttle;
    UInt64 feature_failures {0};
    SurfaceHIDDriver*       api {nullptr};
    IOWorkLoop*             own_loop {nullptr};
    IOBufferMemoryDescriptor* report_descriptor {nullptr};
    // The served descriptor's length: the cover's own, plus the #885 Fn
    // report on the keyboard (KeyRemap.hpp appendAppleFnCollection).
    size_t served_descriptor_length {0};
    TypeCover::InputReportLayout input_layout;
    TypeCover::HIDIdentity hid_identity;
    volatile bool parked {false};
    SurfaceHIDDescriptor    descriptor;
    SurfaceHIDAttributes    attributes;
    SurfaceHIDDeviceType    device;
    const char*             device_name;
    TypeCover::KeyReportLayout key_layout;
    bool key_layout_valid {false};
    TypeCover::KeyRemapper key_remapper;
    UInt32 published_fn_presses {0};
    UInt32 input_releases {0}, released_keys {0}; // #703 KeyboardReleases, KeyboardReleasedKeys
    bool published_fn_lock_known {false}, published_fn_lock {false};
    UInt32 published_function_keys {0};
    unsigned published_consumer_seen {0};
    TypeCover::CopilotKeyState published_copilot;
    volatile UInt64 last_key_press_ns {0};
    void publishKeyReadouts();
};

#endif /* SurfaceHIDDevice_hpp */
