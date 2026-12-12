//
//  VoodooI2CPrecisionTouchpadHIDEventDriver.hpp
//  VoodooI2CHID
//
//  Created by Alexandre on 21/09/2017.
//  Copyright © 2017 Alexandre Daoud. All rights reserved.
//

#ifndef VoodooI2CPrecisionTouchpadHIDEventDriver_hpp
#define VoodooI2CPrecisionTouchpadHIDEventDriver_hpp

#include "VoodooI2CMultitouchHIDEventDriver.hpp"
#include "../TouchpadFeatures.hpp"
#include "../TouchpadRecovery.hpp"
#include "../../../BigSurface/BigSurface/BigSurface/SurfaceSerialHub/EventTrace.hpp"
#include <kern/thread_call.h>
#include <IOKit/IOLocks.h>

#define INPUT_MODE_MOUSE 0x00
#define INPUT_MODE_TOUCHPAD 0x03

/* Implements an HID Event Driver for Precision Touchpad devices as specified by Microsoft's protocol in the following document: https://docs.microsoft.com/en-us/windows-hardware/design/component-guidelines/precision-touchpad-devices
 *
 * The members of this class are responsible for instructing a Precision Touchpad device to enter Touchpad mode.
 */

class EXPORT VoodooI2CPrecisionTouchpadHIDEventDriver : public VoodooI2CMultitouchHIDEventDriver {
    OSDeclareDefaultStructors(VoodooI2CPrecisionTouchpadHIDEventDriver);

 public:
    /* @inherit */
    
    void handleInterruptReport(AbsoluteTime timestamp, IOMemoryDescriptor *report, IOHIDReportType report_type, UInt32 report_id) override;

    /* @inherit */

    bool handleStart(IOService* provider) override;

    /* @inherit */
    IOReturn setPowerState(unsigned long whichState, IOService* whatDevice) override;

    /* Sends a report to the device to instruct it to enter Touchpad mode.
     * Public so a reattached Type Cover's touchpad can be switched again. */
    // reason is a static string published as TouchpadConfigurationReason.
    void enterPrecisionTouchpadMode(const char* reason = "request");
    void cancelConfiguration();
    bool willTerminate(IOService*, IOOptionBits) override;
    void handleStop(IOService*) override;
    void free() override;
    // #372: TouchpadHapticIntensity and TouchpadButtonPressThreshold from aced
    // (admin or console user), written on every configuration pass.
    IOReturn setProperties(OSObject* properties) override;

 protected:
    bool ready = false;
    IOLock* configuration_lock {nullptr};
    thread_call_t configuration_call {nullptr};
    UInt64 generation {0};
    bool stopping {false};
    bool configuration_requested {false};
    TypeCover::TouchpadFeatures features;
    UInt64 last_digitizer_report {0}, last_mode_retry {0}, mode_retries {0};
    bool mode_retried {false};
    bool configuring {false};          // configuration_lock: a request is queued or running
    bool configuration_failed {false}; // configuration_lock: the last one finished unsuccessfully
    UInt64 started_at {0}, configuration_requests {0}, failed_retries {0}, reprobe_requests {0};
    UInt64 ignored_unconfigured {0};
    // configuration_lock: settings to write, -1 leaves the device's own value
    // (Linux writes neither feature; the firmware keeps its default).
    SInt32 requested_intensity {-1}, requested_threshold {-1};
    UInt64 setting_writes {0}, setting_failures {0};
    BigSurfSAM::PublishThrottle ignored_throttle;
    static void configure(thread_call_param_t, thread_call_param_t);
    IOReturn configureReport(unsigned id, UInt64 epoch, SInt32 intensity, SInt32 threshold);
    bool configurationCurrent(UInt64 epoch);
    void drainConfiguration();
};


#endif /* VoodooI2CPrecisionTouchpadHIDEventDriver_hpp */
