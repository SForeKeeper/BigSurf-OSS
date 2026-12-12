// Precision-touchpad report policy after a Flex reattach (#74).
#include "../../BigSurfaceHIDDriver/BigSurfaceHIDDriver/TouchpadRecovery.hpp"
#include <cassert>
#include <cstdio>

using R = TypeCover::TouchpadRecovery;
static const uint64_t ms = 1000000ULL, s = 1000000000ULL;

// Mirrors VoodooI2CPrecisionTouchpadHIDEventDriver's state around the policy.
struct Pad {
    bool ready {false}, configuring {false}, failed {false}, retried {false};
    uint64_t lastTouch {0}, lastRetry {0}, startedAt {0};
    unsigned writes {0}, reprobes {0}, delivered {0}, dropped {0};
    void request(uint64_t) { ready = false; configuring = true; failed = false; ++writes; }
    void complete(bool ok) { configuring = false; ready = ok; failed = !ok; }
    void cancel() { ready = configuring = failed = false; }
    void start(uint64_t now) { startedAt = now; request(now); }
    void report(uint64_t now, bool touch) {
        R::Action action = R::onReport(ready, configuring, failed, touch, true, now, lastTouch, lastRetry, retried, startedAt);
        switch (action) {
        case R::Action::Deliver: lastTouch = now; ++delivered; return;
        case R::Action::Drop: ++dropped; return;
        case R::Action::ReconfigureAndReprobe: ++reprobes; /* fall through */
        case R::Action::Reconfigure: lastRetry = now; retried = true; request(now); return;
        }
    }
};

int main() {
    // Cold boot: configure succeeds, touch reports are delivered.
    Pad pad;
    pad.start(100 * s);
    pad.report(100 * s + 10 * ms, true);
    assert(pad.dropped == 1 && pad.writes == 1); // still configuring: dropped, no retry
    pad.complete(true);
    pad.report(101 * s, true);
    assert(pad.delivered == 1);

    // Early mouse-mode fallback (known Flex behaviour after its first write):
    // re-send the mode only.
    pad.report(102 * s, false);
    assert(pad.writes == 2 && pad.reprobes == 0);
    pad.complete(true);
    pad.report(102 * s + 100 * ms, false); // still mouse within the retry interval
    assert(pad.writes == 2);

    // Reattach without a KIP signal: the configured pad sends mouse reports
    // long after start -> re-send mode and request a full re-probe.
    pad.report(200 * s, false);
    assert(pad.writes == 3 && pad.reprobes == 1);
    pad.complete(true);
    pad.report(200 * s + 200 * ms, true);
    assert(pad.delivered == 2);
    pad.report(200 * s + 400 * ms, false); // a mouse report right after a touch is not a fallback
    assert(pad.writes == 3 && pad.dropped == 3);

    // Mode write fails (cover not ready yet). Before this fix the pad stayed
    // gated forever; now its next report retries, at most once a second.
    Pad racing;
    racing.start(300 * s);
    racing.complete(false);
    racing.report(300 * s + 500 * ms, false);
    assert(racing.writes == 2 && racing.reprobes == 0);
    racing.complete(false);
    racing.report(300 * s + 900 * ms, false); // within 1 s of the retry
    assert(racing.writes == 2);
    racing.report(301 * s + 600 * ms, true);
    assert(racing.writes == 3);
    racing.complete(true);
    racing.report(301 * s + 700 * ms, true);
    assert(racing.delivered == 1); // touchpad reconfigured and delivering

    // Input closed (detach): cancelled configuration never retries itself.
    Pad closed;
    closed.start(400 * s);
    closed.complete(true);
    closed.cancel();
    closed.report(410 * s, false);
    closed.report(420 * s, true);
    assert(closed.writes == 1 && closed.dropped == 2);

    // Fresh children after a re-probe: an immediate fallback is "early" again,
    // so a re-probed cover that keeps falling back cannot request a loop.
    Pad fresh;
    fresh.start(500 * s);
    fresh.complete(true);
    fresh.report(503 * s, false);
    assert(fresh.reprobes == 0 && fresh.writes == 2);

    // Without a contact-count report the pad cannot detect mouse mode.
    assert(R::onReport(true, false, false, false, false, 10 * s, 0, 0, false, 0) == R::Action::Deliver);
    std::puts("touchpad recovery: failed-write retry, early fallback, late fallback re-probe, closed input, no loop passed");
}
