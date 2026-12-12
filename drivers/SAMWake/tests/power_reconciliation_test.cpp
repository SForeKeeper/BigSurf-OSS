#include "../PowerReconciliation.hpp"
#include "../../TypeCover/BigSurface/BigSurface/BigSurface/SurfaceSerialHub/CoverLifecycle.hpp"
#include <cassert>
#include <cstdio>
using BigSurfSAMWake::PowerReconciliation;
using BigSurfSAM::GPIORecoveryAction;
// Production intent epochs + hub admission policy. Fake operations count the
// effects; this does not execute IOKit scheduling or the physical UART.
struct Fixture {
    PowerReconciliation intent;
    uint64_t bindingToken {0};
    bool current {true}, gpioRequested {false}, ownOn {true}, ownPending {false};
    bool suspended {false};
    unsigned restores {0}, acks {0}, preparations {0};
    void prepare() {
        intent.cancel();
        prepareHub();
    }
    void prepareHub() {
        if (!suspended) gpioRequested = ownOn;
        suspended = true; ++preparations;
    }
    void beginBinding() { current = true; bindingToken = intent.beginBinding(); }
    void finishBinding() { intent.finishBinding(bindingToken); }
    void bind() { beginBinding(); finishBinding(); }
    void on() { intent.request(); }
    void lose() { current = false; intent.unbind(); }
    void worker(bool retainedACK, bool ackIsCurrent) {
        if (retainedACK && ackIsCurrent && current) prepareHub();
        if (retainedACK) ++acks; // Unconditional, independent ACK ownership.
        if (!current || !intent.admitted()) return;
        uint64_t token = intent.requested;
        GPIORecoveryAction action = BigSurfSAM::gpioRecoveryAction(gpioRequested, ownOn, ownPending);
        if (action == GPIORecoveryAction::WaitForOwnPM) return;
        if (action == GPIORecoveryAction::Restore) {
            suspended = false; gpioRequested = false; ++restores;
        } else gpioRequested = false;
        intent.complete(token);
    }
};
int main() {
    // A previously queued worker can run while interest registration is still
    // pending. Neither the bind hint nor a synchronous on may restore UART.
    Fixture registrationOff;
    registrationOff.prepare(); registrationOff.beginBinding(); registrationOff.worker(false, false);
    assert(registrationOff.restores == 0 && registrationOff.intent.pending());
    registrationOff.intent.cancel(); registrationOff.worker(true, true);
    assert(registrationOff.suspended && registrationOff.restores == 0 && registrationOff.acks == 1);
    registrationOff.finishBinding(); registrationOff.worker(false, false);
    assert(registrationOff.suspended && !registrationOff.intent.pending());
    Fixture registrationOn;
    registrationOn.prepare(); registrationOn.beginBinding();
    registrationOn.worker(false, false); registrationOn.on();
    registrationOn.worker(false, false);
    assert(registrationOn.restores == 0 && registrationOn.suspended);
    registrationOn.finishBinding(); registrationOn.worker(false, false);
    assert(registrationOn.restores == 1 && !registrationOn.suspended);
    Fixture registrationLost;
    registrationLost.prepare(); registrationLost.beginBinding();
    registrationLost.worker(false, false); registrationLost.lose();
    registrationLost.finishBinding(); registrationLost.worker(false, false);
    assert(registrationLost.restores == 0 && !registrationLost.intent.pending() && !registrationLost.intent.bindingReady);
    Fixture registrationStopped;
    registrationStopped.prepare(); registrationStopped.beginBinding();
    registrationStopped.worker(false, false); registrationStopped.intent.stop();
    registrationStopped.finishBinding(); registrationStopped.worker(true, true);
    assert(registrationStopped.restores == 0 && registrationStopped.acks == 1);
    assert(!registrationStopped.intent.admitted());
    Fixture replacement;
    replacement.prepare(); replacement.lose(); replacement.bind(); replacement.on();
    replacement.worker(true, false); // Old-provider ACK plus new current on hint.
    assert(replacement.acks == 1 && replacement.restores == 1 && !replacement.suspended);
    replacement.worker(false, false); replacement.on(); replacement.worker(false, false);
    assert(replacement.restores == 1 && !replacement.intent.pending());
    Fixture both;
    both.bind(); both.intent.cancel(); both.on(); both.worker(true, true);
    assert(both.acks == 1 && both.restores == 1 && !both.suspended);
    Fixture lostBeforeDidOn;
    lostBeforeDidOn.prepare(); lostBeforeDidOn.lose(); lostBeforeDidOn.worker(true, false);
    assert(lostBeforeDidOn.suspended && lostBeforeDidOn.acks == 1);
    lostBeforeDidOn.bind(); lostBeforeDidOn.worker(false, false); // No did-on callback required.
    assert(lostBeforeDidOn.restores == 1 && !lostBeforeDidOn.suspended);
    Fixture ownOff;
    ownOff.prepare(); ownOff.ownOn = false; ownOff.lose(); ownOff.bind();
    ownOff.worker(true, false);
    assert(ownOff.restores == 0 && ownOff.suspended && !ownOff.intent.pending());
    Fixture ownTransition;
    ownTransition.prepare(); ownTransition.ownPending = true; ownTransition.bind();
    ownTransition.worker(false, false);
    assert(ownTransition.intent.pending() && ownTransition.gpioRequested && ownTransition.restores == 0);
    ownTransition.ownPending = false; ownTransition.worker(false, false);
    assert(ownTransition.restores == 1 && !ownTransition.intent.pending());
    PowerReconciliation epoch;
    epoch.beginBinding(); epoch.finishBinding(epoch.bindingGeneration);
    epoch.request(); uint64_t stale = epoch.requested;
    epoch.request(); epoch.complete(stale); assert(epoch.pending());
    epoch.cancel(); epoch.complete(stale); assert(!epoch.pending());
    epoch.request(); epoch.stop(); assert(!epoch.pending());
    PowerReconciliation replacementEpoch;
    uint64_t oldBinding = replacementEpoch.beginBinding();
    uint64_t oldRecovery = replacementEpoch.requested;
    replacementEpoch.unbind();
    uint64_t newBinding = replacementEpoch.beginBinding();
    replacementEpoch.finishBinding(oldBinding);
    assert(!replacementEpoch.admitted());
    replacementEpoch.finishBinding(newBinding);
    replacementEpoch.complete(oldRecovery);
    assert(replacementEpoch.admitted());
    std::puts("PASS: current-provider recovery independent of old ACK, GPIO-only sleep replacement, own-PM off/pending guards, binding admission, epoch/idempotence");
}
