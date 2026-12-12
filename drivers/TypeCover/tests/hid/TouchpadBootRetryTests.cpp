// #635: a Flex attached through a boot answers the touchpad's descriptor read
// with an empty slice; the driver retries through the hub's reattach pass.
#include "../../BigSurfaceHIDDriver/BigSurfaceHIDDriver/TouchpadBootRetry.hpp"
#include "../../BigSurface/BigSurface/BigSurface/SurfaceSerialHub/SamFraming.hpp"
#include <cassert>
#include <cstdio>
#include <vector>

using Retry = TypeCover::TouchpadBootRetry;
static const size_t kHeader = 10, kSliceMax = 0x76, kDescriptor = 9;

// One reply to the 9-byte HID descriptor read, classified as
// SurfaceHIDNub::getData classifies it.
struct Reply { bool transportOk; uint32_t offset, length; size_t received; };
static const Reply kEmpty {true, 0, 0, kHeader};             // the Flex at boot
static const Reply kGood {true, 0, kDescriptor, kHeader + kDescriptor};
static const Reply kTimeout {false, 0, 0, 0};

// The attach as the driver sees it: published, or failed with/without the
// empty-slice signature recorded by the nub.
static bool attach(const Reply& reply, bool& empty) {
    empty = false;
    if (!reply.transportOk) return false;
    BigSurfSAM::DescriptorSlice slice = BigSurfSAM::descriptorSlice(0, reply.offset, reply.length, kDescriptor,
        kSliceMax, reply.received - kHeader);
    empty = BigSurfSAM::emptySliceReply(true, reply.received, kHeader, reply.length, slice.check);
    return slice.ok && slice.offset + slice.copy == kDescriptor;
}

struct Run { unsigned attempts, retries; uint32_t waitedMs; bool published; };
// Boot attempt, then every timer expiry asks for the reattach pass, whose
// reopen attempts the touchpad again (SurfaceHIDDriver::message).
static Run run(const std::vector<Reply>& replies, bool hubRefuses = false) {
    Retry retry;
    Run result {0, 0, 0, false};
    size_t next = 0;
    for (;;) {
        bool empty = false;
        const Reply& reply = replies[next < replies.size() ? next : replies.size() - 1];
        ++next;
        ++result.attempts;
        result.published = attach(reply, empty);
        uint32_t delay = retry.afterAttempt(result.published, empty);
        if (!delay) break;
        result.waitedMs += delay;
        if (!retry.fire()) break;
        if (hubRefuses) { retry.refused(); assert(!retry.fire()); break; }
    }
    result.retries = retry.retries;
    return result;
}

int main() {
    // The fault itself: header only, length 0, no progress.
    bool empty = false;
    assert(!attach(kEmpty, empty) && empty);
    assert(attach(kGood, empty) && !empty);
    assert(!attach(kTimeout, empty) && !empty);

    // A Type Cover answers first time: no retry is armed.
    Run cover = run({kGood});
    assert(cover.published && cover.attempts == 1 && cover.retries == 0 && cover.waitedMs == 0);

    // Empty slice at boot, a good descriptor on retry N.
    for (unsigned n = 1; n <= Retry::kMaximum; ++n) {
        std::vector<Reply> replies(n, kEmpty);
        replies.push_back(kGood);
        Run flex = run(replies);
        assert(flex.published && flex.attempts == n + 1 && flex.retries == n);
        const uint32_t waited[] = {0, 1000, 6000, 21000};
        assert(flex.waitedMs == waited[n]);
    }

    // A cover that never answers: three retries over 21 s, then nothing more.
    Run dead = run({kEmpty});
    assert(!dead.published && dead.attempts == Retry::kMaximum + 1 && dead.retries == Retry::kMaximum);
    assert(dead.waitedMs == 21000);
    Retry spent;
    for (unsigned i = 0; i < Retry::kMaximum; ++i) { assert(spent.afterAttempt(false, true)); assert(spent.fire()); }
    assert(spent.afterAttempt(false, true) == 0 && !spent.fire());

    // Other failures are not the Flex fault: no retry.
    Run timeout = run({kTimeout});
    assert(!timeout.published && timeout.attempts == 1 && timeout.retries == 0);

    // A hub that refuses the pass ends the retries.
    Run refused = run({kEmpty}, true);
    assert(refused.retries == 1 && refused.attempts == 1);

    // A timer that expires after a success (a reattach got there first) does nothing.
    Retry raced;
    assert(raced.afterAttempt(false, true) == 1000);
    assert(raced.afterAttempt(true, false) == 0 && !raced.fire());

    // An empty slice after a later reattach uses only what is left of the bound.
    Retry later;
    assert(later.afterAttempt(false, true) && later.fire());
    assert(later.afterAttempt(true, false) == 0);
    assert(later.afterAttempt(false, true) == 5000 && later.fire() && later.retries == 2);

    std::puts("TouchpadBootRetryTests: pass");
    return 0;
}
