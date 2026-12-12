// Boot-time PM off with no system sleep (kit upload-107): classification of a
// hub power-off, the EC protocol it may run, the restore order and the
// transition log published as TypeCoverPMTransitions/TypeCoverPMCounters.
#include "../../BigSurface/BigSurface/BigSurface/SurfaceSerialHub/SamLifecycle.hpp"
#include "../../BigSurface/BigSurface/BigSurface/SurfaceSerialHub/CoverLifecycle.hpp"
#include <cassert>
#include <cstdio>
#include <cstring>
#include <string>
#include <vector>
using namespace BigSurfSAM;
enum Status { OK, Timeout, NotResponding };
using Wire = std::vector<std::string>;

static void classification() {
    // The parent still powers state 1: the hub dropped on its own (desire/child loss).
    assert(powerOffSource(true) == PowerOffSource::Self);
    assert(powerOffSource(false) == PowerOffSource::Domain);
    assert(!notifyECOnPowerOff(PowerOffSource::Self));
    assert(notifyECOnPowerOff(PowerOffSource::Domain));
    assert(d0EntryBeforeVersion(true) && !d0EntryBeforeVersion(false));
    assert(lateSuspendProtocol(true, false, true));
    assert(!lateSuspendProtocol(false, false, true)); // not suspended: ordinary suspend
    assert(!lateSuspendProtocol(true, true, true));   // the EC was already told
    assert(!lateSuspendProtocol(true, false, false)); // another quiet off
}

static void actions() {
    assert(powerAction(false, PowerOffSource::Domain, false, true) == PowerAction::SuspendProtocol);
    assert(powerAction(false, PowerOffSource::Domain, false, true, false, false) == PowerAction::SuspendFailed);
    assert(powerAction(false, PowerOffSource::Self, false, true, false, false) == PowerAction::SuspendFailed);
    assert(powerAction(false, PowerOffSource::Self, false, true) == PowerAction::SuspendNoNotify);
    assert(powerAction(false, PowerOffSource::Domain, true, true, true, true) == PowerAction::LateSuspendProtocol);
    assert(powerAction(false, PowerOffSource::Domain, true, true, true, false) == PowerAction::LateSuspendFailed);
    assert(powerAction(false, PowerOffSource::Domain, true, true) == PowerAction::AlreadySuspended);
    assert(powerAction(false, PowerOffSource::Self, true, true, false, false) == PowerAction::AlreadySuspended);
    assert(powerAction(true, PowerOffSource::Self, true, false) == PowerAction::Restored);
    assert(powerAction(true, PowerOffSource::Self, true, true) == PowerAction::RestoreFailed);
    assert(powerAction(true, PowerOffSource::Domain, false, false) == PowerAction::AlreadyOn);
    const PowerAction all[] = {PowerAction::SuspendProtocol, PowerAction::SuspendFailed, PowerAction::SuspendNoNotify,
                               PowerAction::LateSuspendProtocol, PowerAction::LateSuspendFailed, PowerAction::AlreadySuspended,
                               PowerAction::Restored, PowerAction::RestoreFailed, PowerAction::AlreadyOn};
    const unsigned n = sizeof(all) / sizeof(all[0]);
    for (unsigned i = 0; i < n; ++i) {
        assert(std::strcmp(powerActionName(all[i]), "unknown") != 0);
        for (unsigned j = 0; j < i; ++j) assert(std::strcmp(powerActionName(all[i]), powerActionName(all[j])) != 0);
    }
}

static void probeOrder() {
    Wire wire;
    unsigned d0Answers = 0, versionAnswers = 0; // requests answered before going silent
    auto d0 = [&]() { wire.push_back("d0-entry"); if (!d0Answers) return Timeout; --d0Answers; return OK; };
    auto version = [&]() { wire.push_back("version"); if (!versionAnswers) return Timeout; --versionAnswers; return OK; };
    // Boot order without a D0-exit: VERSION alone.
    versionAnswers = 1;
    auto p = probeLink<Status>(OK, false, d0, version);
    assert(p.alive && !p.d0Sent && (wire == Wire{"version"}));
    // VERSION unanswered: one D0-entry, one VERSION retry, then report.
    wire.clear(); d0Answers = 1; versionAnswers = 0;
    p = probeLink<Status>(OK, false, d0, version);
    assert(!p.alive && p.d0Sent && p.d0 == OK && (wire == Wire{"version", "d0-entry", "version"}));
    wire.clear(); d0Answers = 0; versionAnswers = 0;
    p = probeLink<Status>(OK, false, d0, version);
    assert(!p.alive && p.d0Sent && p.d0 == Timeout && (wire == Wire{"version", "d0-entry", "version"}));
    // After D0-exit: D0-entry first; a VERSION failure does not repeat it this pass.
    wire.clear(); d0Answers = 0; versionAnswers = 0;
    p = probeLink<Status>(OK, true, d0, version);
    assert(!p.alive && p.d0Sent && (wire == Wire{"d0-entry", "version"}));
    wire.clear(); d0Answers = 0; versionAnswers = 1; // F-02: failed D0-entry is non-fatal
    p = probeLink<Status>(OK, true, d0, version);
    assert(p.alive && p.d0 == Timeout && (wire == Wire{"d0-entry", "version"}));
}

// The hub's off/on sequence (powerCall, setDevicePowerLocked with the late
// protocol, runSuspendProtocol, restoreLink) reduced to its decisions.
struct Hub {
    bool suspended {false}, d0ExitSent {false}, ecOffNotified {false}, uartAwake {true}, wakeArmed {false};
    // EC: after an executed D0-exit only D0-entry is answered (kit039/040 + Linux).
    bool ecExited {false};
    unsigned lostD0Entries {0}, lostD0ExitAcks {0}, failDisplayOff {0};
    Wire wire;
    PowerTransitionLog log;
    uint64_t now {0};
    Status ec(const char *request) {
        wire.push_back(request);
        std::string r(request);
        if (r == "d0-entry" && lostD0Entries) { --lostD0Entries; return Timeout; }
        if (r == "d0-entry") { ecExited = false; return OK; }
        if (ecExited) return Timeout;
        if (r == "display-off" && failDisplayOff) { --failDisplayOff; return Timeout; }
        if (r == "d0-exit") { ecExited = true; if (lostD0ExitAcks) { --lostD0ExitAcks; return Timeout; } }
        return OK;
    }
    Status protocol(bool link, bool notify) { // runSuspendProtocol
        auto prep = prepareSuspend<Status>(OK, [&]() { return link ? OK : NotResponding; },
            [&]() { return !notify ? OK : link ? ec("display-off") : NotResponding; },
            [&]() { return !notify ? OK : link ? ec("d0-exit") : NotResponding; },
            [&](bool allowed) { wakeArmed = allowed && notify; return WakeArmResult<Status> {notify, OK}; });
        d0ExitSent = link && notify;
        ecOffNotified = link && notify;
        return prep.result(OK);
    }
    void power(bool on, bool domainPowered) { // powerCall
        bool was = suspended, late = false;
        Status status = OK;
        now += 100;
        bool notify = notifyECOnPowerOff(powerOffSource(domainPowered));
        if (!on && !suspended) {
            suspended = true;
            status = protocol(true, notify);
        } else if (!on && lateSuspendProtocol(suspended, ecOffNotified, notify)) {
            late = true;
            status = protocol(uartAwake, notify);
        } else if (on && suspended) {
            auto probe = probeLink<Status>(OK, d0ExitSent, [&]() { return ec("d0-entry"); }, [&]() { return ec("version"); });
            if (probe.d0Sent && probe.d0 == OK) { d0ExitSent = false; ecOffNotified = false; }
            if (probe.alive) {
                ecOffNotified = false;
                if (!(probe.d0Sent && probe.d0 == OK) && ec("d0-entry") == OK) d0ExitSent = false;
                ec("display-on");
                suspended = false;
                wakeArmed = false;
            }
        }
        log.record(now, on, domainPowered, powerAction(on, powerOffSource(domainPowered), was, suspended, late, status == OK));
    }
};

static void bootDropKeepsECAwake() {
    // upload-107: the watchdog re-probe removed the only PM child, xnu dropped
    // the hub with the UART still powered, the new nub's join raised it again.
    Hub hub;
    hub.power(false, true);
    assert(hub.suspended && hub.wire.empty() && !hub.d0ExitSent && !hub.ecOffNotified && !hub.wakeArmed);
    hub.power(true, true);
    assert(!hub.suspended && (hub.wire == Wire{"version", "d0-entry", "display-on"}));
    assert(hub.log.size() == 2 && hub.log.selfOffs == 1 && hub.log.domainOffs == 0 && hub.log.ons == 1);
    assert(hub.log.at(0).action == PowerAction::SuspendNoNotify && hub.log.at(0).domainPowered);
    assert(hub.log.at(1).action == PowerAction::Restored && hub.log.at(1).timeMs == 200);
}

static void systemSleepRestoresD0First() {
    Hub hub;
    hub.power(false, false); // UART domain going down: full EC protocol.
    assert((hub.wire == Wire{"display-off", "d0-exit"}) && hub.d0ExitSent && hub.wakeArmed);
    hub.wire.clear();
    hub.power(true, true);
    assert(!hub.suspended && !hub.d0ExitSent && (hub.wire == Wire{"d0-entry", "version", "display-on"}));
    assert(hub.log.at(0).action == PowerAction::SuspendProtocol && !hub.log.at(0).domainPowered);
    assert(hub.log.domainOffs == 1 && hub.log.selfOffs == 0 && hub.log.suspendFailures == 0);
}

static void lostD0ExitAckStillD0EntryFirst() {
    // F-01: the EC executed D0-exit, its answer was lost. Still D0-entry first.
    Hub hub;
    hub.lostD0ExitAcks = 1;
    hub.power(false, false);
    assert(hub.ecExited && hub.d0ExitSent && !hub.wakeArmed); // never arm after a failed step
    assert(hub.log.at(0).action == PowerAction::SuspendFailed && hub.log.suspendFailures == 1);
    hub.wire.clear();
    hub.power(true, true);
    assert(!hub.suspended && (hub.wire == Wire{"d0-entry", "version", "display-on"}));
}

static void silentVersionGetsD0Entry() {
    // F-01: no D0-exit on record (e.g. sent by an earlier boot or a lost
    // record), EC answers only D0-entry: VERSION, D0-entry, VERSION retry.
    Hub hub;
    hub.power(false, true);
    hub.ecExited = true;
    hub.power(true, true);
    assert(!hub.suspended && (hub.wire == Wire{"version", "d0-entry", "version", "display-on"}));
    // Silent EC: bounded to one D0-entry and two VERSIONs per pass.
    Hub silent;
    silent.power(false, true);
    silent.ecExited = true;
    silent.lostD0Entries = 3;
    silent.power(true, true);
    assert(silent.suspended && (silent.wire == Wire{"version", "d0-entry", "version"}));
    assert(silent.log.at(1).action == PowerAction::RestoreFailed);
}

static void earlyD0EntryLost() {
    Hub hub;
    hub.power(false, false);
    hub.wire.clear();
    hub.lostD0Entries = 2; // EC silent and two D0-entries lost: two failed passes
    hub.power(true, true);
    assert(hub.suspended && hub.d0ExitSent && (hub.wire == Wire{"d0-entry", "version"}));
    hub.wire.clear();
    hub.power(true, true);
    assert(hub.suspended && (hub.wire == Wire{"d0-entry", "version"}));
    hub.wire.clear();
    hub.power(true, true); // the third is answered: link back
    assert(!hub.suspended && !hub.d0ExitSent && (hub.wire == Wire{"d0-entry", "version", "display-on"}));
    assert(hub.log.at(3).action == PowerAction::Restored);
}

static void quietOffThenSystemSleep() {
    // F-03: a quiet off, then system sleep while still suspended.
    Hub hub;
    hub.power(false, true);
    assert(hub.wire.empty() && !hub.wakeArmed);
    hub.power(false, false);
    assert((hub.wire == Wire{"display-off", "d0-exit"}) && hub.wakeArmed && hub.ecOffNotified && hub.d0ExitSent);
    assert(hub.log.at(1).action == PowerAction::LateSuspendProtocol && hub.log.lateProtocols == 1);
    hub.wire.clear();
    hub.power(false, false); // a further domain off: already told
    assert(hub.wire.empty() && hub.log.at(2).action == PowerAction::AlreadySuspended);
    hub.power(true, true);
    assert(!hub.suspended && (hub.wire == Wire{"d0-entry", "version", "display-on"}));
    // UART no longer in D0 (debug local off): nothing sent, wake not armed.
    Hub off;
    off.power(false, true);
    off.uartAwake = false;
    off.power(false, false);
    assert(off.wire.empty() && !off.wakeArmed && !off.ecOffNotified);
    assert(off.log.at(1).action == PowerAction::LateSuspendFailed && off.log.suspendFailures == 1);
    // A late protocol whose display-off fails is recorded as failed, unarmed.
    Hub failed;
    failed.power(false, true);
    failed.failDisplayOff = 3;
    failed.power(false, false);
    assert(!failed.wakeArmed && failed.log.at(1).action == PowerAction::LateSuspendFailed);
}

static void quietOffNoNotifyAgain() {
    Hub hub;
    hub.power(false, true);
    hub.power(false, true); // another quiet off: nothing to add
    assert(hub.wire.empty() && hub.log.at(1).action == PowerAction::AlreadySuspended);
}

static void logRing() {
    PowerTransitionLog log;
    assert(log.size() == 0);
    for (unsigned i = 0; i < PowerTransitionLog::kCapacity + 3; ++i)
        log.record(i, i & 1, i % 3 != 0, i == 4 ? PowerAction::SuspendFailed : i == 8 ? PowerAction::LateSuspendProtocol : PowerAction::AlreadyOn);
    assert(log.size() == PowerTransitionLog::kCapacity);
    for (unsigned i = 0; i < log.size(); ++i) assert(log.at(i).timeMs == i + 3);
    assert(log.ons + log.selfOffs + log.domainOffs == PowerTransitionLog::kCapacity + 3);
    assert(log.ons == 5); // odd i in 0..10
    // Offs at even i: 0,2,4,6,8,10; domain-powered false when i % 3 == 0: 0,6.
    assert(log.domainOffs == 2 && log.selfOffs == 4);
    assert(log.suspendFailures == 1 && log.lateProtocols == 1);
}

static void watchdogAfterRestore() {
    // A start refused while the hub was quiesced: after restoration the budget
    // is reset and the long-published nub is due on the very first pass.
    StartWatchdog watchdog;
    const uint64_t s = 1000000000ULL;
    for (unsigned i = 0; i < StartWatchdog::kMaximumAttempts; ++i) watchdog.fired();
    assert(!watchdog.due(true, false, 1000 * s, 0)); // exhausted before the outage
    watchdog.reset();                                  // recoverCover success
    assert(watchdog.due(true, false, 60 * s, 2 * s));
}

int main() {
    classification(); actions(); probeOrder(); bootDropKeepsECAwake(); systemSleepRestoresD0First();
    lostD0ExitAckStillD0EntryFirst(); silentVersionGetsD0Entry(); earlyD0EntryLost();
    quietOffThenSystemSleep(); quietOffNoNotifyAgain(); logRing(); watchdogAfterRestore();
    std::puts("PASS: PM off source, EC protocol only for domain drops, late protocol after a quiet off, D0-entry on lost D0-exit ACK or silent VERSION, suspend failures, PM transition log, watchdog after restore");
}
