#include "../../BigSurface/BigSurface/BigSurface/SurfaceSerialHub/SamLifecycle.hpp"
#include "../../BigSurface/BigSurface/BigSurface/SurfaceSerialHub/CoverLifecycle.hpp"
#include <cassert>
#include <cstdio>
#include <vector>
using namespace BigSurfSAM;
enum Status { OK, Timeout, IO, Aborted, Shape, ArmFailed };
static void capabilities() {
    bool supported = true;
    unsigned masks = 0, values = 0;
    uint64_t mask = 0x101, value = 1;
    CapabilityStatus maskStatus = CapabilityStatus::Success, valueStatus = CapabilityStatus::Success;
    auto load = [&](DSMMethod method) {
        return loadD0Capability(method, supported,
            [&](uint64_t &out) { ++masks; out = mask; return maskStatus; },
            [&](uint64_t &out) { ++values; out = value; return valueStatus; });
    };
    assert(load(DSMMethod::Absent) == CapabilityStatus::Success && !supported && !masks && !values);
    assert(load(DSMMethod::Error) == CapabilityStatus::EvaluationFailed && !supported && !masks);
    mask = 0x100; // Function 8 without the required function-zero support bit.
    assert(load(DSMMethod::Present) == CapabilityStatus::Success && !supported && !values);
    mask = 1;
    assert(load(DSMMethod::Present) == CapabilityStatus::Success && !supported && !values);
    mask = 0x101; value = 0;
    assert(load(DSMMethod::Present) == CapabilityStatus::Success && !supported);
    value = 2;
    assert(load(DSMMethod::Present) == CapabilityStatus::Success && supported);
    value = 0x100000000ULL;
    assert(load(DSMMethod::Present) == CapabilityStatus::OutOfRange && !supported);
    valueStatus = CapabilityStatus::InvalidType;
    assert(load(DSMMethod::Present) == CapabilityStatus::InvalidType && !supported);
    valueStatus = CapabilityStatus::EvaluationFailed;
    assert(load(DSMMethod::Present) == CapabilityStatus::EvaluationFailed && !supported);
    unsigned before = values;
    maskStatus = CapabilityStatus::InvalidType;
    assert(load(DSMMethod::Present) == CapabilityStatus::InvalidType && !supported && values == before);
    maskStatus = CapabilityStatus::EvaluationFailed;
    assert(load(DSMMethod::Present) == CapabilityStatus::EvaluationFailed && !supported && values == before);
    const uint8_t bytes[] = {1,1,0,0,0,0,0,0,0xff};
    assert(dsmFunctionMask(bytes, sizeof(bytes)) == 0x101);
    assert(dsmFunctionMask(bytes, 1) == 1);
    assert(dsmFunctionMask(nullptr, 0) == 0);
    const uint8_t noSupport[] = {0,1};
    assert(dsmFunctionMask(noSupport, sizeof(noSupport)) == 0);
}
static void retries() {
    auto transient = [](Status status) { return status == Timeout || status == IO; };
    unsigned calls = 0;
    assert(retryRequest([&]() { return ++calls == 1 ? Timeout : OK; }, transient) == OK && calls == 2);
    calls = 0;
    assert(retryRequest([&]() { ++calls; return IO; }, transient) == IO && calls == 3);
    calls = 0;
    assert(retryRequest([&]() { ++calls; return Timeout; }, transient) == Timeout && calls == 3);
    for (Status status : {Aborted, Shape, OK}) {
        calls = 0;
        assert(retryRequest([&]() { ++calls; return status; }, transient) == status && calls == 1);
    }
}
static void poweredRecovery() {
    ResumeRecovery recovery;
    bool suspended = true;
    unsigned uart = 0, sam = 0, queries = 0;
    auto power = [&]() { return ++uart > 2; }; // Two D0/map failures, then success.
    auto link = [&]() { ++sam; return true; };
    auto requery = [&]() { ++queries; };
    recovery.requestLocalPower(true);
    assert(!recovery.recover(suspended, power, link, requery));
    assert(suspended && uart == 1 && !sam && !queries);
    assert(!recovery.recover(suspended, power, link, requery));
    assert(suspended && uart == 2 && !sam && recovery.retryDelayMs() == 2000);
    assert(recovery.recover(suspended, power, link, requery));
    assert(!suspended && uart == 3 && sam == 1 && queries == 1);
    assert(!recovery.recover(suspended, power, link, requery) && uart == 3);
    suspended = true;
    recovery.requestLocalPower(false);
    recovery.requestPower(true); // A queued old own-PM-on worker or GPIO hint.
    assert(!recovery.requestedOn());
    assert(!recovery.recover(suspended, power, link, requery) && uart == 3 && sam == 1);
    recovery.requestLocalPower(true);
    assert(recovery.recover(suspended, power, link, requery) && uart == 4 && queries == 2);
    suspended = true;
    recovery.requestPower(false); // Ordinary PM off also cancels retry work.
    assert(!recovery.recover(suspended, power, link, requery) && uart == 4);
    recovery.requestPower(true);
    assert(recovery.recover(suspended, power, link, requery) && uart == 5);
}
// Native off and on may both arrive while a failed LPSS restore holds the
// child. Only the parent's successful D0 restore admits the SAM retry.
static void nativePowerDuringStandby() {
    ResumeRecovery recovery;
    assert(recovery.deferNativePower(false, true, false) && !recovery.requestedOn());
    assert(recovery.deferNativePower(true, true, false) && recovery.requestedOn());
    assert(!recovery.deferNativePower(true, true, true) && recovery.requestedOn());
    recovery.requestLocalPower(false);
    assert(!recovery.deferNativePower(true, false, true) && !recovery.requestedOn());
}
static void preparation() {
    for (unsigned failure = 0; failure < 5; ++failure) {
        std::vector<unsigned> order;
        bool allowed = false;
        auto result = prepareSuspend<Status>(OK,
            [&]() { order.push_back(1); return failure == 1 ? IO : OK; },
            [&]() { order.push_back(2); return failure == 2 ? Timeout : OK; },
            [&]() { order.push_back(3); return failure == 3 ? Shape : OK; },
            [&](bool mayArm) { order.push_back(4); allowed = mayArm;
                return WakeArmResult<Status> {true, !mayArm || failure == 4 ? ArmFailed : OK}; });
        assert((order == std::vector<unsigned>{1,2,3,4}));
        assert(allowed == (failure == 0 || failure == 4));
        const Status expected[] = {OK, IO, Timeout, Shape, ArmFailed};
        assert(result.result(OK) == expected[failure]);
    }
    // The display coordinator can veto an interval. On a missing display
    // reply it must still have an awake EC on the open UART for rollback.
    for (unsigned failure : {1u, 2u, 3u, 4u}) {
        unsigned calls = 0;
        auto result = prepareSuspend<Status>(OK,
            [&]() { ++calls; return failure == 1 ? IO : OK; },
            [&]() { ++calls; return failure == 2 ? Timeout : OK; },
            [&]() { ++calls; return failure == 3 ? Timeout : OK; },
            [&](bool allowed) { assert(allowed == (failure == 4)); return WakeArmResult<Status>{true, ArmFailed}; },
            true);
        assert(calls == (failure < 3 ? failure : 3));
        assert(result.result(OK) == (failure == 1 ? IO : failure == 4 ? ArmFailed : Timeout));
    }
    auto disabled = prepareSuspend<Status>(OK, []() { return OK; }, []() { return OK; }, []() { return OK; },
        [](bool allowed) { assert(allowed); return WakeArmResult<Status> {false, ArmFailed}; });
    assert(disabled.result(OK) == OK); // Default-disabled consumer does not opt in.
}
static void armResults() {
    for (unsigned failure = 0; failure < 4; ++failure) {
        unsigned interrupts = 0, wakes = 0, disarms = 0;
        Status status = armWake<Status>(failure != 1, OK, Aborted,
            [&]() { ++interrupts; return failure == 2 ? IO : OK; },
            [&]() { ++wakes; return failure == 3 ? ArmFailed : OK; },
            [&]() { ++disarms; });
        const Status expected[] = {OK, Aborted, IO, ArmFailed};
        assert(status == expected[failure]);
        assert(interrupts == (failure == 1 ? 0U : 1U));
        assert(wakes == (failure == 0 || failure == 3 ? 1U : 0U));
        assert(disarms == (failure == 0 ? 0U : 1U));
    }
}
static void subscriptions() {
    // These are the same per-exact-tuple firmware state objects used by the
    // provider. Counts are the live handler-list intent, NOT a second refcount.
    EventPowerState battery, adapter, anotherRegistry;
    unsigned batteryRefs = 0, adapterRefs = 0, registryRefs = 0;
    bool suppressed = false;
    std::vector<unsigned> operations;
    auto sync = [&](EventPowerState &state, unsigned refs, unsigned identity, Status reply = OK, bool force = false) {
        return state.sync(refs, suppressed, OK, [&](bool enable) {
            operations.push_back(identity * 10 + (enable ? 1 : 0)); return reply;
        }, force);
    };
    assert(sync(battery, ++batteryRefs, 1) == OK);
    assert(sync(battery, ++batteryRefs, 1) == OK && operations.size() == 1);
    assert(sync(battery, --batteryRefs, 1) == OK && operations.size() == 1);
    assert(sync(adapter, ++adapterRefs, 2) == OK);
    assert(sync(anotherRegistry, ++registryRefs, 3) == OK);
    suppressed = true;
    assert(sync(battery, batteryRefs, 1) == OK);
    assert(sync(adapter, adapterRefs, 2) == OK);
    assert(sync(anotherRegistry, registryRefs, 3) == OK);
    assert((operations == std::vector<unsigned>{11,21,31,10,20,30}));
    // Remove adapter's last consumer and add battery consumers during off.
    assert(sync(adapter, --adapterRefs, 2) == OK);
    assert(sync(battery, ++batteryRefs, 1) == OK && operations.size() == 6);
    suppressed = false;
    assert(sync(battery, batteryRefs, 1, OK, true) == OK);
    assert(sync(adapter, adapterRefs, 2) == OK); // No vanished intent restored.
    assert(sync(anotherRegistry, registryRefs, 3, OK, true) == OK);
    assert((operations == std::vector<unsigned>{11,21,31,10,20,30,11,31}));
    assert(sync(battery, --batteryRefs, 1) == OK && operations.size() == 8);
    assert(sync(battery, --batteryRefs, 1) == OK && operations.back() == 10);
    // Ambiguous failed enable plus activation rollback must still be disabled.
    assert(sync(adapter, ++adapterRefs, 2, Timeout) == Timeout);
    --adapterRefs;
    suppressed = true;
    assert(sync(adapter, adapterRefs, 2, IO) == IO);
    assert(adapter.actual == EventPowerState::Actual::Unknown);
    assert(sync(adapter, adapterRefs, 2) == OK && operations.back() == 20);
    assert(adapter.actual == EventPowerState::Actual::Disabled);
    // Failed restore remains unknown and retries, never confirming firmware state.
    suppressed = false;
    assert(sync(anotherRegistry, registryRefs, 3, Timeout, true) == Timeout);
    assert(anotherRegistry.actual == EventPowerState::Actual::Unknown);
    assert(sync(anotherRegistry, registryRefs, 3) == OK && operations.back() == 31);
}
static void suspendDeadline() {
    const uint64_t s = 1000000000ULL, worst = 6 * s, deadline = 40 * s;
    assert(requestFits(0, 123, worst));                 // no PM power-off pending
    assert(requestFits(deadline, 34 * s, worst));       // ends exactly at the deadline
    assert(!requestFits(deadline, 34 * s + 1, worst));
    assert(!requestFits(deadline, 41 * s, worst));      // already past
    // Worst case: a recovery request holds the lifecycle lock, then the three
    // suspend steps each time out and retry. Every started request runs its full
    // worst case; refused ones return at once and are not retried.
    uint64_t now = 0; unsigned started = 0;
    auto request = [&]() {
        if (!requestFits(deadline, now, worst)) return Aborted;
        ++started; now += worst; return Timeout;
    };
    auto transient = [](Status r) { return r == Timeout || r == IO; };
    retryRequest(request, transient); // lifecycle worker before the PM transition
    for (int step = 0; step < 3; ++step) retryRequest(request, transient);
    assert(now <= deadline && started == 6);
}

static void hibernation() {
    // XNU kIOPMSleepType: 2 normal, 3 safe sleep, 4 hibernate, 5 standby, 6 power-off.
    for (uint32_t type = 0; type < 9; ++type) {
        const bool off = type >= 4 && type <= 6;
        assert(hibernationSleepType(type) == off);
        SuspendPlan domain = suspendPlan(PowerOffSource::Domain, type);
        assert(domain.disableAllEvents == off && domain.allowWakeArm == !off);
        // A self-initiated off is no system transition, whatever was published last.
        SuspendPlan self = suspendPlan(PowerOffSource::Self, type);
        assert(!self.disableAllEvents && self.allowWakeArm);
    }
    // The hub's arm callback: Linux pm_poweroff never arms the wake IRQ, so the
    // consumers get a disallowed request and unwind, with the protocol intact.
    for (uint32_t type : {2u, 4u}) {
        const SuspendPlan plan = suspendPlan(PowerOffSource::Domain, type);
        std::vector<unsigned> order; bool asked = true;
        auto result = prepareSuspend<Status>(OK,
            [&]() { order.push_back(plan.disableAllEvents ? 10 : 1); return OK; },
            [&]() { order.push_back(2); return OK; },
            [&]() { order.push_back(3); return OK; },
            [&](bool allowed) { asked = allowed && plan.allowWakeArm; order.push_back(4);
                return WakeArmResult<Status> {asked, OK}; });
        assert(result.result(OK) == OK && asked == (type == 2));
        assert((order == std::vector<unsigned>{type == 4 ? 10u : 1u, 2, 3, 4}));
    }
}
int main() {
    suspendDeadline();
    hibernation();
    capabilities(); retries(); poweredRecovery(); nativePowerDuringStandby(); preparation(); armResults(); subscriptions();
    std::puts("PASS: DSM8 defaults/errors, bounded request retries, real UART-before-SAM recovery/off override, preparation results, exact BAT intent suppression/restore, hibernation entry plan");
}
