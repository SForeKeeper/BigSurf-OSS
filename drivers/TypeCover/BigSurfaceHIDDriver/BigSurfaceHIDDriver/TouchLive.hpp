// #403: the live touch readout (MultitouchLive): when the event path
// publishes it, and the touch-down/lift transitions it carries.
#pragma once

namespace TypeCover {

// Publish at most every kIntervalMs, and at once when the contact count or any
// contact's tip state changes, so a lift or a new touch is never hidden by the
// rate limit. tipMask holds one bit per contact (bit i = contact i touching).
struct TouchLiveGate {
    static constexpr unsigned long long kIntervalMs = 50;
    bool published = false;
    unsigned long long last_ms = 0;
    unsigned count = 0;
    unsigned tipMask = 0;

    bool onFrame(unsigned long long now_ms, unsigned newCount, unsigned newTipMask) {
        const bool changed = !published || newCount != count || newTipMask != tipMask;
        if (!changed && now_ms - last_ms < kIntervalMs)
            return false;
        published = true;
        last_ms = now_ms;
        count = newCount;
        tipMask = newTipMask;
        return true;
    }
};

struct TouchTransition {
    unsigned id;
    bool down;
    unsigned long long ms;
    unsigned long long frame;
};

// The last kSize touch-down and lift transitions, per contact slot, so a
// contact shorter than one poll of the viewer still shows. A slot whose id
// changes while touching is a lift of the old id and a touch of the new one;
// a slot that leaves the frame while touching lifts with its last id.
struct TouchLiveRing {
    static constexpr unsigned kSlots = 8;
    static constexpr unsigned kSize = 8;
    unsigned prevMask = 0;
    unsigned prevId[kSlots] = {};
    TouchTransition ring[kSize] = {};
    unsigned next = 0;
    unsigned count = 0;

    void record(unsigned id, bool down, unsigned long long ms, unsigned long long frame) {
        ring[next] = {id, down, ms, frame};
        next = (next + 1) % kSize;
        if (count < kSize)
            ++count;
    }
    // ids[i] and bit i of tipMask describe slot i for i < contacts.
    void onFrame(unsigned long long ms, unsigned long long frame, unsigned contacts,
                 const unsigned* ids, unsigned tipMask) {
        for (unsigned i = 0; i < kSlots; i++) {
            const bool was = (prevMask >> i) & 1;
            const bool now = i < contacts && ((tipMask >> i) & 1);
            if (was && (!now || ids[i] != prevId[i]))
                record(prevId[i], false, ms, frame);
            if (now && (!was || ids[i] != prevId[i]))
                record(ids[i], true, ms, frame);
            if (now)
                prevId[i] = ids[i];
            prevMask = now ? (prevMask | (1U << i)) : (prevMask & ~(1U << i));
        }
    }
    // Oldest first.
    const TouchTransition& at(unsigned i) const {
        return ring[(next + kSize - count + i) % kSize];
    }
};

}  // namespace TypeCover
