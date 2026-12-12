#include "../../BigSurface/BigSurface/BigSurface/SurfaceSerialHub/SamFraming.hpp"
#include "../../BigSurface/BigSurface/BigSurface/SurfaceSerialHub/CoverLifecycle.hpp"
#include <cassert>
#include <cstdio>
#include <initializer_list>
// Typed, bounded scripts exercise production local retry/completion primitives.
// Wire ACKs carry only an eight-bit sequence; these local epoch tests do not
// prove rejection of a delayed duplicate after wire sequence reuse.
enum class Event { TransmitDeadline, NAK, ACK, Cancel, StaleACK };
struct Fixture {
    BigSurfSAM::RetryBudget retry;
    BigSurfSAM::ReplyState reply;
    unsigned transmissions {0};
    bool timeout {false};
    Fixture() { reply.begin(7); }
    void consume(Event event) {
        if (reply.terminal()) return;
        switch (event) {
        case Event::NAK:
        case Event::TransmitDeadline:
            if (retry.take()) ++transmissions;
            else { timeout = true; reply.cancel(); }
            break;
        case Event::ACK: reply.complete(7); break;
        case Event::StaleACK: assert(!reply.complete(6)); break;
        case Event::Cancel: reply.cancel(); break;
        }
    }
    void run(std::initializer_list<Event> script) { for (Event event : script) consume(event); }
};
int main() {
    Fixture success; success.run({Event::TransmitDeadline, Event::ACK, Event::ACK});
    assert(success.transmissions == 1 && success.reply.state == BigSurfSAM::ReplyState::Received);
    Fixture nak; nak.run({Event::TransmitDeadline, Event::NAK, Event::NAK, Event::NAK, Event::ACK});
    assert(nak.transmissions == 3 && nak.timeout && nak.reply.state == BigSurfSAM::ReplyState::Cancelled);
    Fixture timeout; timeout.run({Event::TransmitDeadline, Event::TransmitDeadline, Event::TransmitDeadline, Event::TransmitDeadline});
    assert(timeout.transmissions == 3 && timeout.timeout);
    Fixture cancel; cancel.run({Event::TransmitDeadline, Event::Cancel, Event::ACK});
    assert(cancel.transmissions == 1 && cancel.reply.state == BigSurfSAM::ReplyState::Cancelled);
    Fixture stale; stale.run({Event::StaleACK, Event::TransmitDeadline, Event::ACK});
    assert(stale.reply.state == BigSurfSAM::ReplyState::Received && stale.transmissions == 1);
    // Partial restoration cannot publish readiness; a later bounded retry can.
    for (unsigned failure = 0; failure < 4; ++failure) {
        BigSurfSAM::ResumeRecovery recovery; bool suspended = true; unsigned published = 0;
        assert(!recovery.recover(suspended, []() { return true; },[&]() { for (unsigned stage=0; stage<4; ++stage) if (stage == failure) return false; return true; }, [&]() { ++published; }));
        assert(suspended && published == 0 && recovery.retryDelayMs() == 1000);
        assert(recovery.recover(suspended, []() { return true; },[]() { return true; }, [&]() { ++published; }));
        assert(!suspended && published == 1);
    }
    std::puts("ACK fixtures: success, duplicate, NAK budget, timeout, cancel, stale epoch; PM partial failures passed");
}
