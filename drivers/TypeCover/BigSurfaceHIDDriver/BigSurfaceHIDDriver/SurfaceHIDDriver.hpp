//
//  SurfaceHIDDriver.hpp
//  SurfaceHID
//
//  Created by Xavier on 2022/5/16.
//  Copyright © 2022 Xia Shangning. All rights reserved.
//

#ifndef SurfaceHIDDriver_hpp
#define SurfaceHIDDriver_hpp

#include "../../BigSurface/BigSurface/BigSurface/SurfaceSerialHubDevices/SurfaceHIDNub.hpp"
#include <IOKit/IOCommandGate.h>
#include "InputSession.hpp"
#include "InputQueue.hpp"
#include <IOKit/IOInterruptEventSource.h>
#include <IOKit/IOLocks.h>
#include "CoverIdentity.hpp"
#include "TouchpadBootRetry.hpp"
#include <IOKit/IOTimerEventSource.h>
#include "KeyRemap.hpp"
#include <IOKit/IOUserClient.h>

// Writers of the cover's runtime settings (#642, #652): an administrator (aced
// runs as root) or the console user. "console" is kIOClientPrivilegeConsoleUser
// from xnu's private IOKitKeysPrivate.h, which clientHasPrivilege accepts.
static inline bool coverSettingWriter() {
    return IOUserClient::clientHasPrivilege(current_task(), kIOClientPrivilegeAdministrator) == kIOReturnSuccess ||
           IOUserClient::clientHasPrivilege(current_task(), "console") == kIOReturnSuccess;
}

class SurfaceHIDDevice;

class EXPORT SurfaceHIDDriver : public IOService {
	OSDeclareDefaultStructors(SurfaceHIDDriver)

public:
	IOService *probe(IOService *provider, SInt32 *score) override;
	
	bool start(IOService *provider) override;
	
	void stop(IOService *provider) override;

    IOReturn message(UInt32 type, IOService *provider, void *argument = nullptr) override;

    IOReturn getHIDDescriptor(SurfaceHIDDeviceType device, SurfaceHIDDescriptor *desc);
    
    IOReturn getHIDAttributes(SurfaceHIDDeviceType device, SurfaceHIDAttributes *attr);
    
    IOReturn getReportDescriptor(SurfaceHIDDeviceType device, UInt8 *buffer, UInt16 len);
    
    IOReturn getRawReport(SurfaceHIDDeviceType device, UInt8 report_id, UInt8 *buffer, UInt16 len, UInt16 *actual);
    
    IOReturn setRawReport(SurfaceHIDDeviceType device, UInt8 report_id, bool feature, UInt8 *buffer, UInt16 len);

    bool requestCoverReprobe();

    // #652: KeyRemap, the remap table for every cover keyboard this driver
    // builds (active and parked sets alike), from an administrator or the
    // console user; published back as KeyRemap and KeyRemapCount.
    // KeyModifierSwap (OSBoolean) and KeyFunctionRow (OSString "special" or
    // "standard") and KeyCopilotTarget (OSString, a kCopilotTargets name),
    // each alone in the dictionary, set the built-in rewrites (KeyRemap.hpp
    // KeyOptions) for the same keyboards; published back.
    IOReturn setProperties(OSObject *properties) override;
    
private:
    TypeCover::RemapTable remap_table;
    TypeCover::KeyOptions key_options;
    static IOReturn setRemapGated(OSObject* owner, void* table, void*, void*, void*);
    static IOReturn setKeyOptionsGated(OSObject* owner, void* options, void*, void*, void*);
    IOReturn setKeyOption(OSDictionary* dictionary);
    void publishRemap();
    SurfaceHIDNub*          nub {nullptr};
    IOWorkLoop*             work_loop {nullptr};
    IOCommandGate*         input_gate {nullptr};
    // SAM events are copied here and delivered from work_loop (InputQueue.hpp).
    typedef TypeCover::InputQueue<64, 256> InputReports; // a longer report is counted and dropped (push)
    InputReports*            input_queue {nullptr};
    InputReports::Entry*     input_scratch {nullptr};
    IOLock*                  input_lock {nullptr};
    IOInterruptEventSource*  input_source {nullptr};
    UInt64 published_dropped {0};
    // Stall readouts (work_loop): SAM hand-off to the end of delivery, and
    // the handleReport call alone, which waits for the device's work loop gate.
    BigSurfUART::DelayStat input_delay, report_call;
    void inputSignalled(IOInterruptEventSource* sender, int count);
    void drainQueuedInput();
    static IOReturn drainGated(OSObject* owner, void*, void*, void*, void*);
    SurfaceHIDDevice*       keyboard {nullptr};
    SurfaceHIDDevice*       touchpad {nullptr};
    SurfaceHIDDevice*       penstash {nullptr};
    bool penstash_started {false};
    IOBufferMemoryDescriptor* pen_report {nullptr};
    void cleanupPenstash();
    SurfaceHIDDevice* pairing {nullptr};
    bool pairing_started {false};
    IOBufferMemoryDescriptor* pairing_report {nullptr};
    void cleanupPairing();
    // Linux binds each SSAM HID device separately: a touchpad that fails
    // leaves the keyboard up. Builds into locals; publishTouchpad swaps them in.
    bool attachTouchpad(SurfaceHIDDevice*& device, IOBufferMemoryDescriptor*& report);
    static IOReturn publishTouchpad(OSObject*, void* device, void* report, void*, void*);
    void cleanupTouchpad();
    // #635: bounded retry of a touchpad the Flex refused with an empty slice
    // (TouchpadBootRetry.hpp). State lives on work_loop; the timer asks the hub
    // for its reattach pass, whose reopen attaches the touchpad again.
    IOTimerEventSource* touchpad_retry_timer {nullptr};
    TypeCover::TouchpadBootRetry touchpad_boot_retry;
    void noteTouchpadAttempt(bool published);
    static IOReturn noteTouchpadAttemptGated(OSObject*, void* published, void* empty, void*, void*);
    void touchpadRetryFired(IOTimerEventSource* sender);
    
    UInt64 invalid_report_ids {0}, invalid_report_lengths {0}, handler_failures {0};
    bool    legacy {false};
    TypeCover::InputSession input_session;
    bool keyboard_started {false};
    bool touchpad_started {false};
    UInt32 touchpad_attempts {0};
    
    IOBufferMemoryDescriptor* kbd_report {nullptr};
    IOBufferMemoryDescriptor* tpd_report {nullptr};

    // #628: a reopen compares the attached cover with the kept devices. Another
    // cover gets devices built from its own descriptors; the previous cover's
    // set is parked, not terminated (#288), and comes back if it reattaches.
    struct CoverDevices {
        SurfaceHIDDevice* keyboard {nullptr};
        IOBufferMemoryDescriptor* kbd_report {nullptr};
        bool keyboard_started {false};
        SurfaceHIDDevice* touchpad {nullptr};
        IOBufferMemoryDescriptor* tpd_report {nullptr};
        bool touchpad_started {false};
    };
    TypeCover::ParkedCovers<CoverDevices, 2> parked_covers;
    UInt32 identity_checks {0}, identity_rebuilds {0}, identity_reuses {0};
    UInt32 identity_unknown {0}, identity_failures {0}, identity_refusals {0};
    static TypeCover::CoverIdentity identityOf(const CoverDevices& set);
    CoverDevices activeCover() const;
    void installCover(const CoverDevices& set);
    TypeCover::HIDIdentity readIdentity(SurfaceHIDDeviceType device);
    bool createKeyboard(const TypeCover::HIDIdentity& expected, CoverDevices& fresh);
    void reconcileCoverIdentity();
    // index: reuse that parked set; otherwise park the active set for fresh.
    static IOReturn swapCoverGated(OSObject* owner, void* index, void* fresh, void*, void*);
    void releaseCover(CoverDevices& set);
    void publishIdentity(const char* result);
    
    void eventReceived(SurfaceHIDNub *sender, SurfaceHIDDeviceType device, UInt8 *buffer, UInt16 len);
    
    // The HID work loop drains the SAM queue in order. Its scratch entry owns
    // buffer until this call returns; queued_ns is the producer's uptime.
    IOReturn deliverInput(SurfaceHIDDeviceType* device, UInt8* buffer, UInt16* length, UInt64 queued_ns);

    IOReturn closeInput();

    IOReturn openInput();
    
    void releaseResources();
};

#endif /* SurfaceHIDDriver_hpp */
