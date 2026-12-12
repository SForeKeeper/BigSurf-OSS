// HID contact confidence and native palm preservation (#403/#603).
#pragma once

namespace TypeCover {

// Numeric HID Digitizers usages: the SDK calls Confidence "TouchValid".
// Keep it distinct from DataValid/Quality and retain those legacy semantics.
struct TouchContactValidity {
    enum Usage : unsigned { Quality = 0x36, DataValid = 0x37, Confidence = 0x47 };
    bool valid = true;
    bool palm = false;

    void update(unsigned usage, bool value, bool finger) {
        if (usage == Confidence && finger)
            palm = !value;
        else if (usage == Confidence || usage == DataValid || usage == Quality)
            valid = value;
    }
};

template <typename Source, typename Destination, typename FingerType>
void setNativeContactState(Source& source, Destination& destination,
                           unsigned index, FingerType firstFinger, FingerType palm) {
    destination.fingerType = source.is_palm ? palm :
        static_cast<FingerType>(firstFinger + (index % 4));
    destination.isValid = source.is_valid;
    destination.isTransducerActive = source.tip_switch.value();
}

// The native bridge may nominate a thumb for 4F gestures or a click, but a
// confidence-demoted palm must reach VoodooInput as a palm, never as a thumb.
// Operates directly on the production VoodooInput transducers.
template <typename Transducer, typename FingerType>
void classifyThumb(Transducer* transducers, unsigned count, bool button,
                   FingerType palm, FingerType thumb) {
    unsigned valid = 0;
    for (unsigned i = 0; i < count; ++i)
        if (transducers[i].isValid && transducers[i].fingerType != palm)
            ++valid;
    if (valid < 4 && !button)
        return;

    int thumb_index = -1;
    unsigned y_max = 0;
    for (unsigned i = 0; i < count; ++i) {
        const auto& t = transducers[i];
        if (t.isValid && t.fingerType != palm && t.currentCoordinates.y >= y_max) {
            y_max = t.currentCoordinates.y;
            thumb_index = static_cast<int>(i);
        }
    }
    if (thumb_index >= 0)
        transducers[thumb_index].fingerType = thumb;
}

// #403: the time stamp of each frame handed to the emulated Magic Trackpad 2
// comes from the pad's own Scan Time (Digitizers 0x56, 100 us units), as in
// Linux hid-multitouch mt_compute_timestamp: the previous frame's time plus
// the scan delta (modulo the field's range), resynced to the arrival time
// after a gap of more than resyncTicks. The simulator turns it into the MT2
// frame's millisecond clock (VoodooInputSimulatorDevice.cpp:66-78). Over
// Bluetooth LE the Flex queues reports between connection events, so the
// touch-down frame and the frame after it arrive within the same millisecond
// and MT2 got two frames with one time stamp; the wired cover's reports
// arrive one 8 ms scan apart. Without a Scan Time the arrival time is used.
// Times are in host ticks; the caller sets ticks per 100 us.
class TouchFrameClock {
public:
    void configure(unsigned long long ticksPerScanUnit, unsigned long long resync, unsigned scanRange) {
        unit = ticksPerScanUnit;
        resyncTicks = resync;
        range = scanRange ? scanRange : 0x10000;
        valid = false;
    }

    unsigned long long frame(unsigned long long arrival, bool hasScan, unsigned scan) {
        if (!hasScan || !unit) {
            valid = false;
            if (arrival > last) last = arrival;
            return last;
        }
        scan %= range;
        const unsigned long long maxDrift = resyncTicks / 10;
        bool resync = !valid || arrival < lastArrival || arrival - lastArrival > resyncTicks;
        unsigned long long scanDelta = 0;
        if (!resync) {
            const unsigned long long arrivalDelta = arrival - lastArrival;
            scanDelta = ((static_cast<unsigned long long>(scan) + range - lastScan) % range) * unit;
            resync = scanDelta > arrivalDelta + maxDrift ||
                     last + scanDelta > arrival + maxDrift ||
                     arrival > last + scanDelta + maxDrift;
        }
        if (resync || scanDelta == 0) {
            valid = true;
            last = arrival > last ? arrival : last + unit;
        } else {
            last += scanDelta;
        }
        lastArrival = arrival;
        lastScan = scan;
        return last;
    }

private:
    unsigned long long unit = 0;
    unsigned long long resyncTicks = 0;
    unsigned range = 0x10000;
    bool valid = false;
    unsigned long long last = 0;
    unsigned long long lastArrival = 0;
    unsigned lastScan = 0;
};

} // namespace TypeCover
