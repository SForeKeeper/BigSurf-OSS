#ifndef BIGSURF_SAM_LIFECYCLE_HPP
#define BIGSURF_SAM_LIFECYCLE_HPP
#include <stddef.h>
#include <stdint.h>
namespace BigSurfSAM {
// Linux aggregator/controller.c: DSM revision 0, function 0 support mask,
// function 8 (D3 closes handle). Missing/unsupported is not an evaluation error.
enum class DSMMethod { Absent, Present, Error };
enum class CapabilityStatus { Success, EvaluationFailed, InvalidType, OutOfRange };
inline uint64_t dsmFunctionMask(const uint8_t *bytes, size_t length) {
    uint64_t mask = 0;
    for (size_t i = 0; i < length && i < 8; ++i) mask |= uint64_t(bytes[i]) << (8 * i);
    return (mask & 1) ? mask : 0;
}
template<class ReadMask, class ReadValue>
CapabilityStatus loadD0Capability(DSMMethod method, bool &supported, ReadMask readMask, ReadValue readValue) {
    supported = false;
    if (method == DSMMethod::Absent) return CapabilityStatus::Success;
    if (method == DSMMethod::Error) return CapabilityStatus::EvaluationFailed;
    uint64_t functions = 0, value = 0;
    CapabilityStatus status = readMask(functions);
    if (status != CapabilityStatus::Success) return status;
    if (!(functions & 1) || !(functions & (uint64_t(1) << 8))) return CapabilityStatus::Success;
    status = readValue(value);
    if (status != CapabilityStatus::Success) return status;
    if (value > 0xffffffffULL) return CapabilityStatus::OutOfRange;
    supported = value != 0;
    return CapabilityStatus::Success;
}
// Retries whole requests, not just packet ACKs. Protocol/shape/cancellation
// errors are deliberately not retried. The adapter maps transient I/O errors.
template<class Request, class Transient>
auto retryRequest(Request request, Transient transient) -> decltype(request()) {
    auto result = request();
    for (unsigned attempt = 1; attempt < 3 && transient(result); ++attempt) result = request();
    return result;
}
// Shared deadline for one PM power-off (0 = none). A protocol request is started
// only if its whole worst case (every ACK retransmit plus the response window)
// still ends by the deadline, so retries and later steps cannot overrun it.
inline bool requestFits(uint64_t deadline, uint64_t now, uint64_t worst) {
    return !deadline || (now <= deadline && deadline - now >= worst);
}
// #635 stage A: Linux ssam_serial_hub_shutdown (aggregator/core.c:383-407):
// disable the registered events, then display-off, then D0-exit, each error
// ignored. The hub runs it from systemWillShutdown under a deadline (via
// requestFits): 18 s is three requests' full worst case (SSH_REQUEST_DEADLINE,
// 6 s each), so a dead link ends the sequence within Linux's own retry window
// for one request (ssam_retry: three attempts).
static const uint32_t kShutdownProtocolBudgetMs = 18000;
template<class Status> struct ShutdownSequence { Status events, display, d0; };
template<class Status, class Events, class Display, class D0>
ShutdownSequence<Status> runShutdownSequence(Events events, Display display, D0 d0) {
    ShutdownSequence<Status> result {};
    result.events = events();
    result.display = display();
    result.d0 = d0();
    return result;
}
// Admission of one SAM request (SurfaceSerialHubDriver::sendCommandInternal).
// Only a PM quiesce (clients_ready false) is limited to the lifecycle thread;
// a request from any thread is otherwise admitted from the moment the hub
// started, including a child's start that runs inside its registerService().
enum class Admission { Admit, Quiesced, Asleep, Stopping };
inline Admission admitRequest(bool clientsReady, bool lifecycleThread, bool awake, bool stopping) {
    if (stopping) return Admission::Stopping;
    if (!awake) return Admission::Asleep;
    if (!clientsReady && !lifecycleThread) return Admission::Quiesced;
    return Admission::Admit;
}
// A client request refused as not ready waits for the hub instead of failing
// a whole driver start: quiesce and asleep are transient by design; stopping
// is final.
inline bool waitableAdmission(Admission admission) {
    return admission == Admission::Quiesced || admission == Admission::Asleep;
}

// ssam_retry (three attempts on transient transport errors) plus, for a
// request refused as not ready, up to two admission waits that do not consume
// a transport attempt. wait() returns true when requests are admitted again.
template<class Status, class Request, class Transient, class Wait>
Status retryWithAdmission(Status notReady, Request request, Transient transient, Wait wait) {
    Status result = request();
    unsigned attempts = 1, waits = 0;
    for (;;) {
        if (result == notReady) {
            if (waits == 2 || !wait()) return result;
            ++waits;
        } else if (attempts == 3 || !transient(result)) return result;
        else ++attempts;
        result = request();
    }
}

template<class Status> struct WakeArmResult {
    bool requested;
    Status status;
};
// GPIO-only callback transaction: no SAM traffic or waiting. Every failed or
// disallowed attempt unwinds both wake and interrupt enablement.
template<class Status, class Interrupt, class Wake, class Disarm>
Status armWake(bool admitted, Status success, Status notReady, Interrupt interrupt, Wake wake, Disarm disarm) {
    Status status = notReady;
    if (admitted) {
        status = interrupt();
        if (status == success) status = wake();
    }
    if (status != success) disarm();
    return status;
}
template<class Status> struct SuspendPreparation {
    Status battery, display, d0;
    WakeArmResult<Status> wake;
    Status result(Status success) const {
        if (battery != success) return battery;
        if (display != success) return display;
        if (d0 != success) return d0;
        return wake.requested ? wake.status : success;
    }
};
// All callbacks run on the lifecycle worker/caller, never an event callback.
// Even on failure, quiesce the protocol as far as possible; never arm after a
// prerequisite failed. Reporting failure does NOT veto an IOKit parent off.
template<class Status, class Battery, class Display, class D0, class Arm>
SuspendPreparation<Status> prepareSuspend(Status success, Battery battery, Display display, D0 d0, Arm arm,
                                          bool vetoable = false) {
    SuspendPreparation<Status> result {battery(), success, success, {false, success}};
    // ssam_serial_hub_pm_prepare can veto display standby. Native IOKit
    // parent-off must still complete its best-effort protocol.
    if (!vetoable || result.battery == success) result.display = display();
    if (!vetoable || (result.battery == success && result.display == success)) result.d0 = d0();
    result.wake = arm(result.battery == success && result.display == success && result.d0 == success);
    return result;
}
// Where a PM power-off came from (xnu IOServicePM). A parent-initiated drop
// asks the controlling driver's maxCapabilityForDomainState for the new
// domain flags before setPowerState: a domain that can no longer power the
// hub means the UART itself is going down (system sleep, shutdown). Any other
// off is self-initiated. Without a persistent power desire xnu dropped the hub
// as soon as its last power child left (removePowerChild -> adjustPowerState):
// the boot-time HID start-watchdog re-probe on kit upload-107. After
// display-off plus D0-exit the EC stays silent on the UART until a platform
// wake (kit039/040), which a self-initiated off never gets, so only a domain
// drop runs the EC suspend protocol and may arm wake. A self-initiated off
// quiesces and disconnects without notifying the EC, the variant that
// reconnected cleanly on hardware.
enum class PowerOffSource : uint8_t { Self, Domain };
inline PowerOffSource powerOffSource(bool domainPowered) {
    return domainPowered ? PowerOffSource::Self : PowerOffSource::Domain;
}
inline bool notifyECOnPowerOff(PowerOffSource source) { return source == PowerOffSource::Domain; }

// XNU IOPMPrivate.h kIOPMSleepType*: the root domain publishes
// IOPMSystemSleepType before any driver powers down. Hibernate (4), standby (5)
// and power-off (6) write the image and remove power.
inline bool hibernationSleepType(uint32_t sleepType) { return sleepType >= 4 && sleepType <= 6; }
// Linux ssam_serial_hub_pm_poweroff (hibernation entry) disables every
// registered notifier before D0-exit and arms no wake IRQ;
// ssam_serial_hub_pm_suspend disables none and arms the wake IRQ. Here an
// ordinary sleep keeps its battery-event suppression. Only a domain drop (the
// UART going down) is a system transition; a self-initiated off reads none.
struct SuspendPlan { bool disableAllEvents, allowWakeArm; };
inline SuspendPlan suspendPlan(PowerOffSource source, uint32_t sleepType) {
    const bool hibernate = source == PowerOffSource::Domain && hibernationSleepType(sleepType);
    return SuspendPlan {hibernate, !hibernate};
}

// Linux resume/thaw order: D0-entry is the first request after D0-exit (VERSION
// was first here, and never got an answer). d0ExitSent means D0-exit was sent
// on an EC-notified off, acknowledged or not: a lost ACK does not mean the EC
// ignored it. Otherwise the boot/resume order (VERSION decides liveness) holds.
inline bool d0EntryBeforeVersion(bool d0ExitSent) { return d0ExitSent; }

// One restore pass's liveness probe. Linux sends D0-entry on every resume and
// treats its failure as non-fatal, so a VERSION that got no answer is retried
// once after a D0-entry if this pass has not sent one yet. At most two
// D0-entry/VERSION rounds per pass; the worker's backoff bounds the passes.
template<class Status> struct LinkProbe {
    bool alive {false};
    bool d0Sent {false};
    Status d0 {};
};
template<class Status, class D0Entry, class Version>
LinkProbe<Status> probeLink(Status success, bool d0ExitSent, D0Entry d0Entry, Version version) {
    LinkProbe<Status> probe;
    probe.d0 = success;
    if (d0EntryBeforeVersion(d0ExitSent)) { probe.d0 = d0Entry(); probe.d0Sent = true; }
    probe.alive = version() == success;
    if (!probe.alive && !probe.d0Sent) {
        probe.d0 = d0Entry();
        probe.d0Sent = true;
        probe.alive = version() == success;
    }
    return probe;
}

// A self-initiated (quiet) off left the EC uninformed. If an EC-notified off
// (system sleep, GPIO power-off) then finds the hub already suspended, the
// display-off/D0-exit and wake arming still have to happen before the UART
// goes down, or the system sleeps with the EC awake and wake disarmed.
inline bool lateSuspendProtocol(bool suspended, bool ecOffNotified, bool notifyRequested) {
    return suspended && !ecOffNotified && notifyRequested;
}

enum class PowerAction : uint8_t {
    SuspendProtocol, SuspendFailed, SuspendNoNotify, LateSuspendProtocol, LateSuspendFailed,
    AlreadySuspended, Restored, RestoreFailed, AlreadyOn
};
// prepared: suspend_preparation_status was success (battery, display-off,
// D0-exit, requested wake arm). late: the late suspend protocol ran.
inline PowerAction powerAction(bool on, PowerOffSource source, bool wasSuspended, bool nowSuspended,
                               bool late = false, bool prepared = true) {
    if (!on) {
        if (late) return prepared ? PowerAction::LateSuspendProtocol : PowerAction::LateSuspendFailed;
        if (wasSuspended) return PowerAction::AlreadySuspended;
        if (!prepared) return PowerAction::SuspendFailed;
        return notifyECOnPowerOff(source) ? PowerAction::SuspendProtocol : PowerAction::SuspendNoNotify;
    }
    if (!wasSuspended) return PowerAction::AlreadyOn;
    return nowSuspended ? PowerAction::RestoreFailed : PowerAction::Restored;
}
inline const char *powerActionName(PowerAction action) {
    switch (action) {
        case PowerAction::SuspendProtocol:     return "suspend-protocol";
        case PowerAction::SuspendFailed:       return "suspend-failed";
        case PowerAction::SuspendNoNotify:     return "suspend-no-notify";
        case PowerAction::LateSuspendProtocol: return "late-suspend-protocol";
        case PowerAction::LateSuspendFailed:   return "late-suspend-failed";
        case PowerAction::AlreadySuspended:    return "already-suspended";
        case PowerAction::Restored:            return "restored";
        case PowerAction::RestoreFailed:       return "restore-failed";
        case PowerAction::AlreadyOn:           return "already-on";
    }
    return "unknown";
}
// The last kCapacity PM transitions of the hub (lifecycle_lock), oldest first,
// with milliseconds since boot. Counters cover every transition.
class PowerTransitionLog {
public:
    struct Entry {
        uint64_t timeMs;
        bool on, domainPowered;
        PowerAction action;
    };
    static const unsigned kCapacity = 8;
    void record(uint64_t timeMs, bool on, bool domainPowered, PowerAction action) {
        entries[next] = Entry {timeMs, on, domainPowered, action};
        next = (next + 1) % kCapacity;
        if (count < kCapacity) ++count;
        if (on) ++ons;
        else if (domainPowered) ++selfOffs;
        else ++domainOffs;
        if (action == PowerAction::SuspendFailed || action == PowerAction::LateSuspendFailed) ++suspendFailures;
        if (action == PowerAction::LateSuspendProtocol || action == PowerAction::LateSuspendFailed) ++lateProtocols;
    }
    unsigned size() const { return count; }
    const Entry &at(unsigned index) const { // 0 is the oldest retained entry
        return entries[(next + kCapacity - count + index) % kCapacity];
    }
    uint64_t domainOffs {0}, selfOffs {0}, ons {0}, suspendFailures {0}, lateProtocols {0};
private:
    Entry entries[kCapacity] {};
    unsigned next {0}, count {0};
};

// Firmware state is separate from subscriber intent. The provider supplies the
// current exact tuple's reference count while holding its event-update lease.
// Unknown survives failed I/O; an empty tuple still needs disabling if a prior
// enable/disable had an ambiguous result. No client pointer is stored here.
struct EventPowerState {
    enum class Actual { Disabled, Enabled, Unknown };
    Actual actual {Actual::Disabled};
    template<class Status, class Send>
    Status sync(unsigned references, bool suppressed, Status success, Send send, bool force = false) {
        const bool enable = references && !suppressed;
        const Actual desired = enable ? Actual::Enabled : Actual::Disabled;
        if (!force && actual == desired) return success;
        Status result = send(enable);
        actual = result == success ? desired : Actual::Unknown;
        return result;
    }
};
}
#endif
