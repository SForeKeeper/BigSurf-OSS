//
//  SurfaceHIDNub.hpp
//  SurfaceSerialHubDevices
//
//  Created by Xavier on 2022/5/20.
//  Copyright © 2022 Xia Shangning. All rights reserved.
//

#ifndef SurfaceHIDNub_hpp
#define SurfaceHIDNub_hpp

#include "../SurfaceSerialHub/SurfaceSerialHubDriver.hpp"

enum SurfaceHIDDescriptorEntryType : UInt8 {
    SurfaceHIDDescriptorEntry       = 0,
    SurfaceHIDAttributesEntry       = 2,
    SurfaceReportDescriptorEntry    = 1,
};

enum SurfaceHIDDeviceType {
    SurfaceLegacyKeyboardDevice = 0x00,
    SurfaceKeyboardDevice       = 0x01,
    SurfacePenstashDevice       = 0x02,
    SurfaceTouchpadDevice       = 0x03,
    SurfacePairingDevice        = 0x09,
};

struct PACKED SurfaceHIDDescriptorBufferHeader {
    UInt8  entry;
    UInt32 offset;
    UInt32 length;
    UInt8  finished;
    UInt8  data[];
};

struct PACKED SurfaceHIDDescriptor {
    UInt8  desc_len;            /* = 9 */
    UInt8  desc_type;           /* = HID_DT_HID */
    UInt16 hid_version;
    UInt8  country_code;
    UInt8  num_descriptors;     /* = 1 */
    UInt8  report_desc_type;    /* = HID_DT_REPORT */
    UInt16 report_desc_len;
};

struct PACKED SurfaceHIDAttributes {
    UInt32 length;
    UInt16 vendor;
    UInt16 product;
    UInt16 version;
    UInt8  _unknown[22];
};

#define SURFACE_LEGACY_HID_STRING       "SurfaceLegacyHID"
#define SURFACE_LEGACY_FEAT_REPORT_SIZE 7

#define SURFACE_HID_DESC_HEADER_SIZE sizeof(SurfaceHIDDescriptorBufferHeader)

// Sent to the HID driver before the nub resumes delivery after a reattach.
#define kSurfaceHIDMessageInputOpen iokit_vendor_specific_msg(0x5350)
// Sent after an input close made off the SAM work loop: the HID driver finishes
// the close it queued (it delivers SAM events from its own work loop).
#define kSurfaceHIDMessageInputDrain iokit_vendor_specific_msg(0x5351)

class EXPORT SurfaceHIDNub : public SurfaceSerialHubClient {
    OSDeclareDefaultStructors(SurfaceHIDNub)

public:
    typedef void (*EventHandler)(OSObject *owner, SurfaceHIDNub *sender, SurfaceHIDDeviceType device, UInt8 *buffer, UInt16 len);
    
    bool attach(IOService* provider) override;
    
    void detach(IOService* provider) override;
    
    bool start(IOService* provider) override;
    
    void stop(IOService* provider) override;
    
    IOReturn setPowerState(unsigned long whichState, IOService *device) override;
    
    IOReturn registerHIDEvent(OSObject* owner, EventHandler _handler);
    
    void unregisterHIDEvent(OSObject* owner);
    // Zero-length callbacks release held keys/contacts before teardown.
    void notifyInputClosed();
    // Reverses notifyInputClosed when the same cover is attached again.
    void notifyInputOpened();
    // Linux ssam_device_mark_hot_removed: descriptor and report requests of
    // this (terminating) nub fail with kIOReturnNoDevice instead of retrying
    // against a cover that is gone or has been reset.
    void markHotRemoved() { hot_removed = true; }
    bool isHotRemoved() const { return hot_removed; }
    // Ask the SAM hub to terminate and re-create this nub (rate-limited there).
    bool requestCoverReprobe();
    // #635: the same pass without the mouse-mode limiter, for the driver's
    // bounded touchpad boot retry. The hub keeps the started children, closes
    // input, waits 250 ms, re-queries the cover, restores the event
    // registrations and reopens input: the reattach path as the driver sees it.
    bool requestTouchpadRetry();
    // The last descriptor read ended on the Flex's empty slice (#635).
    bool lastDescriptorEmptySlice() const { return last_reply.empty_slice; }
    // SurfaceHIDDriver reports its probe/start outcome here, so a nub without
    // children shows why (SurfaceHIDStartFailure/Status/Detail). stage nullptr
    // means started; "starting" marks an attempt in progress.
    void noteDriverStart(const char *stage, IOReturn status, const char *detail);
    void noteDriverStopped();
    // The hub's start watchdog: a published nub whose driver never started.
    bool driverStarted() const { return driver_started; }
    // Start/removal handshake (BigSurfSAM::StartRemovalGate). The driver
    // brackets start, including its rollback; false: create no children.
    bool beginDriverStart() { return start_gate.beginStart(); }
    void endDriverStart();
    // Hub: false while a start can still attach or detach children.
    bool beginRemoval() { return start_gate.beginRemoval(); }
    bool driverStarting() const { return start_gate.starting(); }

    void eventReceived(UInt8 tc, UInt8 tid, UInt8 iid, UInt8 cid, UInt8 *data_buffer, UInt16 length) override;
    
    IOReturn getHIDDescriptor(SurfaceHIDDeviceType device, SurfaceHIDDescriptor *desc);
    
    IOReturn getHIDAttributes(SurfaceHIDDeviceType device, SurfaceHIDAttributes *attr);
    
    IOReturn getReportDescriptor(SurfaceHIDDeviceType device, UInt8 *buffer, UInt16 len);
    
    IOReturn getHIDRawReport(SurfaceHIDDeviceType device, UInt8 report_id, UInt8 *buffer, UInt16 len, UInt16 *actual);
    
    IOReturn setHIDRawReport(SurfaceHIDDeviceType device, UInt8 report_id, bool feature, UInt8 *buffer, UInt16 len);
    
private:
    struct Registration { SurfaceHIDNub *nub; OSObject *owner; EventHandler handler; };
    static IOReturn registerGated(OSObject *, void *argument, void *, void *, void *);
    static IOReturn unregisterGated(OSObject *, void *argument, void *, void *, void *);
    static IOReturn closeGated(OSObject *, void *argument, void *, void *, void *);
    static IOReturn openGated(OSObject *, void *argument, void *, void *, void *);
    IOReturn registerInternal(OSObject *owner, EventHandler handler);
    void unregisterInternal(OSObject *owner);
    SurfaceSerialHubDriver* ssh {nullptr};
    OSObject*               target {nullptr};
    EventHandler            handler {nullptr};
    bool input_closed {true};
    volatile bool hot_removed {false};
    volatile bool driver_started {false};
    UInt32 driver_start_attempts {0};
    BigSurfSAM::StartRemovalGate start_gate;

    bool    legacy {true};
    bool penstash_registered {false};
    bool pairing_registered {false};
    bool touchpad_registered {false};
    // The last descriptor reply as received, for SurfaceHIDLastDescriptorFailure.
    struct DescriptorReply {
        IOReturn status; UInt32 received, asked_offset, offset, length; UInt8 entry, end;
        const char *check;
        bool empty_slice;
    } last_reply {};

    IOReturn getDescriptorData(SurfaceHIDDeviceType device, SurfaceHIDDescriptorEntryType entry, UInt8 *buffer, UInt16 buffer_len);
    
    IOReturn getLegacyData(SurfaceHIDDeviceType device, SurfaceHIDDescriptorEntryType entry, UInt8 *buffer, UInt16 buffer_len);
    IOReturn getData(SurfaceHIDDeviceType device, SurfaceHIDDescriptorEntryType entry, UInt8 *buffer, UInt16 buffer_len);
};

#endif /* SurfaceHIDNub_hpp */
