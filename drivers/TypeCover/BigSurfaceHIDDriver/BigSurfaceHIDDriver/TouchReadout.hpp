#ifndef BIGSURF_TOUCH_READOUT_HPP
#define BIGSURF_TOUCH_READOUT_HPP
#include <stdint.h>
namespace TypeCover {
// #403/#603 readout for the Flex touchpad stall over Bluetooth, which starts
// at a new contact (a touch-down after a lift or a second finger landing).
// Each forwarded frame is classified by its own clock time:
// - down: the first frame with a touching contact after a frame with none;
// - add: a frame with more touching contacts than the previous one;
// - silence: a frame more than kSilenceMS after the previous one, whatever
//   that frame held (a lift report is a frame with no touching contact).
// A down or add event also records how long the frame after it took (next
// ms, 0 while none has come). Events keep the frame before and the frame
// itself, and how many reports of other report IDs (the mouse collection,
// vendor reports) arrived between the two.
struct TouchFrame {
    uint64_t ms;      // host uptime of the frame
    uint8_t touching; // contacts with the tip switch on
    uint16_t bits;    // tip0 * 1000 + valid0 * 100 + tip1 * 10 + valid1
    uint8_t buttons;  // primary | secondary << 1
    uint16_t scan;    // the pad's Scan Time (0x0D:0x56), raw
    bool valid;
};
struct TouchEvent {
    uint64_t ms;
    uint8_t kind;
    uint64_t delay_ms; // since the frame before
    uint64_t next_ms;  // to the frame after (down/add; 0: not yet)
    TouchFrame before, after;
    uint32_t other_reports;
};
class TouchReadout {
public:
    enum Kind : uint8_t { kDown, kAdd, kSilence };
    static const uint64_t kSilenceMS = 500;
    static const uint64_t kSilenceMaxMS = 30000;
    static const uint32_t kTouchRing = 16;
    static const uint32_t kSilenceRing = 8;
    struct Result {
        bool touchEvent;      // the touch ring changed
        bool silenceEvent;    // the silence ring changed
        bool newContactStall; // the frame after a down/add came late
        bool nextFilled;      // a down/add event got its next ms
    };
    uint64_t downs = 0, adds = 0, newContactStalls = 0;
    uint64_t silences = 0, silencesAfterLift = 0, silencesInContact = 0, maxSilenceMS = 0;

    void noteOtherReport() { ++other_; }

    Result onFrame(TouchFrame f) {
        Result r = {false, false, false, false};
        f.valid = true;
        if (pendingNext_) {
            TouchEvent& e = touch_[pendingIndex_];
            e.next_ms = f.ms - e.ms;
            pendingNext_ = false;
            r.nextFilled = true;
            if (e.next_ms > kSilenceMS) {
                ++newContactStalls;
                r.newContactStall = r.touchEvent = true;
            }
        }
        const uint64_t delay = last_.valid ? f.ms - last_.ms : 0;
        if (last_.valid && delay > kSilenceMS && delay < kSilenceMaxMS) {
            ++silences;
            if (last_.touching)
                ++silencesInContact;
            else
                ++silencesAfterLift;
            if (delay > maxSilenceMS)
                maxSilenceMS = delay;
            silence_[silenceNext_] = TouchEvent{f.ms, kSilence, delay, 0, last_, f, other_};
            silenceNext_ = (silenceNext_ + 1) % kSilenceRing;
            if (silenceCount_ < kSilenceRing)
                ++silenceCount_;
            r.silenceEvent = true;
        }
        const uint8_t before = last_.valid ? last_.touching : 0;
        if (f.touching > before) {
            const uint8_t kind = before ? kAdd : kDown;
            if (before)
                ++adds;
            else
                ++downs;
            pendingIndex_ = touchNext_;
            touch_[touchNext_] = TouchEvent{f.ms, kind, delay, 0, last_, f, other_};
            touchNext_ = (touchNext_ + 1) % kTouchRing;
            if (touchCount_ < kTouchRing)
                ++touchCount_;
            pendingNext_ = true;
            r.touchEvent = true;
        }
        last_ = f;
        other_ = 0;
        return r;
    }
    // Oldest first.
    uint32_t touchCount() const { return touchCount_; }
    const TouchEvent& touch(uint32_t i) const { return touch_[(touchNext_ + kTouchRing - touchCount_ + i) % kTouchRing]; }
    uint32_t silenceCount() const { return silenceCount_; }
    const TouchEvent& silence(uint32_t i) const {
        return silence_[(silenceNext_ + kSilenceRing - silenceCount_ + i) % kSilenceRing];
    }

private:
    TouchFrame last_ = {};
    uint32_t other_ = 0;
    TouchEvent touch_[kTouchRing] = {};
    uint32_t touchNext_ = 0, touchCount_ = 0, pendingIndex_ = 0;
    bool pendingNext_ = false;
    TouchEvent silence_[kSilenceRing] = {};
    uint32_t silenceNext_ = 0, silenceCount_ = 0;
};
}
#endif
