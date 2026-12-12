//
//  VoodooI2CMultitouchHIDEventDriver.hpp
//  VoodooI2CHID
//
//  Created by Alexandre on 13/09/2017.
//  Copyright © 2017 Alexandre Daoud. All rights reserved.
//

#ifndef VoodooI2CMultitouchHIDEventDriver_hpp
#define VoodooI2CMultitouchHIDEventDriver_hpp

// hack to prevent IOHIDEventDriver from loading when
// we include IOHIDEventService
#define _IOKIT_HID_IOHIDEVENTDRIVER_H

#include <IOKit/hid/IOHIDEventService.h>
#include <IOKit/hid/IOHIDPrivateKeys.h>
#include <IOKit/hid/IOHIDDevice.h>

#include "VoodooI2CHIDTransducerWrapper.hpp"

#include "../SurfaceMultitouch/VoodooI2CDigitiserStylus.hpp"
#include "../SurfaceMultitouch/VoodooI2CMultitouchInterface.hpp"
#include "../SurfaceMultitouch/MultitouchHelpers.hpp"

#include "../../../VoodooSerial/VoodooSerial/helpers.hpp"
#include "../TouchReadout.hpp"
#include "../TouchGestureCounts.hpp"
#include "../TouchLive.hpp"
#include "../TouchContact.hpp"

#define kHIDUsage_Dig_Confidence kHIDUsage_Dig_TouchValid

#define kHIDUsage_LengthUnitCentimeter  0x11
#define kHIDUsage_LengthUnitInch        0x13

/* Implements an HID Event Driver for HID devices that expose a digitiser usage page.
 *
 * The members of this class are responsible for parsing, processing and interpreting digitiser-related HID objects.
 */

class EXPORT VoodooI2CMultitouchHIDEventDriver : public IOHIDEventService {
  OSDeclareDefaultStructors(VoodooI2CMultitouchHIDEventDriver);

 public:
    struct {
        OSArray*           fingers = NULL;
        OSArray*           styluses = NULL;
        
        OSArray*           wrappers = NULL;
        OSArray*           transducers = NULL;
        
        // report level elements
        
        IOHIDElement*      contact_count = NULL;
        IOHIDElement*      input_mode = NULL;
        IOHIDElement*      global_force = NULL;
        IOHIDElement*      scan_time = NULL;
        IOHIDElement*      primaryButton = NULL;
        IOHIDElement*      secondaryButton = NULL;
        
        // collection level elements
        
        IOHIDElement*      contact_count_maximum = NULL;
    
        
        UInt8              current_contact_count = 1;
        UInt8              report_count = 1;
        UInt8              current_report = 1;
        UInt32             frame_scan_time = 0;
        bool               frame_has_scan_time = false;
        UInt32             prev_frame_scan_time = 0;
        bool               has_prev_frame_scan_time = false;
        SInt32             frame_global_force = 0;
        bool               frame_has_global_force = false;
    } digitiser;
    
    /* Calibrates an HID element
     * @element The element to be calibrated
     * @removalPercentage The percentage by which the element is calibrated
     */

    void calibrateJustifiedPreferredStateElement(IOHIDElement * element, SInt32 removalPercentage);

    /* Notification that a provider will be terminated, sent after recursing up the stack, in leaf-to-root order.
     * @provider The terminated provider of this object.
     *
     * @return *true*
     */

    bool willTerminate(IOService* provider, IOOptionBits options) override;

    /*Gets the latest value of an element by issuing a getReport request to the
     * device. Necessary due to changes between 10.11 and 10.12.
     * @element The element whose vaue is to be updated
     *
     * @return The new value of the element
     */
    
    UInt32 getElementValue(IOHIDElement* element);
    
    const char* getProductName();

    /* Called during the interrupt routine to interate over transducers
     * @timestamp The timestamp of the interrupt report
     * @report_id The report ID of the interrupt report
     */

    void handleDigitizerReport(AbsoluteTime timestamp, UInt32 report_id);

    /* Called during the interrupt routine to set transducer values
     * @transducer The transducer to be updated
     * @timestamp The timestamp of the interrupt report
     * @report_id The report ID of the interrupt report
     */

    void handleDigitizerTransducerReport(VoodooI2CDigitiserTransducer* transducer, AbsoluteTime timestamp, UInt32 report_id);

    /* Called during the interrupt routine to handle an interrupt report
     * @timestamp The timestamp of the interrupt report
     * @report A buffer containing the report data
     * @report_type The type of HID report
     * @report_id The report ID of the interrupt report
     */

    virtual void handleInterruptReport(AbsoluteTime timestamp, IOMemoryDescriptor* report, IOHIDReportType report_type, UInt32 report_id);

    /* Called during the start routine to set up the HID Event Driver
     * @provider The <IOHIDInterface> object which we have matched against.
     *
     * This function is reponsible for opening a client connection with the <IOHIDInterface> provider and for publishing
     * a multitouch interface into the IOService plane.
     *
     * @return *true* on successful start, *false* otherwise
     */

    bool handleStart(IOService* provider) override;

    /* Parses physical max HID element.
     * @element The element to parse.
     *
     * This function factors reported dimensions with units and exponent.
     *
     * @return Physical max dimension in 0.01 mm units.
     */

    static UInt32 parseElementPhysicalMax(IOHIDElement* element);

    /* Parses a digitiser usage page element
     * @element The element to parse
     *
     * This function is reponsible for examining the child elements of a digitser elements to determine the
     * capabilities of the digitiser.
     *
     * @return *kIOReturnSuccess* on successful parse, *kIOReturnNotFound* if the digitizer element is not supported
     */

    IOReturn parseDigitizerElement(IOHIDElement* element);

    /* Parses a digitiser transducer element
     * @element The element to parse
     * @parent The parent digitiser
     *
     * This function is reponsible for examining the transducers of a digitiser to determine the capabilities of the transducer.
     *
     * @return *kIOReturnSuccess* on successful parse, *kIOReturnDeviceError*, *kIOReturnError* or *kIOReturnNoDevice* if the transducer element is not supported
     */

    IOReturn parseDigitizerTransducerElement(IOHIDElement* element, IOHIDElement* parent);


    /* Parses all matched elements
     *
     * @return *kIOReturnSuccess* on successful parse, *kIOReturnNotFound* if the matched elements are not supported, *kIOReturnError* otherwise
     */

    virtual IOReturn parseElements();

    /* Postprocessing of digitizer elements
     *
     * This function is mostly copied from Apple's own HID Event Driver code. It is responsible for cleaning up malformed report descriptors as well as setting some miscellaneous properties.
     */

    void processDigitizerElements();

    /* Publishes a <VoodooI2CMultitouchInterface> into the IOService plane
     *
     * @return *kIOReturnSuccess* on successful publish, *kIOReturnError* otherwise.
     */

    IOReturn publishMultitouchInterface();

    /* Sets a button state to the given value
     * @state The button state to be set
     * @bit The bit in which to write the value
     * @value The value to be written
     * @timestamp The timestamp pertaining to the value
     */

    static inline void setButtonState(DigitiserTransducerButtonState* state, UInt32 bit, UInt32 value, AbsoluteTime timestamp);

    /* Publishes some miscellaneous properties to the IOService plane
     */

    void setDigitizerProperties();

    /* Called by the OS in order to notify the driver that the device should change power state
     * @whichState The power state the device is expected to enter represented by either
     *  *kIOPMPowerOn* or *kIOPMPowerOff*
     * @whatDevice The power management policy maker
     *
     * This function exists to be overriden by inherited classes should they need it.
     *
     * @return *kIOPMAckImplied* on succesful state change, *kIOReturnError* otherwise
     */

    IOReturn setPowerState(unsigned long whichState, IOService* whatDevice) override;

    /* Called during the stop routine to terminate the HID Event Driver
     * @provider The <IOHIDInterface> object which we have matched against.
     *
     * This function is reponsible for releasing the resources allocated in <start>
     */

    void handleStop(IOService* provider) override;

    /* Implemented to set a certain property
     * @provider The <IOHIDInterface> object which we have matched against.
     */

    bool start(IOService* provider) override;
    
    /*
     * Used to pass user preferences from user mode to the driver
     * @properties OSDictionary of configured properties
     *
     * @return kIOReturnSuccess if the properties are received successfully, otherwise kIOUnsupported
     */
    IOReturn setProperties(OSObject * properties) override;

 protected:
    const char* name;
    bool awake = true;
    IOHIDInterface* hid_interface;
    IOHIDDevice* hid_device;
    VoodooI2CMultitouchInterface* multitouch_interface;
    bool should_have_interface = true;

    virtual void forwardReport(VoodooI2CMultitouchEvent event, AbsoluteTime timestamp);
    // #403/#603: every input report the touchpad's interface delivers, by
    // report ID, before any filtering (the precision driver calls it).
    void noteInputReport(UInt32 report_id);

 private:
    bool diagnostics_enabled = false;
    UInt64 frames_forwarded = 0;
    // Gesture readout: frames per contact count (1, 2, 3, 4, 5+), the
    // largest count seen, and the previous frame's count.
    UInt64 frames_by_contacts[5] = {};
    UInt8 max_contact_count = 0;
    UInt8 previous_contact_count = 0;
    void publishFramesByContacts();

    // Stall readout (#403/#603): contacts macOS sees as lifted, report gaps
    // by our clock while a contact is down, and the delivered timestamps.
    // Counters are published with the frame counts; the ring of the last
    // stall-shaped events at most once a second.
    enum StallKind : UInt8 { kStallInvalid, kStallZeroValid, kStallGap, kStallTimestampBack };
    struct StallEvent {
        UInt64 uptime_ms;
        UInt8 kind;
        UInt8 contacts;
        UInt16 bits;    // tip0 * 1000 + valid0 * 100 + tip1 * 10 + valid1
        UInt64 value_ms;
    };
    static constexpr UInt32 kStallRingSize = 16;
    StallEvent stall_ring[kStallRingSize] = {};
    UInt32 stall_ring_next = 0;
    UInt32 stall_ring_count = 0;
    bool stall_ring_dirty = false;
    UInt64 stall_ring_written_ms = 0;
    UInt64 frames_invalid_contact = 0;
    UInt64 frames_zero_valid = 0;
    UInt64 frames_palm_contact = 0;
    UInt64 report_gaps_over[4] = {};   // 50, 100, 250, 1000 ms
    UInt64 max_report_gap_ms = 0;
    UInt64 timestamp_backwards = 0;
    UInt64 timestamp_ahead = 0;
    UInt64 timestamp_max_lag_ms = 0;
    UInt64 timestamp_min_lag_ms = ~0ULL;
    UInt64 previous_report_uptime = 0;
    UInt64 previous_report_timestamp = 0;
    bool previous_frame_invalid = false;
    bool previous_frame_zero_valid = false;
    void recordStallEvent(UInt64 now_ms, UInt8 kind, UInt8 contacts, UInt16 bits, UInt64 value_ms);
    void publishStallCounters();
    void publishStallRing(UInt64 now_ms);

    // #403/#603 new-contact and silence readout (TouchReadout.hpp), reports
    // per report ID and touch reports that did not complete a frame.
    TypeCover::TouchReadout touch_readout;
    // #372/#403: touches by contact count, clicks and gestures, always on.
    TypeCover::TouchGestureCounts gesture_counts;
    UInt64 touch_ring_written_ms = 0;
    bool touch_ring_dirty = false;
    UInt64 reports_without_frame = 0;
    static constexpr UInt32 kReportIDSlots = 8;
    UInt32 report_ids[kReportIDSlots] = {};
    UInt64 report_id_counts[kReportIDSlots] = {};
    UInt32 report_id_used = 0;
    UInt64 report_ids_written_ms = 0;
    bool report_ids_dirty = false;
    void publishTouchRing(const char* key, bool silences);
    void publishTouchCounters();
    void publishGestureCounts();
    // #403 live readout: MultitouchLive, gated by TouchLive.hpp.
    TypeCover::TouchLiveGate live_gate;
    TypeCover::TouchLiveRing live_ring;
    // #403: MT2 frame time from the pad's Scan Time (TouchContact.hpp) and
    // MultitouchLive [52..54]: frames handed on under 1 ms after the previous
    // one, and the delivered and arrival us from a touch-down to the next frame.
    TypeCover::TouchFrameClock frame_clock;
    UInt64 previous_frame_time = 0;
    UInt64 previous_frame_arrival = 0;
    UInt64 frames_under_1ms = 0;
    UInt64 down_next_us = 0;
    UInt64 down_next_arrival_us = 0;
    bool previous_touching = false;
    bool after_down = false;
    void publishLive(const VoodooI2CMultitouchEvent& event, UInt32 first, UInt64 now_ms);
    SInt32 absolute_axis_removal_percentage = 15;
    
    bool ignore_all;
    bool ignore_mouse = false;

    UInt64 max_after_typing = 500000000;
    UInt32 force_click_threshold = 20;
    UInt64 key_time = 0;
    // The last complete frame had a contact: typing quiet time never cuts a touch short.
    bool touch_active = false;
    
    IOWorkLoop* work_loop;
    IOCommandGate* command_gate;
    
    OSSet* attached_hid_pointer_devices;
    
    IONotifier* usb_hid_publish_notify;     // Notification when an USB mouse HID device is connected
    IONotifier* usb_hid_terminate_notify; // Notification when an USB mouse HID device is disconnected
    
    IONotifier* bluetooth_hid_publish_notify; // Notification when a bluetooth HID device is connected
    IONotifier* bluetooth_hid_terminate_notify; // Notification when a bluetooth HID device is disconnected

    /*
     * Register for notifications of attached HID pointer devices (both USB and bluetooth)
     */
    void registerHIDPointerNotifications();
    
    /*
     * Unregister for notifications of attached HID pointer devices (both USB and bluetooth)
     */
    void unregisterHIDPointerNotifications();
    
    /*
     * IOServiceMatchingNotificationHandler (gated) to receive notification of addMatchingNotification registrations
     * @newService IOService object matching the criteria for the addMatchingNotification registration
     * @notifier IONotifier object for the notification registration
     */
    void notificationHIDAttachedHandlerGated(IOService * newService, IONotifier * notifier);
    
    /*
     * IOServiceMatchingNotificationHandler to receive notification of addMatchingNotification registrations
     * @refCon reference set when registering
     * @newService IOService object matching the criteria for the addMatchingNotification registration
     * @notifier IONotifier object for the notification registration
     */
    bool notificationHIDAttachedHandler(void * refCon, IOService * newService, IONotifier * notifier);
};

#endif /* VoodooI2CMultitouchHIDEventDriver_hpp */
