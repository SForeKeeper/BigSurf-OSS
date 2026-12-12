//
//  VoodooI2CMultitouchHIDEventDriver.cpp
//  VoodooI2CHID
//
//  Created by Alexandre on 13/09/2017.
//  Copyright © 2017 Alexandre Daoud. All rights reserved.
//

#include "VoodooI2CMultitouchHIDEventDriver.hpp"
#include "../TrackpadDimensions.hpp"
#include "../InputReportLayout.hpp"
#include "../TypingQuiet.hpp"
#include "../TouchContact.hpp"

static_assert(kHIDUsage_Dig_TouchValid == TypeCover::TouchContactValidity::Confidence, "HID Confidence usage");
static_assert(kHIDUsage_Dig_DataValid == TypeCover::TouchContactValidity::DataValid, "HID DataValid usage");
static_assert(kHIDUsage_Dig_Quality == TypeCover::TouchContactValidity::Quality, "HID Quality usage");
#include "../SurfaceHIDDevice.hpp"
#include <IOKit/hid/IOHIDInterface.h>
#include <IOKit/usb/USBSpec.h>
#include <IOKit/bluetooth/BluetoothAssignedNumbers.h>
#include <IOKit/IOLib.h>
#include <pexpert/pexpert.h>

#define super IOHIDEventService
OSDefineMetaClassAndStructors(VoodooI2CMultitouchHIDEventDriver, IOHIDEventService);

AbsoluteTime last_multi_touch_event = 0;

static int scientific_pow(UInt32 significand, UInt32 base, SInt32 exponent) {
    UInt32 ret = significand;
    while (exponent > 0) {
        ret *= base;
        exponent--;
    }

    while (exponent < 0) {
        ret /= base;
        exponent++;
    }

    return ret;
}

void VoodooI2CMultitouchHIDEventDriver::calibrateJustifiedPreferredStateElement(IOHIDElement* element, SInt32 removal_percentage) {
    UInt32 sat_min   = element->getLogicalMin();
    UInt32 sat_max   = element->getLogicalMax();
    UInt32 diff     = ((sat_max - sat_min) * removal_percentage) / 200;
    sat_min          += diff;
    sat_max          -= diff;
    
    element->setCalibration(0, 1, sat_min, sat_max);
}

bool VoodooI2CMultitouchHIDEventDriver::willTerminate(IOService* provider, IOOptionBits options) {
    if (hid_interface->isOpen(this))
        hid_interface->close(this);

    return super::willTerminate(provider, options);
}

static UInt64 absToMs(UInt64 abs) {
    UInt64 ns;
    absolutetime_to_nanoseconds(abs, &ns);
    return ns / 1000000;
}

void VoodooI2CMultitouchHIDEventDriver::recordStallEvent(UInt64 now_ms, UInt8 kind, UInt8 contacts, UInt16 bits, UInt64 value_ms) {
    stall_ring[stall_ring_next] = {now_ms, kind, contacts, bits, value_ms};
    stall_ring_next = (stall_ring_next + 1) % kStallRingSize;
    if (stall_ring_count < kStallRingSize)
        ++stall_ring_count;
    stall_ring_dirty = true;
}

void VoodooI2CMultitouchHIDEventDriver::publishStallCounters() {
    setProperty("MultitouchFramesInvalidContact", frames_invalid_contact, 64);
    setProperty("MultitouchFramesZeroValid", frames_zero_valid, 64);
    setProperty("MultitouchFramesPalmContact", frames_palm_contact, 64);
    setProperty("MultitouchMaxReportGapMS", max_report_gap_ms, 64);
    setProperty("MultitouchReportGapsOver50MS", report_gaps_over[0], 64);
    setProperty("MultitouchReportGapsOver100MS", report_gaps_over[1], 64);
    setProperty("MultitouchReportGapsOver250MS", report_gaps_over[2], 64);
    setProperty("MultitouchReportGapsOver1000MS", report_gaps_over[3], 64);
    setProperty("MultitouchTimestampBackwards", timestamp_backwards, 64);
    setProperty("MultitouchTimestampAhead", timestamp_ahead, 64);
    setProperty("MultitouchTimestampMaxLagMS", timestamp_max_lag_ms, 64);
    if (timestamp_min_lag_ms != ~0ULL)
        setProperty("MultitouchTimestampMinLagMS", timestamp_min_lag_ms, 64);
}

// Oldest first; each entry is [uptime ms, kind, contacts, bits, gap or lag ms].
// The kext imports no snprintf, so the ring is numbers and kind strings.
void VoodooI2CMultitouchHIDEventDriver::publishStallRing(UInt64 now_ms) {
    static const char* const kinds[] = {"invalid", "zerovalid", "gap", "tsback"};
    OSArray* ring = OSArray::withCapacity(stall_ring_count);
    if (!ring)
        return;
    for (UInt32 i = 0; i < stall_ring_count; i++) {
        const StallEvent& e = stall_ring[(stall_ring_next + kStallRingSize - stall_ring_count + i) % kStallRingSize];
        OSArray* entry = OSArray::withCapacity(5);
        OSNumber* uptime = OSNumber::withNumber(e.uptime_ms, 64);
        OSString* kind = OSString::withCString(kinds[e.kind]);
        OSNumber* contacts = OSNumber::withNumber(e.contacts, 32);
        OSNumber* bits = OSNumber::withNumber(e.bits, 32);
        OSNumber* value = OSNumber::withNumber(e.value_ms, 64);
        if (entry && uptime && kind && contacts && bits && value) {
            entry->setObject(uptime);
            entry->setObject(kind);
            entry->setObject(contacts);
            entry->setObject(bits);
            entry->setObject(value);
            ring->setObject(entry);
        }
        OSSafeReleaseNULL(uptime);
        OSSafeReleaseNULL(kind);
        OSSafeReleaseNULL(contacts);
        OSSafeReleaseNULL(bits);
        OSSafeReleaseNULL(value);
        OSSafeReleaseNULL(entry);
    }
    setProperty("MultitouchStallEvents", ring);
    ring->release();
    stall_ring_dirty = false;
    stall_ring_written_ms = now_ms;
}

void VoodooI2CMultitouchHIDEventDriver::forwardReport(VoodooI2CMultitouchEvent event, AbsoluteTime timestamp) {
    UInt64 now_abs;
    clock_get_uptime(&now_abs);
    const UInt64 now_ms = absToMs(now_abs);
    ++frames_forwarded;
    const UInt8 contacts = event.contact_count;
    const UInt64 ts = timestamp;

    // Contacts as VoodooInput reads them: tip switch, validity and palm tool.
    // Finger Confidence (0x47) no longer removes a valid slot.
    UInt16 bits = 0;
    bool any_invalid = false;
    bool any_palm = false;
    bool any_valid = false;
    UInt8 touching = 0;
    UInt32 tip_mask = 0;
    UInt32 first = 0;
    unsigned live_ids[TypeCover::TouchLiveRing::kSlots] = {};
    TypeCover::GesturePoint gesture_points[TypeCover::TouchGestureCounts::kMaxPoints];
    UInt8 gesture_count = 0;
    bool gesture_button = false;
    SInt32 gesture_max_x = 0, gesture_max_y = 0;
    if (contacts && event.transducers) {
        VoodooI2CDigitiserTransducer* t0 = OSDynamicCast(VoodooI2CDigitiserTransducer, event.transducers->getObject(0));
        if (t0 && t0->type == kDigitiserTransducerStylus)
            first = 1;
        for (UInt32 i = 0; i < contacts; i++) {
            VoodooI2CDigitiserTransducer* t = OSDynamicCast(VoodooI2CDigitiserTransducer, event.transducers->getObject(i + first));
            if (!t)
                break;
            const bool tip = t->tip_switch.value();
            if (i == 0) {
                gesture_button = t->physical_button.value() != 0;
                gesture_max_x = t->logical_max_x;
                gesture_max_y = t->logical_max_y;
            }
            if (tip && t->is_valid && !t->is_palm && gesture_count < TypeCover::TouchGestureCounts::kMaxPoints) {
                gesture_points[gesture_count].x = t->coordinates.x.value();
                gesture_points[gesture_count].y = t->coordinates.y.value();
                ++gesture_count;
            }
            if ((diagnostics_enabled || event.has_global_force) && i < TypeCover::TouchLiveRing::kSlots)
                live_ids[i] = t->secondary_id;
            if (tip) {
                ++touching;
                if (i < 32) tip_mask |= 1U << i;
            }
            if (!diagnostics_enabled)
                continue;
            if (tip) {
                any_palm |= t->is_palm && t->is_valid;
            }
            if (t->is_valid)
                any_valid = true;
            else if (tip)
                any_invalid = true;
            if (i < 2)
                bits += (tip ? 1 : 0) * (i ? 10 : 1000) + (t->is_valid ? 1 : 0) * (i ? 1 : 100);
        }
    }
    if (gesture_counts.onFrame(gesture_points, gesture_count, gesture_button, gesture_max_x, gesture_max_y))
        publishGestureCounts();
    const bool periodic = frames_forwarded == 1 || !(frames_forwarded & 127);
    if (periodic) {
        setProperty("MultitouchFramesForwarded", frames_forwarded, 64);
        setProperty("MultitouchLastContactCount", event.contact_count, 32);
    }
    if (diagnostics_enabled) {
        if (any_palm)
            ++frames_palm_contact;
        const bool zero_valid = contacts && !any_valid;
        if (any_invalid) {
            ++frames_invalid_contact;
            if (!previous_frame_invalid)
                recordStallEvent(now_ms, kStallInvalid, contacts, bits, 0);
        }
        if (zero_valid) {
            ++frames_zero_valid;
            if (!previous_frame_zero_valid)
                recordStallEvent(now_ms, kStallZeroValid, contacts, bits, 0);
        }
        previous_frame_invalid = any_invalid;
        previous_frame_zero_valid = zero_valid;

        if (previous_contact_count && previous_report_uptime) {
            const UInt64 gap_ms = absToMs(now_abs - previous_report_uptime);
            if (gap_ms > max_report_gap_ms)
                max_report_gap_ms = gap_ms;
            static const UInt64 limits[4] = {50, 100, 250, 1000};
            for (int i = 0; i < 4; i++)
                if (gap_ms > limits[i])
                    ++report_gaps_over[i];
            if (gap_ms > 100)
                recordStallEvent(now_ms, kStallGap, contacts, bits, gap_ms);
        }
        previous_report_uptime = now_abs;

        // #403/#603: new contacts and silences, with the frame before each.
        {
            TypeCover::TouchFrame frame = {};
            frame.ms = now_ms;
            frame.touching = touching;
            frame.bits = bits;
            if (digitiser.primaryButton)
                frame.buttons = (digitiser.primaryButton->getValue() ? 1 : 0) |
                    (digitiser.secondaryButton && digitiser.secondaryButton->getValue() ? 2 : 0);
            if (digitiser.frame_has_scan_time)
                frame.scan = static_cast<UInt16>(digitiser.frame_scan_time);
            const TypeCover::TouchReadout::Result r = touch_readout.onFrame(frame);
            if (r.nextFilled)
                touch_ring_dirty = true;
            // A new contact, a late frame after one and a silence are rare and
            // are what a read after a stall needs: publish them at once.
            if (r.touchEvent || r.silenceEvent) {
                if (r.silenceEvent)
                    publishTouchRing("MultitouchSilenceEvents", true);
                publishTouchRing("MultitouchTouchEvents", false);
                touch_ring_dirty = false;
                touch_ring_written_ms = now_ms;
                publishTouchCounters();
            }
        }

        if (previous_report_timestamp && ts <= previous_report_timestamp) {
            ++timestamp_backwards;
            recordStallEvent(now_ms, kStallTimestampBack, contacts, bits, absToMs(previous_report_timestamp - ts));
        }
        previous_report_timestamp = ts;
        if (ts > now_abs) {
            ++timestamp_ahead;
        } else {
            const UInt64 lag_ms = absToMs(now_abs - ts);
            if (lag_ms > timestamp_max_lag_ms)
                timestamp_max_lag_ms = lag_ms;
            if (lag_ms < timestamp_min_lag_ms)
                timestamp_min_lag_ms = lag_ms;
        }

        if (contacts)
            ++frames_by_contacts[contacts >= 5 ? 4 : contacts - 1];
        if (contacts > max_contact_count) {
            max_contact_count = contacts;
            setProperty("MultitouchMaxContactCount", max_contact_count, 32);
        }
        // A drop in the count is a finger lift; publishing then keeps the
        // per-count frames current once the gesture ends.
        if (periodic || contacts < previous_contact_count) {
            publishFramesByContacts();
            publishStallCounters();
        }
        if (stall_ring_dirty && (periodic || now_ms - stall_ring_written_ms >= 1000))
            publishStallRing(now_ms);
        if (touch_ring_dirty && now_ms - touch_ring_written_ms >= 1000) {
            publishTouchRing("MultitouchTouchEvents", false);
            touch_ring_dirty = false;
            touch_ring_written_ms = now_ms;
        }
        if (periodic)
            publishTouchCounters();
        previous_contact_count = contacts;
    }

    // #403: the MT2 frame time by the pad's Scan Time when this frame carried it.
    AbsoluteTime frame_time = frame_clock.frame(timestamp, digitiser.frame_has_scan_time, digitiser.frame_scan_time);
    if (previous_frame_time) {
        const UInt64 dt = frame_time > previous_frame_time ? frame_time - previous_frame_time : 0;
        const UInt64 da = ts > previous_frame_arrival ? ts - previous_frame_arrival : 0;
        UInt64 dt_ns = 0, da_ns = 0;
        absolutetime_to_nanoseconds(dt, &dt_ns);
        absolutetime_to_nanoseconds(da, &da_ns);
        if (dt_ns < 1000000)
            ++frames_under_1ms;
        if (after_down) {
            down_next_us = dt_ns / 1000;
            down_next_arrival_us = da_ns / 1000;
        }
    }
    const bool lifted = previous_touching && !touching;
    after_down = touching && !previous_touching;
    previous_touching = touching;
    previous_frame_time = frame_time;
    previous_frame_arrival = ts;

    if (periodic || lifted) {
        setProperty("MultitouchFramesUnder1MS", frames_under_1ms, 64);
        setProperty("MultitouchDownNextUS", down_next_us, 64);
        setProperty("MultitouchDownNextArrivalUS", down_next_arrival_us, 64);
    }
    if (diagnostics_enabled || event.has_global_force) {
        live_ring.onFrame(now_ms, frames_forwarded, contacts, live_ids, tip_mask);
        if (live_gate.onFrame(now_ms, contacts, tip_mask))
            publishLive(event, first, now_ms);
    }
    if (multitouch_interface)
        multitouch_interface->handleInterruptReport(event, frame_time);
}

// #403 live readout, one flat array of numbers:
//   [0] frame, [1] uptime ms, [2] contact count, [3] logical max x,
//   [4] logical max y, [5] transitions in the ring (0-8),
//   [6..17] contacts 0 and 1, each: id, tip, confidence, palm, x, y,
//   [18..49] 8 transitions oldest first, each: id, down (1) or lift (0), ms, frame.
//   [50..51] contacts 0 and 1: the MT2 path id the native engine hands VoodooInput.
//   [52] frames handed to VoodooInput under 1 ms after the previous one (MT2 time),
//   [53] MT2 us and [54] arrival us from the latest touch-down frame to the next.
//   [55] whole-pad force, [56] its logical maximum (zero if unavailable).
// Absent contacts and unused transitions are zeros. x and y are the values
// the native engine hands VoodooInput, confidence the last HID Confidence
// and palm the tool VoodooInput gets.
void VoodooI2CMultitouchHIDEventDriver::publishLive(const VoodooI2CMultitouchEvent& event, UInt32 first, UInt64 now_ms) {
    static constexpr UInt32 kPath = 6 + 2 * 6 + TypeCover::TouchLiveRing::kSize * 4;
    static constexpr UInt32 kCount = kPath + 2 + 3 + 2;
    UInt64 values[kCount] = {};
    values[kPath + 5] = event.has_global_force && event.global_force > 0 ? event.global_force : 0;
    values[kPath + 6] = event.has_global_force && event.global_force_max > 0 ? event.global_force_max : 0;
    values[kPath + 2] = frames_under_1ms;
    values[kPath + 3] = down_next_us;
    values[kPath + 4] = down_next_arrival_us;
    values[0] = frames_forwarded;
    values[1] = now_ms;
    values[2] = event.contact_count;
    if (multitouch_interface) {
        values[3] = multitouch_interface->logical_max_x;
        values[4] = multitouch_interface->logical_max_y;
    }
    values[5] = live_ring.count;
    for (UInt32 i = 0; i < 2 && i < event.contact_count && event.transducers; i++) {
        VoodooI2CDigitiserTransducer* t = OSDynamicCast(VoodooI2CDigitiserTransducer, event.transducers->getObject(i + first));
        if (!t)
            break;
        UInt64* c = values + 6 + i * 6;
        c[0] = t->secondary_id;
        c[1] = t->tip_switch.value() ? 1 : 0;
        c[2] = t->confidence ? 1 : 0;
        c[3] = t->is_palm ? 1 : 0;
        c[4] = static_cast<UInt32>(t->coordinates.x.value());
        c[5] = static_cast<UInt32>(t->coordinates.y.value());
        values[kPath + i] = t->secondary_id;
    }
    for (UInt32 i = 0; i < live_ring.count; i++) {
        const TypeCover::TouchTransition& e = live_ring.at(i);
        UInt64* c = values + 18 + i * 4;
        c[0] = e.id;
        c[1] = e.down ? 1 : 0;
        c[2] = e.ms;
        c[3] = e.frame;
    }
    OSArray* live = OSArray::withCapacity(kCount);
    if (!live)
        return;
    for (UInt32 i = 0; i < kCount; i++) {
        OSNumber* n = OSNumber::withNumber(values[i], 64);
        if (n) {
            live->setObject(n);
            n->release();
        }
    }
    setProperty("MultitouchLive", live);
    live->release();
}

// #403/#603. Each entry: [uptime ms, kind, delay ms, next ms, before:
// touching, bits, buttons, scan, after: touching, bits, buttons, scan,
// reports of other IDs between them]. Oldest first.
void VoodooI2CMultitouchHIDEventDriver::publishTouchRing(const char* key, bool silences) {
    static const char* const kinds[] = {"down", "add", "silence"};
    const UInt32 count = silences ? touch_readout.silenceCount() : touch_readout.touchCount();
    OSArray* ring = OSArray::withCapacity(count ? count : 1);
    if (!ring)
        return;
    for (UInt32 i = 0; i < count; i++) {
        const TypeCover::TouchEvent& e = silences ? touch_readout.silence(i) : touch_readout.touch(i);
        const UInt64 values[] = {e.delay_ms, e.next_ms, e.before.touching, e.before.bits, e.before.buttons,
            e.before.scan, e.after.touching, e.after.bits, e.after.buttons, e.after.scan, e.other_reports};
        OSArray* entry = OSArray::withCapacity(2 + sizeof(values) / sizeof(values[0]));
        if (!entry)
            continue;
        OSNumber* uptime = OSNumber::withNumber(e.ms, 64);
        OSString* kind = OSString::withCString(kinds[e.kind < 3 ? e.kind : 2]);
        if (uptime) entry->setObject(uptime);
        if (kind) entry->setObject(kind);
        OSSafeReleaseNULL(uptime);
        OSSafeReleaseNULL(kind);
        for (UInt64 v : values) {
            OSNumber* n = OSNumber::withNumber(v, 64);
            if (n) entry->setObject(n);
            OSSafeReleaseNULL(n);
        }
        if (entry->getCount() == 2 + sizeof(values) / sizeof(values[0]))
            ring->setObject(entry);
        entry->release();
    }
    setProperty(key, ring);
    ring->release();
}

void VoodooI2CMultitouchHIDEventDriver::publishTouchCounters() {
    setProperty("MultitouchTouchDowns", touch_readout.downs, 64);
    setProperty("MultitouchContactAdds", touch_readout.adds, 64);
    setProperty("MultitouchNewContactStalls", touch_readout.newContactStalls, 64);
    setProperty("MultitouchSilencesOver500MS", touch_readout.silences, 64);
    setProperty("MultitouchSilencesAfterLiftOver500MS", touch_readout.silencesAfterLift, 64);
    setProperty("MultitouchSilencesInContactOver500MS", touch_readout.silencesInContact, 64);
    setProperty("MultitouchMaxSilenceMS", touch_readout.maxSilenceMS, 64);
    setProperty("MultitouchReportsWithoutFrame", reports_without_frame, 64);
}

// #403/#603: counts per report ID, [[id, count], ...], published when an
// ID first appears and otherwise at most once a second.
void VoodooI2CMultitouchHIDEventDriver::noteInputReport(UInt32 report_id) {
    if (!diagnostics_enabled)
        return;
    if (digitiser.contact_count && report_id != digitiser.contact_count->getReportID())
        touch_readout.noteOtherReport();
    UInt32 i = 0;
    while (i < report_id_used && report_ids[i] != report_id)
        ++i;
    bool added = false;
    if (i == report_id_used) {
        if (report_id_used == kReportIDSlots)
            return;
        report_ids[report_id_used++] = report_id;
        added = true;
    }
    ++report_id_counts[i];
    report_ids_dirty = true;
    UInt64 now_abs;
    clock_get_uptime(&now_abs);
    const UInt64 now_ms = absToMs(now_abs);
    if (!added && now_ms - report_ids_written_ms < 1000)
        return;
    OSArray* list = OSArray::withCapacity(report_id_used);
    if (!list)
        return;
    for (UInt32 j = 0; j < report_id_used; j++) {
        OSArray* pair = OSArray::withCapacity(2);
        OSNumber* id = OSNumber::withNumber(report_ids[j], 32);
        OSNumber* count = OSNumber::withNumber(report_id_counts[j], 64);
        if (pair && id && count) {
            pair->setObject(id);
            pair->setObject(count);
            list->setObject(pair);
        }
        OSSafeReleaseNULL(id);
        OSSafeReleaseNULL(count);
        OSSafeReleaseNULL(pair);
    }
    setProperty("MultitouchReportsByID", list);
    list->release();
    report_ids_dirty = false;
    report_ids_written_ms = now_ms;
}

// #372/#403: published at start and whenever one changes (a touch ends or a click).
void VoodooI2CMultitouchHIDEventDriver::publishGestureCounts() {
    setProperty("MultitouchTouches3Finger", gesture_counts.touches3, 64);
    setProperty("MultitouchTouches4Finger", gesture_counts.touches4, 64);
    setProperty("MultitouchClicks", gesture_counts.clicks, 64);
    setProperty("MultitouchScrolls", gesture_counts.scrolls, 64);
    setProperty("MultitouchPinches", gesture_counts.pinches, 64);
    setProperty("MultitouchSwipes3Finger", gesture_counts.swipes3, 64);
    setProperty("MultitouchSwipes4Finger", gesture_counts.swipes4, 64);
}

void VoodooI2CMultitouchHIDEventDriver::publishFramesByContacts() {
    setProperty("MultitouchFramesContacts1", frames_by_contacts[0], 64);
    setProperty("MultitouchFramesContacts2", frames_by_contacts[1], 64);
    setProperty("MultitouchFramesContacts3", frames_by_contacts[2], 64);
    setProperty("MultitouchFramesContacts4", frames_by_contacts[3], 64);
    setProperty("MultitouchFramesContacts5Plus", frames_by_contacts[4], 64);
}

UInt32 VoodooI2CMultitouchHIDEventDriver::getElementValue(IOHIDElement* element) {
    IOHIDElementCookie cookie = element->getCookie();
    if (!cookie)
        return 0;
    
    hid_device->updateElementValues(&cookie);
    
    return element->getValue();
}

const char* VoodooI2CMultitouchHIDEventDriver::getProductName() {
    if (OSString* name = getProduct())
        return name->getCStringNoCopy();

    return "Multitouch HID Device";
}

void VoodooI2CMultitouchHIDEventDriver::handleInterruptReport(AbsoluteTime timestamp, IOMemoryDescriptor* report, IOHIDReportType report_type, UInt32 report_id) {
    // Touchpad is disabled through ApplePS2Keyboard request
    if (ignore_all || !readyForReports() || report_type != kIOHIDReportTypeInput)
        return;
    clock_get_uptime(&last_multi_touch_event);

    UInt64 now_abs;
    clock_get_uptime(&now_abs);
    UInt64 now_ns;
    absolutetime_to_nanoseconds(now_abs, &now_ns);
    // Ignore a touch that starts shortly after typing (#642). On the cover
    // the keyboard's report path records the press; key_time is never set here.
    UInt64 last_key = key_time;
    if (SurfaceHIDDevice* device = OSDynamicCast(SurfaceHIDDevice, hid_device))
        last_key = device->lastKeyPressNS();
    if (TypeCover::TypingQuiet::drop(now_ns, last_key, __atomic_load_n(&max_after_typing, __ATOMIC_RELAXED), touch_active))
        return;

    // Linux hid-multitouch.c:mt_touch_report runs only for the touch report
    // (td->mt_report_id). Other reports (mouse ID 2, stylus) must neither read
    // a stale Contact Count nor advance or complete a touch frame.
    if (digitiser.contact_count && digitiser.contact_count->getReportID() != report_id) {
        bool stylus_report = false;
        for (unsigned i = 0; digitiser.styluses && i < digitiser.styluses->getCount(); ++i) {
            IOHIDElement* stylus = OSDynamicCast(IOHIDElement, digitiser.styluses->getObject(i));
            if (stylus && stylus->getReportID() == report_id) stylus_report = true;
        }
        if (!stylus_report)
            return;
        handleDigitizerReport(timestamp, report_id);
        VoodooI2CMultitouchEvent event;
        event.contact_count = digitiser.current_contact_count;
        event.transducers = digitiser.transducers;
        digitiser.frame_has_scan_time = false;
        digitiser.frame_has_global_force = false;
        forwardReport(event, timestamp);
        return;
    }

    const bool has_scan = digitiser.scan_time && digitiser.scan_time->getReportID() == report_id;
    const UInt32 scan_val = has_scan ? digitiser.scan_time->getValue() : 0;

    if (digitiser.contact_count) {
        UInt8 reported_contacts = digitiser.contact_count->getValue();
        if (TypeCover::isSameScanZeroContactContinuation(
                reported_contacts, digitiser.current_report,
                has_scan, scan_val,
                digitiser.has_prev_frame_scan_time, digitiser.prev_frame_scan_time))
            return;
        UInt8 finger_count = digitiser.fingers ? digitiser.fingers->getCount() : 0;
        UInt8 wrapper_count = digitiser.wrappers ? digitiser.wrappers->getCount() : 0;
        if (digitiser.styluses && digitiser.styluses->getCount() && wrapper_count > 0)
            --wrapper_count;
        TypeCover::updateMultitouchPacketCounter(
            reported_contacts, finger_count, wrapper_count,
            digitiser.current_contact_count, digitiser.report_count, digitiser.current_report);
    }

    if (digitiser.current_report == 1) {
        digitiser.frame_has_scan_time = has_scan;
        digitiser.frame_scan_time = scan_val;
        digitiser.frame_has_global_force = digitiser.global_force && digitiser.global_force->getReportID() == report_id;
        digitiser.frame_global_force = digitiser.frame_has_global_force ? static_cast<SInt32>(digitiser.global_force->getValue()) : 0;
    }

    handleDigitizerReport(timestamp, report_id);

    if (digitiser.current_report == digitiser.report_count) {
        VoodooI2CMultitouchEvent event;
        event.contact_count = digitiser.current_contact_count;
        event.transducers = digitiser.transducers;
        if (digitiser.frame_has_global_force && digitiser.global_force) {
            event.has_global_force = true;
            event.global_force = digitiser.frame_global_force;
            event.global_force_max = digitiser.global_force->getLogicalMax();
            event.global_force_min = digitiser.global_force->getLogicalMin();
            event.force_click_threshold = __atomic_load_n(&force_click_threshold, __ATOMIC_RELAXED);
        }

        forwardReport(event, timestamp);
        digitiser.prev_frame_scan_time = digitiser.frame_scan_time;
        digitiser.has_prev_frame_scan_time = digitiser.frame_has_scan_time;
        digitiser.frame_has_scan_time = false;
        digitiser.frame_has_global_force = false;
        touch_active = event.contact_count > 0;
        
        digitiser.report_count = 1;
        digitiser.current_report = 1;
    } else {
        digitiser.current_report++;
        if (diagnostics_enabled)
            ++reports_without_frame; // #403: a hybrid frame's first part
    }
}

void VoodooI2CMultitouchHIDEventDriver::handleDigitizerReport(AbsoluteTime timestamp, UInt32 report_id) {
    if (!digitiser.transducers)
        return;
    
    VoodooI2CHIDTransducerWrapper* wrapper;
    wrapper = OSDynamicCast(VoodooI2CHIDTransducerWrapper, digitiser.wrappers->getObject(digitiser.current_report - 1));
    if (!wrapper)
        return;

    for (int i = 0; i < wrapper->transducers->getCount(); i++) {
        VoodooI2CDigitiserTransducer* transducer = OSDynamicCast(VoodooI2CDigitiserTransducer, wrapper->transducers->getObject(i));
        if (transducer)
            handleDigitizerTransducerReport(transducer, timestamp, report_id);
    }
    
    // Now handle button report
    if (digitiser.current_report == 1 && digitiser.primaryButton) { // there can't be secondary button without primary
        VoodooI2CDigitiserTransducer* transducer = OSDynamicCast(VoodooI2CDigitiserTransducer, digitiser.transducers->getObject(0));
        if (transducer) {
            setButtonState(&transducer->physical_button, 0, digitiser.primaryButton->getValue(), timestamp);
            if (digitiser.secondaryButton)
                setButtonState(&transducer->physical_button, 1, digitiser.secondaryButton->getValue(), timestamp);
        }
    }

    if (digitiser.styluses->getCount() > 0) {
        // The stylus wrapper is the last one
        wrapper = OSDynamicCast(VoodooI2CHIDTransducerWrapper, digitiser.wrappers->getLastObject());
        if (!wrapper)
            return;

        VoodooI2CDigitiserStylus* stylus = OSDynamicCast(VoodooI2CDigitiserStylus, wrapper->transducers->getObject(0));
        if (!stylus)
            return;
        
        IOHIDElement* element = OSDynamicCast(IOHIDElement, stylus->collection->getChildElements()->getObject(0));
        if (element && report_id == element->getReportID())
            handleDigitizerTransducerReport(stylus, timestamp, report_id);
    }
}

void VoodooI2CMultitouchHIDEventDriver::handleDigitizerTransducerReport(VoodooI2CDigitiserTransducer* transducer, AbsoluteTime timestamp, UInt32 report_id) {
    bool handled = false;
    TypeCover::TouchContactValidity contact;
    UInt32 element_index = 0;
    UInt32 element_count = 0;
    
    if (!transducer->collection)
        return;
    
    OSArray* child_elements = transducer->collection->getChildElements();
    
    if (!child_elements)
        return;

    for (element_index=0, element_count=child_elements->getCount(); element_index < element_count; element_index++) {
        IOHIDElement* element;
        AbsoluteTime element_timestamp;
        bool element_is_current;
        UInt32 usage_page;
        UInt32 usage;
        UInt32 value;
        
        VoodooI2CDigitiserStylus* stylus = (VoodooI2CDigitiserStylus*)transducer;
        
        element = OSDynamicCast(IOHIDElement, child_elements->getObject(element_index));
        if (!element)
            continue;
        
        element_timestamp = element->getTimeStamp();
        element_is_current = (element->getReportID() == report_id) && (CMP_ABSOLUTETIME(&timestamp, &element_timestamp) == 0);
        
        transducer->id = report_id;
        transducer->timestamp = element_timestamp;
        
        usage_page = element->getUsagePage();
        usage = element->getUsage();
        value = element->getValue();
        
        switch (usage_page) {
            case kHIDPage_GenericDesktop:
                switch (usage) {
                    case kHIDUsage_GD_X:
                        transducer->coordinates.x.update(value, timestamp);
                        transducer->logical_max_x = element->getLogicalMax();
                        handled    |= element_is_current;
                        break;
                    case kHIDUsage_GD_Y:
                        transducer->coordinates.y.update(value, timestamp);
                        transducer->logical_max_y = element->getLogicalMax();
                        handled    |= element_is_current;
                        break;
                    case kHIDUsage_GD_Z:
                        transducer->coordinates.z.update(value, timestamp);
                        transducer->logical_max_z = element->getLogicalMax();
                        handled    |= element_is_current;
                        break;
                }
                break;
            case kHIDPage_Button:
                setButtonState(&transducer->physical_button, (usage - 1), value, timestamp);
                handled    |= element_is_current;
                break;
            case kHIDPage_Digitizer:
                switch (usage) {
                    case kHIDUsage_Dig_TransducerIndex:
                    case kHIDUsage_Dig_ContactIdentifier:
                        transducer->secondary_id = value;
                        handled    |= element_is_current;
                        break;
                    case kHIDUsage_Dig_Touch:
                    case kHIDUsage_Dig_TipSwitch:
                        setButtonState(&transducer->tip_switch, 0, value, timestamp);
                        handled    |= element_is_current;
                        break;
                    case kHIDUsage_Dig_InRange:
                        transducer->in_range = value != 0;
                        handled    |= element_is_current;
                        break;
                    case kHIDUsage_Dig_TipPressure:
                    case kHIDUsage_Dig_SecondaryTipSwitch:
                    {
                        transducer->tip_pressure.update(element->getValue(), timestamp);
                        transducer->pressure_physical_max = element->getPhysicalMax();
                        handled    |= element_is_current;
                        break;
                    }
                    case kHIDUsage_Dig_XTilt:
                        transducer->tilt_orientation.x_tilt.update(element->getScaledFixedValue(kIOHIDValueScaleTypePhysical), timestamp);
                        handled    |= element_is_current;
                        break;
                    case kHIDUsage_Dig_YTilt:
                        transducer->tilt_orientation.y_tilt.update(element->getScaledFixedValue(kIOHIDValueScaleTypePhysical), timestamp);
                        handled    |= element_is_current;
                        break;
                    case kHIDUsage_Dig_Azimuth:
                        transducer->azi_alti_orientation.azimuth.update(element->getValue(), timestamp);
                        handled    |= element_is_current;
                        break;
                    case kHIDUsage_Dig_Altitude:
                        transducer->azi_alti_orientation.altitude.update(element->getValue(), timestamp);
                        handled    |= element_is_current;
                        break;
                    case kHIDUsage_Dig_Twist:
                        transducer->azi_alti_orientation.twist.update(element->getScaledFixedValue(kIOHIDValueScaleTypePhysical), timestamp);
                        handled    |= element_is_current;
                        break;
                    case kHIDUsage_Dig_Width:
                        transducer->dimensions.width.update(element->getValue(), timestamp);
                        handled    |= element_is_current;
                        break;
                    case kHIDUsage_Dig_Height:
                        transducer->dimensions.height.update(element->getValue(), timestamp);
                        handled    |= element_is_current;
                        break;
                    case kHIDUsage_Dig_DataValid:
                    case kHIDUsage_Dig_TouchValid:
                    case kHIDUsage_Dig_Quality:
                        contact.update(usage, value != 0, transducer->type == kDigitiserTransducerFinger);
                        handled    |= element_is_current;
                        break;
                    case kHIDUsage_Dig_BarrelPressure:
                        if (stylus) {
                            stylus->barrel_pressure.update(element->getScaledFixedValue(kIOHIDValueScaleTypeCalibrated), timestamp);
                            handled    |= element_is_current;
                        }
                        break;
                    case kHIDUsage_Dig_BarrelSwitch:
                        if (stylus) {
                            setButtonState(&stylus->barrel_switch, 1, value, timestamp);
                            handled    |= element_is_current;
                        }
                        break;
                    case kHIDUsage_Dig_BatteryStrength:
                        if (stylus) {
                            stylus->battery_strength = element->getValue();
                            handled |= element_is_current;
                        }
                        break;
                    case kHIDUsage_Dig_Eraser:
                        if (stylus) {
                            setButtonState(&stylus->eraser, 2, value, timestamp);
                            stylus->invert = value != 0;
                            handled    |= element_is_current;
                        }
                        break;
                    case kHIDUsage_Dig_Invert:
                        if (stylus) {
                            stylus->invert = value != 0;
                            handled    |= element_is_current;
                        }
                        break;
                    default:
                        break;
                }
                break;
        }
    }

    transducer->is_valid = contact.valid;
    transducer->confidence = !contact.palm;
    transducer->is_palm = contact.palm;
}

bool VoodooI2CMultitouchHIDEventDriver::handleStart(IOService* provider) {
    if(!super::handleStart(provider))
        return false;
    
    hid_interface = OSDynamicCast(IOHIDInterface, provider);
    if (!hid_interface)
        return false;

    OSString* transport = hid_interface->getTransport();
    if (!transport)
        return false;
  
    if (strncmp(transport->getCStringNoCopy(), kIOHIDTransportUSBValue, sizeof(kIOHIDTransportUSBValue)) != 0)
        hid_interface->setProperty("VoodooI2CServices Supported", kOSBooleanTrue);

    hid_device = OSDynamicCast(IOHIDDevice, hid_interface->getParentEntry(gIOServicePlane));
    if (!hid_device)
        return false;
    
    name = getProductName();

    OSObject* object = copyProperty(kIOHIDAbsoluteAxisBoundsRemovalPercentage, gIOServicePlane);
    OSNumber* number = OSDynamicCast(OSNumber, object);
    if (number != nullptr)
        absolute_axis_removal_percentage = number->unsigned32BitValue();
    OSSafeReleaseNULL(object);
    
    if (should_have_interface && publishMultitouchInterface() != kIOReturnSuccess)
        return false;
    
    digitiser.fingers = OSArray::withCapacity(1);
    if (!digitiser.fingers)
        return false;
    
    digitiser.styluses = OSArray::withCapacity(1);
    if (!digitiser.styluses)
        return false;

    digitiser.transducers = OSArray::withCapacity(1);
    if (!digitiser.transducers)
        return false;

    if (parseElements() != kIOReturnSuccess) {
        IOLog("%s::%s Could not parse multitouch elements\n", getName(), name);
        return false;
    }
    
    if (multitouch_interface && !TypeCover::validDimensions(
            multitouch_interface->logical_max_x, multitouch_interface->logical_max_y,
            multitouch_interface->physical_max_x, multitouch_interface->physical_max_y)) {
        IOLog("%s::%s Invalid trackpad dimensions\n", getName(), name);
        return false;
    }

    if (!hid_interface->open(this, 0, OSMemberFunctionCast(IOHIDInterface::InterruptReportAction, this, &VoodooI2CMultitouchHIDEventDriver::handleInterruptReport), NULL))
        return false;

    setDigitizerProperties();

    PMinit();
    hid_interface->joinPMtree(this);
    registerPowerDriver(this, myIOPMPowerStates, kIOPMNumberPowerStates);

    // Matching may start NativeEngine immediately. Publish only after parsing
    // has populated the dimensions that NativeEngine passes to VoodooInput.
    if (multitouch_interface)
        multitouch_interface->registerService();
    return true;
}

void VoodooI2CMultitouchHIDEventDriver::handleStop(IOService* provider) {
    OSSafeReleaseNULL(digitiser.transducers);
    OSSafeReleaseNULL(digitiser.wrappers);
    OSSafeReleaseNULL(digitiser.styluses);
    OSSafeReleaseNULL(digitiser.fingers);

    unregisterHIDPointerNotifications();
    OSSafeReleaseNULL(attached_hid_pointer_devices);

    if (multitouch_interface) {
        // Recursive termination can have already stopped/detached this child.
        if (multitouch_interface->getProvider() == this) {
            multitouch_interface->stop(this);
            multitouch_interface->detach(this);
        }
        OSSafeReleaseNULL(multitouch_interface);
    }

    if (command_gate) {
        work_loop->removeEventSource(command_gate);
        OSSafeReleaseNULL(command_gate);
    }

    OSSafeReleaseNULL(work_loop);

    PMstop();

    super::handleStop(provider);
}

UInt32 VoodooI2CMultitouchHIDEventDriver::parseElementPhysicalMax(IOHIDElement* element) {
    UInt32 physical_max = element->getPhysicalMax();

    UInt8 raw_unit_exponent = element->getUnitExponent();
    if (raw_unit_exponent >> 3) {
        raw_unit_exponent = raw_unit_exponent | 0xf0; // Raise the 4-bit int to an 8-bit int
    }
    SInt8 unit_exponent = *reinterpret_cast<SInt8*>(&raw_unit_exponent);

    // Scale to 0.01 mm units
    UInt32 unit = element->getUnit();
    if (unit == kHIDUsage_LengthUnitCentimeter) {
        unit_exponent += 3;
    } else if (unit == kHIDUsage_LengthUnitInch) {
        physical_max *= 254;
        unit_exponent += 1;
    }

    physical_max = scientific_pow(physical_max, 10, unit_exponent);
    return physical_max;
}

IOReturn VoodooI2CMultitouchHIDEventDriver::parseDigitizerElement(IOHIDElement* digitiser_element) {
    OSArray* children = digitiser_element->getChildElements();
    
    if (!children)
        return kIOReturnNotFound;
    
    // Let's parse the configuration page first
    if (digitiser_element->conformsTo(kHIDPage_Digitizer, kHIDUsage_Dig_DeviceConfiguration)) {
        for (int i = 0; i < children->getCount(); i++) {
            IOHIDElement* element = OSDynamicCast(IOHIDElement, children->getObject(i));
            
            if (element->conformsTo(kHIDPage_Digitizer, kHIDUsage_Dig_Finger)) {
                OSArray* sub_array = element->getChildElements();

                for (int j = 0; j < sub_array->getCount(); j++) {
                    IOHIDElement* sub_element = OSDynamicCast(IOHIDElement, sub_array->getObject(j));

                    if (sub_element->conformsTo(kHIDPage_Digitizer, kHIDUsage_Dig_DeviceMode)) {
                        digitiser.input_mode = sub_element;
                        
                        return kIOReturnSuccess;
                    }
                }
            }
        }
        IOLog("%s::%s Failed to find DeviceMode when parsing configuration page!\n", getName(), name);
        
        return kIOReturnSuccess;
    }

    for (int i = 0; i < children->getCount(); i++) {
        IOHIDElement* element = OSDynamicCast(IOHIDElement, children->getObject(i));
        
        if (element->conformsTo(kHIDPage_Digitizer, kHIDUsage_Dig_Stylus)) {
            digitiser.styluses->setObject(element);
            setProperty("SupportsInk", 1, 32);
            continue;
        }
        
        if (element->conformsTo(kHIDPage_Digitizer, kHIDUsage_Dig_Finger)) {
            digitiser.fingers->setObject(element);
            
            // Let's grab the logical and physical min/max while we are here
            // also the contact identifier

            OSArray* sub_array = element->getChildElements();
            
            for (int j = 0; j < sub_array->getCount(); j++) {
                IOHIDElement* sub_element = OSDynamicCast(IOHIDElement, sub_array->getObject(j));

                if (sub_element->conformsTo(kHIDPage_GenericDesktop, kHIDUsage_GD_X)) {
                    if (multitouch_interface && !multitouch_interface->logical_max_x) {
                        multitouch_interface->logical_max_x = sub_element->getLogicalMax();
                        multitouch_interface->physical_max_x = parseElementPhysicalMax(sub_element);
                    }
                } else if (sub_element->conformsTo(kHIDPage_GenericDesktop, kHIDUsage_GD_Y)) {
                    if (multitouch_interface && !multitouch_interface->logical_max_y) {
                        multitouch_interface->logical_max_y = sub_element->getLogicalMax();
                        multitouch_interface->physical_max_y = parseElementPhysicalMax(sub_element);
                    }
                }
            }

            continue;
        }

        if (element->getUsagePage() == 0x20 && element->getUsage() == 0x494) {
            digitiser.global_force = element;
            continue;
        }

        // #403: Scan Time, the MT2 frame clock (TouchFrameClock) and the
        // stall readout. 100 us units; Linux resyncs after 1 s without data.
        if (element->getUsagePage() == kHIDPage_Digitizer && element->getUsage() == 0x56) {
            if (!digitiser.scan_time) {
                digitiser.scan_time = element;
                UInt64 unit = 0, resync = 0;
                nanoseconds_to_absolutetime(100000, &unit);
                nanoseconds_to_absolutetime(1000000000, &resync);
                const UInt32 max = element->getLogicalMax();
                frame_clock.configure(unit, resync, max && max < 0xFFFFFFFF ? max + 1 : 0u);
            }
            continue;
        }

        if (element->conformsTo(kHIDPage_Digitizer, kHIDUsage_Dig_ContactCount)) {
            digitiser.contact_count = element;
            continue;
        }

        if (element->conformsTo(kHIDPage_Digitizer, kHIDUsage_Dig_DeviceMode)) {
            digitiser.input_mode = element;
            continue;
        }
    
        if (element->conformsTo(kHIDPage_Digitizer, kHIDUsage_Dig_ContactCountMaximum)) {
            digitiser.contact_count_maximum = element;
            continue;
        }
        
        // On some machines (Namely Dell Latitude 7390 2-in-1) the primary button has kHIDUsage_Button_2, and the secondary button has kHIDUsage_Button_3
        // Address cases involving kHIDUsage_Button_3
        if (element->conformsTo(kHIDPage_Button) && element->getUsage() <= kHIDUsage_Button_3) {
            if (digitiser.primaryButton == nullptr) {
                digitiser.primaryButton = element;
            }
            else if (element->getUsage() > digitiser.primaryButton->getUsage()) {
                // Candidate for a secondary button
                if (digitiser.secondaryButton == nullptr || element->getUsage() < digitiser.secondaryButton->getUsage()) {
                    digitiser.secondaryButton = element;
                }
            }
            else if (element->getUsage() < digitiser.primaryButton->getUsage()) {
                // This is the new primary button. Old primary becomes secondary.
                digitiser.secondaryButton = digitiser.primaryButton;
                digitiser.primaryButton = element;
            }
        }
    }

    return kIOReturnSuccess;
}
    
IOReturn VoodooI2CMultitouchHIDEventDriver::parseElements() {
    int index, count;

    OSArray* supported_elements = OSDynamicCast(OSArray, hid_device->getProperty(kIOHIDElementKey));
    if (!supported_elements)
        return kIOReturnNotFound;

    for (index=0, count = supported_elements->getCount(); index < count; index++) {
        IOHIDElement* element = NULL;
        element = OSDynamicCast(IOHIDElement, supported_elements->getObject(index));
        if (!element)
            continue;

        if (element->getUsage() == 0)
            continue;

        if (element->conformsTo(kHIDPage_Digitizer, kHIDUsage_Dig_Pen)
            || element->conformsTo(kHIDPage_Digitizer, kHIDUsage_Dig_TouchScreen)
            || element->conformsTo(kHIDPage_Digitizer, kHIDUsage_Dig_TouchPad)
            || element->conformsTo(kHIDPage_Digitizer, kHIDUsage_Dig_DeviceConfiguration)
            )
            parseDigitizerElement(element);
        
        if (multitouch_interface && element->conformsTo(kHIDPage_Digitizer, kHIDUsage_Dig_TouchScreen))
            multitouch_interface->setProperty(kIOHIDDisplayIntegratedKey, kOSBooleanTrue);
    }

    if (digitiser.styluses->getCount() == 0 && digitiser.fingers->getCount() == 0)
        return kIOReturnError;

    digitiser.wrappers = OSArray::withCapacity(1);
    if (digitiser.fingers->getCount() > 0) {
        UInt8 raw_max = digitiser.contact_count_maximum ? getElementValue(digitiser.contact_count_maximum) : 0;
        UInt32 logical_max = digitiser.contact_count_maximum ? digitiser.contact_count_maximum->getLogicalMax() : 0;
        UInt8 contact_count_maximum = TypeCover::resolveContactCountMaximum(raw_max, logical_max);
        // Enough wrappers for every contact; a partial last wrapper is unused.
        int wrapper_count = TypeCover::wrapperCount(contact_count_maximum, digitiser.fingers->getCount());

        for (int i = 0; i < wrapper_count; i++) {
            VoodooI2CHIDTransducerWrapper* wrapper = VoodooI2CHIDTransducerWrapper::wrapper();
            if(!digitiser.wrappers->setObject(wrapper)) {
                IOLog("%s::%s Failed to add Transducer Wrapper to transducer array\n", getName(), name);
                OSSafeReleaseNULL(wrapper);
                return kIOReturnNoResources;
            }
        
            for (int j = 0; j < digitiser.fingers->getCount(); j++) {
                IOHIDElement* finger = OSDynamicCast(IOHIDElement, digitiser.fingers->getObject(j));
            
                VoodooI2CDigitiserTransducer* transducer = VoodooI2CDigitiserTransducer::transducer(kDigitiserTransducerFinger, finger);
            
                wrapper->transducers->setObject(transducer);
                transducer->release();
                digitiser.transducers->setObject(transducer);
            }
            
            wrapper->release();
        }
    }
    
    // Add stylus as the final wrapper
    if (digitiser.styluses->getCount()) {
        VoodooI2CHIDTransducerWrapper* stylus_wrapper = VoodooI2CHIDTransducerWrapper::wrapper();
        digitiser.wrappers->setObject(stylus_wrapper);
        
        IOHIDElement* stylus = OSDynamicCast(IOHIDElement, digitiser.styluses->getObject(0));
        VoodooI2CDigitiserStylus* transducer = VoodooI2CDigitiserStylus::stylus(kDigitiserTransducerStylus, stylus);
        
        stylus_wrapper->transducers->setObject(transducer);
        transducer->release();
        digitiser.transducers->setObject(0, transducer);
        stylus_wrapper->release();
    }

    return kIOReturnSuccess;
}

IOReturn VoodooI2CMultitouchHIDEventDriver::publishMultitouchInterface() {
    multitouch_interface = OSTypeAlloc(VoodooI2CMultitouchInterface);

    if (!multitouch_interface ||
        !multitouch_interface->init(NULL) ||
        !multitouch_interface->attach(this))
        goto exit;

    if (!multitouch_interface->start(this)) {
        multitouch_interface->detach(this);
        goto exit;
    }

    multitouch_interface->setProperty(kIOHIDVendorIDKey, getVendorID(), 32);
    multitouch_interface->setProperty(kIOHIDProductIDKey, getProductID(), 32);

    multitouch_interface->setProperty(kIOHIDDisplayIntegratedKey, kOSBooleanFalse);

    // Allocated and started here so parseElements can fill its dimensions.
    // handleStart publishes the interface after validating those dimensions.
    return kIOReturnSuccess;

exit:
    OSSafeReleaseNULL(multitouch_interface);
    return kIOReturnError;
}

inline void VoodooI2CMultitouchHIDEventDriver::setButtonState(DigitiserTransducerButtonState* state, UInt32 bit, UInt32 value, AbsoluteTime timestamp) {
    UInt32 button_mask = 1 << bit;
    UInt16 new_value = state->value();
    if (value != 0)
        new_value |= button_mask;
    else
        new_value &= ~button_mask;
    state->update(new_value, timestamp);
}

void VoodooI2CMultitouchHIDEventDriver::setDigitizerProperties() {
    if (!digitiser.transducers)
        return;

    OSDictionary* properties = OSDictionary::withCapacity(5);
    if (!properties)
        return;

    properties->setObject("Contact Count Element",         digitiser.contact_count);
    properties->setObject("Input Mode Element",            digitiser.input_mode);
    properties->setObject("Contact Count Maximum Element", digitiser.contact_count_maximum);
    properties->setObject("Primary Button Element",        digitiser.primaryButton);
    properties->setObject("Secondary Button Element",      digitiser.secondaryButton);
    setOSDictionaryNumber(properties, "Transducer Count",  digitiser.transducers->getCount());

    setProperty("Digitizer", properties);

    OSSafeReleaseNULL(properties);
}

IOReturn VoodooI2CMultitouchHIDEventDriver::setPowerState(unsigned long whichState, IOService* whatDevice) {
    if (whatDevice != this)
        return kIOReturnInvalid;
    return kIOPMAckImplied;
}

bool VoodooI2CMultitouchHIDEventDriver::start(IOService* provider) {
    if (!super::start(provider))
        return false;
    
    int diagnostics = 0;
    diagnostics_enabled = PE_parse_boot_argn("bigsurf-touch-diag", &diagnostics, sizeof(diagnostics)) && diagnostics != 0;
    setProperty("MultitouchDiagnosticsEnabled", diagnostics_enabled ? kOSBooleanTrue : kOSBooleanFalse);
    publishGestureCounts();

    work_loop = getWorkLoop();
    if (!work_loop)
        return false;
    work_loop->retain();
    
    command_gate = IOCommandGate::commandGate(this);
    if (!command_gate)
        return false;
    work_loop->addEventSource(command_gate);

    attached_hid_pointer_devices = OSSet::withCapacity(1);
    registerHIDPointerNotifications();

    // Read QuietTimeAfterTyping configuration value (if available)
    OSNumber* quietTimeAfterTyping = OSDynamicCast(OSNumber, getProperty("QuietTimeAfterTyping"));
    if (quietTimeAfterTyping != nullptr && TypeCover::TypingQuiet::validMS(quietTimeAfterTyping->unsigned64BitValue()))
        max_after_typing = quietTimeAfterTyping->unsigned64BitValue() * 1000000;

    if (digitiser.global_force) {
        setProperty("TouchpadForceClickThresholdMin", 1ULL, 32);
        setProperty("TouchpadForceClickThresholdMax", 100ULL, 32);
        setProperty("TouchpadForceClickThreshold", 20ULL, 32);
    }
    setProperty("VoodooI2CServices Supported", kOSBooleanTrue);

    return true;
}

IOReturn VoodooI2CMultitouchHIDEventDriver::setProperties(OSObject * properties) {
    // Listen for property changes we are interested in (instead of reading these during frequent IO events)
    OSDictionary* dict = OSDynamicCast(OSDictionary, properties);
    
    if (dict && dict->getObject("TouchpadForceClickThreshold")) {
        if (!coverSettingWriter()) return kIOReturnNotPrivileged;
        OSNumber* n = OSDynamicCast(OSNumber, dict->getObject("TouchpadForceClickThreshold"));
        if (!digitiser.global_force) return kIOReturnUnsupported;
        if (!n || dict->getCount() != 1 || n->unsigned64BitValue() < 1 || n->unsigned64BitValue() > 100)
            return kIOReturnBadArgument;
        __atomic_store_n(&force_click_threshold, n->unsigned32BitValue(), __ATOMIC_RELAXED);
        setProperty("TouchpadForceClickThreshold", n->unsigned32BitValue(), 32);
        return kIOReturnSuccess;
    }

    // #642: QuietTimeAfterTyping (ms) from aced, alone in its dictionary.
    if (dict && dict->getObject("QuietTimeAfterTyping")) {
        if (!coverSettingWriter()) return kIOReturnNotPrivileged;
        OSNumber* ms = OSDynamicCast(OSNumber, dict->getObject("QuietTimeAfterTyping"));
        if (!ms || dict->getCount() != 1 || !TypeCover::TypingQuiet::validMS(ms->unsigned64BitValue()))
            return kIOReturnBadArgument;
        __atomic_store_n(&max_after_typing, ms->unsigned64BitValue() * 1000000ULL, __ATOMIC_RELAXED);
        setProperty("QuietTimeAfterTyping", ms->unsigned64BitValue(), 32);
        return kIOReturnSuccess;
    }

    if (dict != NULL) {
        if (OSCollectionIterator* i = OSCollectionIterator::withCollection(dict)) {
            while (OSSymbol* key = OSDynamicCast(OSSymbol, i->getNextObject())) {
                // System -> Preferences -> Accessibility -> Mouse & Trackpad -> Ignore built-in trackpad when mouse or wireless trackpad is present
                // USBMouseStopsTrackpad
                if (key->isEqualTo("USBMouseStopsTrackpad")) {
                    OSNumber* value = OSDynamicCast(OSNumber, dict->getObject(key));

                    if (value != NULL) {
                        IOLog("%s::setProperties %s = %d\n", getName(), key->getCStringNoCopy(), value->unsigned32BitValue());

                        ignore_mouse = (value->unsigned32BitValue() > 0);
                        
                        // If there are devices connected and automatically switch the current ignore status on/off
                        if (attached_hid_pointer_devices->getCount() > 0) {
                            ignore_all = ignore_mouse;
                        }
                    }
                }
            }

            i->release();
        }
    }

    return super::setProperties(properties);
}

void VoodooI2CMultitouchHIDEventDriver::registerHIDPointerNotifications() {
    IOServiceMatchingNotificationHandler notificationHandler = OSMemberFunctionCast(IOServiceMatchingNotificationHandler, this, &VoodooI2CMultitouchHIDEventDriver::notificationHIDAttachedHandler);
    
    // Determine if we should listen for USB mouse attach events as per configuration
    OSBoolean* isEnabled = OSDynamicCast(OSBoolean, getProperty("ProcessUSBMouseStopsTrackpad"));

    if (isEnabled && isEnabled->isTrue()) {
        // USB mouse HID description as per USB spec: http://www.usb.org/developers/hidpage/HID1_11.pdf
        OSDictionary* matchingDictionary = serviceMatching("IOUSBInterface");

        propertyMatching(OSSymbol::withCString(kUSBInterfaceClass), OSNumber::withNumber(kUSBHIDInterfaceClass, 8), matchingDictionary);
        propertyMatching(OSSymbol::withCString(kUSBInterfaceSubClass), OSNumber::withNumber(kUSBHIDBootInterfaceSubClass, 8), matchingDictionary);
        propertyMatching(OSSymbol::withCString(kUSBInterfaceProtocol), OSNumber::withNumber(kHIDMouseInterfaceProtocol, 8), matchingDictionary);

        // Register for future services
        usb_hid_publish_notify = addMatchingNotification(gIOFirstPublishNotification, matchingDictionary, notificationHandler, this, NULL, 10000);
        usb_hid_terminate_notify = addMatchingNotification(gIOTerminatedNotification, matchingDictionary, notificationHandler, this, NULL, 10000);
        OSSafeReleaseNULL(matchingDictionary);
    }

    // Determine if we should listen for bluetooth mouse attach events as per configuration
    isEnabled = OSDynamicCast(OSBoolean, getProperty("ProcessBluetoothMouseStopsTrackpad"));
    
    if (isEnabled && isEnabled->isTrue()) {
        // Bluetooth HID devices
        OSDictionary* matchingDictionary = serviceMatching("IOBluetoothHIDDriver");
        propertyMatching(OSSymbol::withCString(kIOHIDVirtualHIDevice), OSBoolean::withBoolean(false), matchingDictionary);

        // Register for future services
        bluetooth_hid_publish_notify = addMatchingNotification(gIOFirstPublishNotification, matchingDictionary, notificationHandler, this, NULL, 10000);
        bluetooth_hid_terminate_notify = addMatchingNotification(gIOTerminatedNotification, matchingDictionary, notificationHandler, this, NULL, 10000);
        OSSafeReleaseNULL(matchingDictionary);
    }
}

void VoodooI2CMultitouchHIDEventDriver::unregisterHIDPointerNotifications() {
    // Free device matching notifiers
    if (usb_hid_publish_notify) {
        usb_hid_publish_notify->remove();
        OSSafeReleaseNULL(usb_hid_publish_notify);
    }
    
    if (usb_hid_terminate_notify) {
        usb_hid_terminate_notify->remove();
        OSSafeReleaseNULL(usb_hid_terminate_notify);
    }
    
    if (bluetooth_hid_publish_notify) {
        bluetooth_hid_publish_notify->remove();
        OSSafeReleaseNULL(bluetooth_hid_publish_notify);
    }
    
    if (bluetooth_hid_terminate_notify) {
        bluetooth_hid_terminate_notify->remove();
        OSSafeReleaseNULL(bluetooth_hid_terminate_notify);
    }

    OSSafeReleaseNULL(attached_hid_pointer_devices);
}

void VoodooI2CMultitouchHIDEventDriver::notificationHIDAttachedHandlerGated(IOService * newService, IONotifier * notifier) {
    char path[256];
    int len = 255;
    memset(path, 0, len);
    newService->getPath(path, &len, gIOServicePlane);
    
    if (notifier == usb_hid_publish_notify) {
        IORegistryEntry* hid_child = OSDynamicCast(IORegistryEntry, newService->getChildEntry(gIOServicePlane));
        
        if (!hid_child)
            return;

        OSNumber* primary_usage_page = OSDynamicCast(OSNumber, hid_child->getProperty(kIOHIDPrimaryUsagePageKey));
        OSNumber* primary_usage= OSDynamicCast(OSNumber, hid_child->getProperty(kIOHIDPrimaryUsageKey));
        
        if (primary_usage_page == nullptr || primary_usage == nullptr)
            return;
        
        // ignore touchscreens

        if (primary_usage_page->unsigned8BitValue() != kHIDPage_Digitizer && primary_usage->unsigned8BitValue() != kHIDUsage_Dig_TouchScreen) {
            attached_hid_pointer_devices->setObject(newService);
            IOLog("%s: USB pointer HID device published: %s, # devices: %d\n", getName(), path, attached_hid_pointer_devices->getCount());
        }
    }
    
    if (notifier == usb_hid_terminate_notify) {
        attached_hid_pointer_devices->removeObject(newService);
        IOLog("%s: USB pointer HID device terminated: %s, # devices: %d\n", getName(), path, attached_hid_pointer_devices->getCount());
    }
    
    if (notifier == bluetooth_hid_publish_notify) {
        // Filter on specific CoD (Class of Device) bluetooth devices only
        OSNumber* propDeviceClass = OSDynamicCast(OSNumber, newService->getProperty("ClassOfDevice"));
        
        if (propDeviceClass != NULL) {
            long classOfDevice = propDeviceClass->unsigned32BitValue();
            
            long deviceClassMajor = (classOfDevice & 0x1F00) >> 8;
            long deviceClassMinor = (classOfDevice & 0xFF) >> 2;
            
            if (deviceClassMajor == kBluetoothDeviceClassMajorPeripheral) { // Bluetooth peripheral devices
                long deviceClassMinor1 = (deviceClassMinor) & 0x30;
                long deviceClassMinor2 = (deviceClassMinor) & 0x0F;
                
                if (deviceClassMinor1 == kBluetoothDeviceClassMinorPeripheral1Pointing || // Seperate pointing device
                    deviceClassMinor1 == kBluetoothDeviceClassMinorPeripheral1Combo) // Combo bluetooth keyboard/touchpad
                {
                    if (deviceClassMinor2 == kBluetoothDeviceClassMinorPeripheral2Unclassified || // Mouse
                        deviceClassMinor2 == kBluetoothDeviceClassMinorPeripheral2DigitizerTablet || // Magic Touchpad
                        deviceClassMinor2 == kBluetoothDeviceClassMinorPeripheral2DigitalPen) // Wacom Tablet
                    {
                        attached_hid_pointer_devices->setObject(newService);
                        IOLog("%s: Bluetooth pointer HID device published: %s, # devices: %d\n", getName(), path, attached_hid_pointer_devices->getCount());
                    }
                }
            }
        }
    }
    
    if (notifier == bluetooth_hid_terminate_notify) {
        attached_hid_pointer_devices->removeObject(newService);
        IOLog("%s: Bluetooth pointer HID device terminated: %s, # devices: %d\n", getName(), path, attached_hid_pointer_devices->getCount());
    }
    
    if (notifier == usb_hid_publish_notify || notifier == bluetooth_hid_publish_notify) {
        if (ignore_mouse && attached_hid_pointer_devices->getCount() > 0) {
            // One or more USB or Bluetooth pointer devices attached, disable trackpad
            ignore_all = true;
        }
    }
    
    if (notifier == usb_hid_terminate_notify || notifier == bluetooth_hid_terminate_notify) {
        if (ignore_mouse && attached_hid_pointer_devices->getCount() == 0) {
            // No USB or bluetooth pointer devices attached, re-enable trackpad
            ignore_all = false;
        }
    }
}

bool VoodooI2CMultitouchHIDEventDriver::notificationHIDAttachedHandler(void * refCon, IOService * newService, IONotifier * notifier) {
    command_gate->runAction((IOCommandGate::Action)OSMemberFunctionCast(
                            IOCommandGate::Action, this,
                            &VoodooI2CMultitouchHIDEventDriver::notificationHIDAttachedHandlerGated),
                            newService, notifier);

    return true;
}
