// Control decisions of #116 stages 2-4 (PLAN-sched.md 6.2-6.5), pure and shared with the host tests:
// whether the patcher-load callback routes the scheduler hooks, whether Lilu's routes took, the enable transitions with the
// watchdog and shadow gates, and the snapshot channel with its daemon-loss fallback.
#pragma once
#include <stddef.h>
#include <stdint.h>
#include <sys/errno.h>
#include "Guard.hpp"
#include "Hook.hpp"
#include "Probe.hpp"
#include "Snapshot.hpp"
#include "../BigSurfPower/Link.hpp"
#include "../BigSurfPower/OffCore.hpp"

namespace bss {
// ---- Install (once per boot) ----
enum class Install : uint8_t { Route, ArgOff, ArgObserve, Profile, Layout, GuardAbsent, GuardStock, GuardHeld };
inline const char *installName(Install i) {
    static const char *const names[] = {"route", "boot-arg off", "boot-arg observe", "profile mismatch",
                                        "layout is not B", "guard record absent or malformed",
                                        "guard: previous routed boot ended uncleanly, stock this boot",
                                        "guard: held after two unclean routed boots (bigsurf-sched guard reset)"};
    return unsigned(i) < sizeof(names) / sizeof(names[0]) ? names[unsigned(i)] : "?";
}

struct InstallFacts { Mode mode; bool profileOK, layoutB, guardFound; GuardRecord guard; };
// write: the guard record to store before anything else happens (routed:N before the route; clean:N+1 when
// this boot runs stock because of an unclean predecessor).
struct InstallPlan { Install verdict; bool write; GuardRecord record; };

inline InstallPlan planInstall(const InstallFacts &f) {
    if (f.mode == Mode::Off) return {Install::ArgOff, false, {}};
    if (f.mode != Mode::Hook) return {Install::ArgObserve, false, {}};
    if (!f.profileOK) return {Install::Profile, false, {}};
    if (!f.layoutB) return {Install::Layout, false, {}};
    if (!f.guardFound) return {Install::GuardAbsent, false, {}};
    const GuardBoot g = guardAtBoot(f.guard);
    if (g.verdict == GuardVerdict::StockThisBoot) return {Install::GuardStock, true, g.write};
    if (g.verdict == GuardVerdict::Held) return {Install::GuardHeld, g.rewrite, g.write};
    return {Install::Route, true, {true, g.streak}};
}

// Lilu's routeMultiple returns true and fills the trampoline when it wrapped the function, but its wrapper
// mode also reports success for a failure after the trampoline was built (kern_patcher.cpp routeFunctionInternal
// returns EINVAL, which routeMultipleInternal reads as a wrapper address). The route counts as installed only
// when Lilu said so, the trampoline is set and the target now starts with Lilu's jump (E9 rel32, or FF 25 for
// the absolute form).
enum class Route : uint8_t { Installed, Refused, NoTrampoline, NoJump };
inline const char *routeName(Route r) {
    static const char *const names[] = {"installed", "Lilu refused the route", "no trampoline", "target holds no jump"};
    return unsigned(r) < 4 ? names[unsigned(r)] : "?";
}
inline Route routeResult(bool lilu, uint64_t trampoline, const uint8_t head[2]) {
    if (!lilu) return Route::Refused;
    if (!trampoline) return Route::NoTrampoline;
    if (head[0] != 0xe9 && !(head[0] == 0xff && head[1] == 0x25)) return Route::NoJump;
    return Route::Installed;
}

inline bool holdsJump(const uint8_t head[2]) { return head[0] == 0xe9 || (head[0] == 0xff && head[1] == 0x25); }

// All scheduler hooks go to Lilu in one routeMultiple call (6.3), which stops at the first target that fails
// and returns false, leaving the earlier ones routed (kern_patcher.cpp routeMultipleInternal). Each target's
// verdict is read from its own trampoline and first bytes; a target that holds a jump and a trampoline is
// routed even when the call as a whole failed. The set counts as installed only when Lilu returned true and
// every target is; otherwise the enable state stays `off`, which every wrapper passes through. textChanged:
// some target holds a jump (each began with push %rbp, profile-checked), so the boot is a routed boot for the
// guard (6.5) whether or not the set is installed.
enum : unsigned { RouteChoose, RouteAvoid, RouteBalance, RouteDequeue, RouteTargets };
inline const char *routeTargetName(unsigned i) {
    static const char *const names[] = {"H1 choose_processor_smt", "H2 avoid_processor", "H3 sched_SMT_balance", "dualq choose_thread"};
    return i < RouteTargets ? names[i] : "?";
}
struct RouteSet { Route each[RouteTargets]; bool installed, textChanged; };
inline RouteSet routeSet(bool lilu, const uint64_t trampoline[RouteTargets], const uint8_t head[RouteTargets][2]) {
    RouteSet r {};
    r.installed = lilu;
    for (unsigned i = 0; i < RouteTargets; ++i) {
        const bool jump = holdsJump(head[i]);
        r.each[i] = routeResult(lilu || (trampoline[i] && jump), trampoline[i], head[i]);
        r.installed = r.installed && r.each[i] == Route::Installed;
        r.textChanged = r.textChanged || jump;
    }
    return r;
}
// The first target that did not take, or RouteTargets.
inline unsigned firstFailed(const RouteSet &r) {
    unsigned i = 0;
    while (i < RouteTargets && r.each[i] == Route::Installed) ++i;
    return i;
}
// A route that did not take leaves the boot as clean as before it was tried.
inline GuardRecord afterFailedRoute(uint8_t streak) { return {false, streak}; }
// On a clean power-off or restart.
inline GuardRecord atShutdown(bool routed, uint8_t streak) { return {false, guardCleanStop(routed, streak)}; }

// ---- Enable (kern.bigsurf_sched.enable) ----
// kern.bigsurf_watchdog.status starts with "mode=<name> "; only "armed" lets shadow start.
inline bool watchdogArmed(const char *text, size_t length) {
    static const char prefix[] = "mode=armed";
    const size_t n = sizeof(prefix) - 1;
    if (length < n) return false;
    for (size_t i = 0; i < n; ++i)
        if (text[i] != prefix[i]) return false;
    return length == n || text[n] == ' ' || text[n] == 0;
}

// kernel_sysctlbyname cannot read the status: sysctl_root refuses kernel callers with EPERM unless the OID has
// CTLFLAG_KERN (xnu kern_newsysctl.c), and BigSurfWatchdog-001's status OID does not. The kext finds the OID in
// the exported kern list itself and calls its handler with a kernel request, as sysctl_root does.
//
// List and Req are xnu's sysctl_oid_list and sysctl_req (host tests use mirrors). The walk takes no
// sysctl_geometry_lock (not exported): runtime OIDs are linked with their next pointer set first, OID_AUTO
// ones go to the end of kern's mutable list, and BigSurfWatchdog registers its OIDs in early boot and cannot
// unload (a started Lilu plugin's kern_stop fails), so the walk passes only entries older than the watchdog's.
enum class WatchdogState : uint8_t { Armed, NotArmed, Absent, Unreadable };
constexpr int SysctlTypeMask = 0xf, SysctlTypeNode = 1, SysctlTypeString = 3, SysctlTypeOpaque = 5;
constexpr int SysctlMutableAnchor = int(0x80000000u);  // OID_MUTABLE_ANCHOR (INT_MIN)

inline bool sysctlNameIs(const char *a, const char *b) {
    if (!a) return false;
    for (; *a && *a == *b; ++a, ++b) {}
    return *a == *b;
}

// One level of the tree. An extensible node (kern) starts with an anchor whose arg1 is the mutable list.
template <class List>
auto sysctlChild(const List *list, const char *name) -> decltype(list->slh_first) {
    auto first = list ? list->slh_first : nullptr;
    const List *rest = nullptr;
    if (first && first->oid_number == SysctlMutableAnchor) {
        rest = static_cast<const List *>(first->oid_arg1);
        first = first->oid_link.sle_next;
    }
    for (auto o = first; o; o = o->oid_link.sle_next)
        if (sysctlNameIs(o->oid_name, name)) return o;
    for (auto o = rest ? rest->slh_first : nullptr; o; o = o->oid_link.sle_next)
        if (sysctlNameIs(o->oid_name, name)) return o;
    return nullptr;
}

inline const char *watchdogStateText(WatchdogState s) {
    static const char *const text[] = {": watchdog armed", ": watchdog reports another mode",
                                       ": no kern.bigsurf_watchdog.status", ": watchdog status unreadable"};
    return unsigned(s) < 4 ? text[unsigned(s)] : "";
}

constexpr size_t WatchdogStatusMax = 512;  // the watchdog formats at most 447 characters

template <class Req> struct StatusRequest {
    Req req;
    char text[WatchdogStatusMax];
    // sysctl_old_kernel: copy what fits, count everything, ENOMEM when it did not fit.
    static int out(Req *r, const void *p, size_t l) {
        StatusRequest *self = reinterpret_cast<StatusRequest *>(r);
        size_t room = r->oldlen - r->oldidx, n = l < room ? l : room;
        for (size_t i = 0; i < n; ++i) self->text[r->oldidx + i] = static_cast<const char *>(p)[i];
        r->oldidx += l;
        return n == l ? 0 : ENOMEM;
    }
    static int in(Req *, void *, size_t) { return EPERM; }  // a read sends no new value
};

// Called once, on the transition into shadow.
template <class List, class Req>
WatchdogState watchdogState(const List *kern) {
    auto node = sysctlChild(kern, "bigsurf_watchdog");
    if (!node || (node->oid_kind & SysctlTypeMask) != SysctlTypeNode || node->oid_handler) return WatchdogState::Absent;
    auto oid = sysctlChild(static_cast<const List *>(node->oid_arg1), "status");
    if (!oid) return WatchdogState::Absent;
    if ((oid->oid_kind & SysctlTypeMask) != SysctlTypeString || !oid->oid_handler) return WatchdogState::Unreadable;
    static_assert(offsetof(StatusRequest<Req>, req) == 0, "out() recovers the buffer from the request");
    StatusRequest<Req> r {};
    r.req.oldptr = decltype(r.req.oldptr)(reinterpret_cast<uintptr_t>(r.text));
    r.req.oldlen = sizeof(r.text) - 1;
    r.req.oldfunc = &StatusRequest<Req>::out;
    r.req.newfunc = &StatusRequest<Req>::in;
    r.req.lock = 1;
    if (oid->oid_handler(oid, oid->oid_arg1, oid->oid_arg2, &r.req)) return WatchdogState::Unreadable;
    size_t length = 0;
    const size_t copied = r.req.oldidx < r.req.oldlen ? r.req.oldidx : r.req.oldlen;
    while (length < copied && r.text[length]) ++length;
    if (length == 0) return WatchdogState::Unreadable;
    return watchdogArmed(r.text, length) ? WatchdogState::Armed : WatchdogState::NotArmed;
}

// ---- Link to BigSurfPower (#39 F3, PLAN-freq.md 2.5) ----
// kern.bigsurf_power.link (BigSurfPower bsp-link=1) hands kernel callers the address of its boot-resident
// bsp::Link. Found by the same walk as the watchdog's status, and read through its handler with a kernel request
// (the handler refuses user buffers). Null when the OID is absent, unreadable or the block has another layout.
// powerBlock: the address a kern.bigsurf_power.<name> kernel-only OID hands out, 0 when absent or refused.
template <class List, class Req>
uint64_t powerBlock(const List *kern, const char *name) {
    auto node = sysctlChild(kern, "bigsurf_power");
    if (!node || (node->oid_kind & SysctlTypeMask) != SysctlTypeNode || node->oid_handler) return 0;
    auto oid = sysctlChild(static_cast<const List *>(node->oid_arg1), name);
    if (!oid || (oid->oid_kind & SysctlTypeMask) != SysctlTypeOpaque || !oid->oid_handler) return 0;
    StatusRequest<Req> r {};
    r.req.oldptr = decltype(r.req.oldptr)(reinterpret_cast<uintptr_t>(r.text));
    r.req.oldlen = sizeof(uint64_t);
    r.req.oldfunc = &StatusRequest<Req>::out;
    r.req.newfunc = &StatusRequest<Req>::in;
    r.req.lock = 1;
    if (oid->oid_handler(oid, oid->oid_arg1, oid->oid_arg2, &r.req) || r.req.oldidx != sizeof(uint64_t)) return 0;
    uint64_t address = 0;
    for (unsigned i = 0; i < sizeof(address); ++i) address |= uint64_t(uint8_t(r.text[i])) << (8 * i);
    return address;
}
template <class List, class Req>
bsp::Link *powerLink(const List *kern) {
    bsp::Link *l = reinterpret_cast<bsp::Link *>(uintptr_t(powerBlock<List, Req>(kern, "link")));
    return bsp::linkUsable(l) ? l : nullptr;
}
// #746: kern.bigsurf_power.offcore (BigSurfPower bsp-link=1), the block its off-core entry forwards from.
template <class List, class Req>
bsp::offcore::Block *powerOffCore(const List *kern) {
    bsp::offcore::Block *b = reinterpret_cast<bsp::offcore::Block *>(uintptr_t(powerBlock<List, Req>(kern, "offcore")));
    return bsp::offcore::usable(b) ? b : nullptr;
}

// Link::interactiveCpus: the CPUs enforce sends Interactive wake-ups to. 0 (unknown = all) whenever the stock
// function places them: off, shadow, no enabled snapshot, or an
// Interactive rule of prefer ANY. Parked cores are left out unless the whole cluster is parked.
inline CpuMask linkInteractiveCpus(Enable e, const PolicySnapshot *s) {
    if (e != Enable::Enforce || !s || !s->enabled) return 0;
    const Rule &r = s->rules[row(PClass::Interactive)];
    if (r.prefer == Prefer::Any) return 0;
    const CpuMask cluster = clusterOf(s->topology, r.prefer), open = CpuMask(cluster & ~s->knobs.parked);
    return open ? open : cluster;
}

enum class EnableResult : uint8_t { Ok, Unchanged, Invalid, NotInstalled, WatchdogNotArmed, NoShadow, ShadowErrors, SelfOff };
inline const char *enableResultName(EnableResult r) {
    static const char *const names[] = {"ok", "unchanged", "invalid", "route not installed", "watchdog not armed",
                                        "no shadow decision this boot", "shadow counted errors this boot",
                                        "enforce switched itself off this boot"};
    return unsigned(r) < 8 ? names[unsigned(r)] : "?";
}
// What enforce needs to have happened on this boot: shadow decisions made with no error counted (the hook's
// inputs were exercised before they change scheduling), and no self-off since.
struct EnforceGate { uint64_t shadowDecisions, shadowErrors, violations; };

// 0 off, 1 shadow, 2 enforce. armed() is asked only on a transition up (off to shadow, anything to enforce):
// the watchdog is checked when the state changes, never per hook call. Stepping down is always allowed.
template <class Armed>
EnableResult decideEnable(Enable current, int64_t requested, bool installed, const EnforceGate &gate, Armed &armed,
                          Enable &next) {
    if (requested < 0 || requested > 2) return EnableResult::Invalid;
    next = Enable(requested);
    if (next == Enable::Off) return current == Enable::Off ? EnableResult::Unchanged : EnableResult::Ok;
    if (!installed) return EnableResult::NotInstalled;
    if (current == next) return EnableResult::Unchanged;
    if (next == Enable::Shadow) {
        if (current == Enable::Enforce) return EnableResult::Ok;
    } else {
        if (gate.violations) return EnableResult::SelfOff;
        if (!gate.shadowDecisions) return EnableResult::NoShadow;
        if (gate.shadowErrors) return EnableResult::ShadowErrors;
    }
    if (!armed()) return EnableResult::WatchdogNotArmed;
    return EnableResult::Ok;
}

// ---- Snapshot channel (6.2) ----
// Two buffers; the writer (thread context, one at a time under the kext's lock) fills the one not
// published, stores its address, then calls sync(): mp_rendezvous_no_intrs with an empty action. The hook
// runs with interrupts off and loads the pointer once, so after the rendezvous no CPU still holds the old
// buffer and the next publication may overwrite it.
// Plain data, zero-initialized, so the kext holds it as a global without a constructor.
struct Channel {
    PolicySnapshot buffer[2];
    PolicySnapshot *published;
    HfiTable hfi;                // latest complete power-kext sample, protected by the policy lock
    uint32_t publications, rejections;
    InputError lastError;
    uint8_t prevCore, aboveUI;   // the kext's #39 F3 switches, stamped into every snapshot it publishes
    uint64_t kernelTask;         // resolved kernel_task pointer, stamped alongside knobs

    PolicySnapshot &inactive() { return published == &buffer[0] ? buffer[1] : buffer[0]; }
    template <class Sync> void swap(PolicySnapshot &next, Sync &sync) {
        next.knobs.prevCore = prevCore;
        next.knobs.aboveUI = aboveUI;
        next.kernelTask = kernelTask;
        updateHfi(next, hfi);
        __atomic_store_n(&published, &next, __ATOMIC_RELEASE);
        sync();
    }
    template <class Sync> void builtin(const Topology &t, uint8_t layout, uint32_t numer, uint32_t denom, Sync &sync) {
        PolicySnapshot &next = inactive();
        builtinSnapshot(next, t, layout, numer, denom);
        swap(next, sync);
    }
    template <class Resolve, class Sync>
    InputError daemon(const PolicyInput &in, size_t length, const Topology &t, uint8_t layout, uint32_t numer,
                      uint32_t denom, Resolve &resolve, Sync &sync) {
        PolicySnapshot &next = inactive();
        lastError = buildSnapshot(next, in, length, t, layout, numer, denom, resolve);
        if (lastError != InputError::None) { ++rejections; return lastError; }
        swap(next, sync);
        ++publications;
        return lastError;
    }
    // Called by the sleepable registry sampler under the policy lock. Score
    // changes leave readers on the same policy, including the built-in one.
    void feedback(const HfiTable &table) {
        if (!__builtin_memcmp(&hfi, &table, sizeof(table))) return;
        hfi = table;
        if (published) updateHfi(*published, hfi);
    }
    // The daemon's connection closed: its table and overrides stop applying; the built-in balanced one does.
    template <class Sync> bool daemonGone(const Topology &t, uint8_t layout, uint32_t numer, uint32_t denom, Sync &sync) {
        if (!published || published->source != SnapshotSource::Daemon) return false;
        builtin(t, layout, numer, denom, sync);
        return true;
    }
};

// ---- #698 per-dispatch bind: the off-core callout ----
// H1 binds only once the kext's off-core callout is called from the slot thread_dispatch calls (pmDispatch
// +0xe0), because that callout is the only place a bind ends. BigSurfPower alone writes that slot (#746): its
// entry forwards each call to the one client registered in its off-core block (OffCore.hpp), and the block says
// `forwarding` only once that entry is in its registered table and pmInitComplete has run, so Registered means
// every switch reaches the callout. Registered once, at the first transition to enforce with
// bigsurf-sched-bind=1, and never removed: this kext cannot unload (a started Lilu plugin's kern_stop fails), and
// a bind made at any time is cleared at that thread's next switch. Pending: requested, no transition to enforce
// yet. Every other value leaves bind off and is tried again at the next transition to enforce.
enum class BindArm : uint8_t { NotRequested, Armed, NoPower, NotForwarding, Taken, Pending };
inline const char *bindArmName(BindArm a) {
    static const char *const names[] = {"off", "on (BigSurfPower off-core client)",
                                        "unavailable (no BigSurfPower off-core block: BigSurfPower absent or no bsp-link=1)",
                                        "unavailable (BigSurfPower forwards no off-core calls: no PM table registered)",
                                        "unavailable (BigSurfPower off-core client slot taken)",
                                        "requested (registered at enforce)"};
    return unsigned(a) < 6 ? names[unsigned(a)] : "?";
}
// requested: bigsurf-sched-bind=1. block: powerOffCore's result (null when absent). fn: the callout.
inline BindArm armBindClient(bool requested, bsp::offcore::Block *block, bsp::offcore::Fn fn) {
    if (!requested) return BindArm::NotRequested;
    if (!block) return BindArm::NoPower;
    switch (bsp::offcore::registerClient(block, fn)) {
    case bsp::offcore::Reg::Registered: return BindArm::Armed;
    case bsp::offcore::Reg::NotForwarding: return BindArm::NotForwarding;
    case bsp::offcore::Reg::Taken: return BindArm::Taken;
    case bsp::offcore::Reg::NoBlock: break;
    }
    return BindArm::NoPower;
}
}  // namespace bss
