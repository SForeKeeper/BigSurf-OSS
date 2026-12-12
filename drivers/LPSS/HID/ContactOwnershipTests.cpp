// SPDX-License-Identifier: BSD-3-Clause
#include "ContactOwnership.hpp"
#include <assert.h>
#include <stdio.h>
#include <initializer_list>
using namespace BigSurfContact;
static constexpr uint64_t connection = 41;
static const SessionToken token{11, 22};

struct Harness {
    Ownership owner;
    Frame frame;
    uint64_t commandSequence = 0;
    Harness() {
        auto r = owner.setTransport(1, true);
        assert(r.neutralize && !owner.fallbackAllowed());
        assert(owner.acknowledgeNeutral(r.outputGeneration));
        assert(!owner.fallbackAllowed()); // no physical neutral boundary yet
        frame.flags = TrueAllUp;
        frame.header.timestampNs = 100;
        assert(owner.observe(frame).decision == Decision::Accepted);
        assert(owner.fallbackAllowed());
    }
    Command command(Operation operation = Operation::ValidateOutput) {
        Command c;
        c.header.sequence = ++commandSequence;
        c.header.timestampNs = frame.header.timestampNs;
        c.header.transportGeneration = owner.transportGeneration();
        c.operation = operation; c.token = token;
        c.outputGeneration = owner.outputGeneration();
        c.observedFrameSequence = owner.frameSequence();
        return c;
    }
    OwnershipResult claim() { return owner.command(connection, true, command(Operation::Claim)); }
    void claimed() {
        auto r = claim(); assert(r.decision == Decision::Accepted && r.ownerChanged && r.neutralize);
        assert(!owner.fallbackAllowed());
        assert(owner.command(connection, true, command()).decision == Decision::NotReady);
        assert(owner.acknowledgeNeutral(r.outputGeneration));
        assert(owner.command(connection, true, command()).decision == Decision::Accepted);
    }
    OwnershipResult contacts(bool down) {
        ++frame.header.sequence; ++frame.header.timestampNs;
        frame.flags = down ? 0 : TrueAllUp;
        frame.count = down ? 1 : 0;
        frame.contacts[0].id = 77; frame.contacts[0].flags = Tip;
        return owner.observe(frame);
    }
};
static void ownershipAndReplay() {
    Harness h;
    Command claim = h.command(Operation::Claim);
    assert(h.owner.command(0, true, claim).decision == Decision::Unauthorized);
    assert(h.owner.command(connection, false, claim).decision == Decision::Unauthorized);
    h.claimed();
    assert(h.owner.ownerConnection() == connection);
    assert(h.owner.command(99, true, h.command(Operation::Claim)).decision == Decision::Busy);
    Command output = h.command();
    assert(h.owner.command(99, true, output).decision == Decision::Unauthorized);
    auto wrongToken = output; wrongToken.token.high++;
    assert(h.owner.command(connection, true, wrongToken).decision == Decision::Unauthorized);
    assert(h.owner.command(connection, false, output).decision == Decision::Unauthorized);
    assert(h.owner.command(connection, true, output).decision == Decision::Accepted);
    assert(h.owner.command(connection, true, output).decision == Decision::Stale);
    auto oldFrame = h.command(); h.contacts(true);
    assert(h.owner.command(connection, true, oldFrame).decision == Decision::Accepted); // bounded in-flight reply
    auto current = h.command();
    auto oldClock = current; oldClock.header.timestampNs--;
    assert(h.owner.command(connection, true, oldClock).decision == Decision::Stale);
    assert(h.owner.command(connection, true, current).decision == Decision::Accepted);
    auto reordered = h.command(); reordered.observedFrameSequence = oldFrame.observedFrameSequence;
    assert(h.owner.command(connection, true, reordered).decision == Decision::Stale);
    assert(!h.owner.disconnected(99).neutralize && h.owner.ownerConnection() == connection);
    auto death = h.owner.disconnected(connection);
    assert(death.neutralize && death.ownerChanged && death.reason == Reason::OwnerDeath);
    assert(!h.owner.ownerConnection() && !h.owner.fallbackAllowed());
    assert(!h.owner.acknowledgeNeutral(death.outputGeneration - 1));
    assert(h.owner.acknowledgeNeutral(death.outputGeneration));
    assert(!h.owner.fallbackAllowed()); // still physically held, not handed to fallback
    assert(h.owner.command(connection, true, current).decision == Decision::Stale);
    assert(h.claim().decision == Decision::NotNeutral);
    h.contacts(false); assert(h.owner.fallbackAllowed());
    h.claimed(); // fresh ownership epoch, no stale command can pass
}
static void neutralHandoff() {
    Harness h;
    h.contacts(true); assert(h.claim().decision == Decision::NotNeutral);
    h.contacts(false); h.claimed();
    auto released = h.owner.command(connection, true, h.command(Operation::Release));
    assert(released.neutralize && released.ownerChanged && !h.owner.fallbackAllowed());
    assert(h.claim().decision == Decision::NotReady);
    assert(h.owner.acknowledgeNeutral(released.outputGeneration));
    assert(h.owner.fallbackAllowed()); // already known physical all-up; no idle report required
    h.claimed(); h.contacts(true);
    released = h.owner.command(connection, true, h.command(Operation::Release));
    assert(h.owner.acknowledgeNeutral(released.outputGeneration) && !h.owner.fallbackAllowed());
    h.contacts(false); assert(h.owner.fallbackAllowed());
}
static void suppressionAndPen() {
    Harness h; h.claimed(); h.contacts(true);
    ++h.frame.header.sequence; ++h.frame.header.timestampNs;
    h.frame.header.capabilities |= ContactSuppression;
    h.frame.flags = SuppressedPresent; h.frame.count = 0;
    auto r = h.owner.observe(h.frame);
    assert(r.neutralize && r.reason == Reason::Suppression && !h.owner.hardwareNeutral());
    assert(h.owner.acknowledgeNeutral(r.outputGeneration));
    assert(!h.owner.fallbackAllowed());
    h.contacts(true); assert(!h.owner.fallbackAllowed()); // confidence recovery is not a new click
    h.contacts(false); h.claimed();
    r = h.owner.penProximity(true);
    assert(r.neutralize && r.reason == Reason::PenTakeover);
    assert(h.owner.acknowledgeNeutral(r.outputGeneration));
    h.contacts(false); assert(!h.owner.fallbackAllowed());
    r = h.owner.penProximity(false);
    assert(r.neutralize && h.owner.acknowledgeNeutral(r.outputGeneration));
    assert(!h.owner.fallbackAllowed()); // require post-pen neutral, not pre-exit snapshot
    h.contacts(false); assert(h.owner.fallbackAllowed());
    h.claimed(); h.contacts(true);
    ++h.frame.header.sequence; ++h.frame.header.timestampNs;
    h.frame.count = 0; h.frame.flags = 0;
    r = h.owner.observe(h.frame);
    assert(r.neutralize && r.reason == Reason::NeutralUnknown && !h.owner.hardwareNeutral());
}
static void discontinuities() {
    for (Reason reason : {Reason::Overflow, Reason::Malformed, Reason::ContactReplacement,
                          Reason::TransportChange, Reason::DeviceRemoval}) {
        Harness h; h.claimed(); h.contacts(true);
        Command old = h.command();
        auto r = h.owner.cancel(reason);
        assert(r.neutralize && r.ownerChanged && r.reason == reason);
        assert(h.owner.command(connection, true, old).decision == Decision::Stale);
        assert(h.owner.acknowledgeNeutral(r.outputGeneration));
        assert(!h.owner.fallbackAllowed());
        h.contacts(false); assert(h.owner.fallbackAllowed());
    }
    Harness h; h.claimed();
    h.frame.header.sequence += 2; ++h.frame.header.timestampNs;
    auto r = h.owner.observe(h.frame);
    assert(r.neutralize && r.reason == Reason::SequenceGap && !h.owner.fallbackAllowed());
    assert(h.owner.acknowledgeNeutral(r.outputGeneration) && h.owner.fallbackAllowed());
    h.claimed();
    auto staleFrame = h.frame;
    assert(h.owner.observe(staleFrame).decision == Decision::Stale && h.owner.ownerConnection() == connection);
    staleFrame.header.transportGeneration = 2; staleFrame.header.sequence++;
    assert(h.owner.observe(staleFrame).decision == Decision::Stale); // only lifecycle code changes generation
    r = h.owner.setTransport(2, true);
    assert(r.neutralize && r.ownerChanged);
    assert(h.owner.acknowledgeNeutral(r.outputGeneration) && !h.owner.fallbackAllowed());
    assert(h.owner.observe(h.frame).decision == Decision::Stale);
    h.frame.header.transportGeneration = 2; h.frame.header.sequence = 1;
    assert(h.owner.observe(h.frame).decision == Decision::Accepted && h.owner.fallbackAllowed());
    h.claimed();
    r = h.owner.setTransport(2, false);
    assert(r.neutralize && r.reason == Reason::DeviceRemoval);
    assert(h.owner.observe(h.frame).decision == Decision::NotReady);
    r = h.owner.setTransport(2, true);
    assert(r.neutralize && h.owner.acknowledgeNeutral(r.outputGeneration));
    assert(h.owner.observe(h.frame).decision == Decision::Stale); // reavailability cannot replay all-up
    assert(!h.owner.fallbackAllowed());
    h.contacts(false); h.claimed();
    ++h.frame.header.sequence; h.frame.header.timestampNs--;
    r = h.owner.observe(h.frame);
    assert(r.decision == Decision::Invalid && r.neutralize && r.reason == Reason::Malformed);
}
static void sessionAndMalformed() {
    Harness h; h.claimed();
    auto r = h.owner.sessionLost();
    assert(r.neutralize && r.reason == Reason::SessionLoss && !h.owner.ownerConnection());
    assert(h.owner.acknowledgeNeutral(r.outputGeneration) && h.owner.fallbackAllowed());
    h.claimed();
    Command malformed = h.command(); malformed.token = {};
    assert(h.owner.command(connection, true, malformed).decision == Decision::Invalid);
    assert(h.owner.ownerConnection() == connection); // bad caller does not revoke somebody else's lease
    h.frame.count = maxContacts + 1;
    r = h.owner.observe(h.frame);
    assert(r.decision == Decision::Invalid && r.neutralize && !h.owner.ownerConnection());
    assert(h.owner.cancel(Reason::None).decision == Decision::Invalid);
    assert(h.owner.cancel(Reason(65535)).decision == Decision::Invalid);
}
static void boundedReplyWindow() {
    Harness h; h.claimed(); h.contacts(true);
    auto pending = h.command();
    for (unsigned i = 0; i < historyDepth - 1; ++i) h.contacts(true);
    assert(h.owner.command(connection, true, pending).decision == Decision::Accepted);
    auto latest = h.command();
    latest.observedFrameSequence = pending.observedFrameSequence;
    h.contacts(true);
    assert(h.owner.command(connection, true, latest).decision == Decision::Stale);
    // A release does not need a fresh snapshot: it only cancels authority/output.
    latest.operation = Operation::Release;
    auto r = h.owner.command(connection, true, latest);
    assert(r.decision == Decision::Accepted && r.neutralize);
}
static void wrapFailsClosed() {
    Ownership owner(UINT64_MAX);
    auto r = owner.setTransport(1, true);
    assert(r.decision == Decision::Exhausted && r.neutralize && r.outputGeneration == UINT64_MAX);
    assert(!owner.acknowledgeNeutral(r.outputGeneration) && !owner.fallbackAllowed());
    Frame f; f.flags = TrueAllUp;
    assert(owner.observe(f).decision == Decision::Exhausted);
    assert(owner.setTransport(2, true).decision == Decision::Exhausted);
    Ownership invalid(0);
    assert(invalid.setTransport(1, true).decision == Decision::Exhausted);
}
int main() {
    ownershipAndReplay(); neutralHandoff(); suppressionAndPen(); discontinuities();
    sessionAndMalformed(); boundedReplyWindow(); wrapFailsClosed();
    puts("PASS contact ownership: exclusive authenticated connection binding, sink cleanup barrier, neutral handoff, replay fences, death/session/pen/loss cancellation");
}
