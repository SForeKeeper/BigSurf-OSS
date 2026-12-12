#pragma once
// Restart-on-stall decision logic (#113). Pure: the kernel glue in
// BigSurfWatchdog.cpp feeds it times and events under one spinlock and acts on
// its verdict; tests/WatchdogTests.cpp runs the same code on the host.
#include <stddef.h>
#include <stdint.h>
#include "../BigSurfPower/Link.hpp"

namespace bsw {

constexpr uint32_t DefaultTimeoutS = 120;
constexpr uint32_t MinTimeoutS = 30;
constexpr uint32_t MaxTimeoutS = 3600;
constexpr uint64_t NsPerS = 1000000000ULL;

// bigsurf-watchdog=<value>: absent or 1 = on at 120 s, 0 = off, 30..3600 = on
// with that many seconds. Anything else keeps the default so a typo neither
// removes the safety net nor sets a timeout short enough to reboot-loop.
struct Config {
    bool enabled = true;
    uint32_t timeoutS = DefaultTimeoutS;
    bool invalid = false;
};

inline Config parseArgument(const char *value) {
    Config config;
    if (!value) return config;
    uint64_t number = 0;
    const char *p = value;
    if (!*p) { config.invalid = true; return config; }
    for (; *p; ++p) {
        if (*p < '0' || *p > '9' || number > MaxTimeoutS) { config.invalid = true; return config; }
        number = number * 10 + uint64_t(*p - '0');
    }
    if (number == 0) config.enabled = false;
    else if (number == 1) {}
    else if (number >= MinTimeoutS && number <= MaxTimeoutS) config.timeoutS = uint32_t(number);
    else config.invalid = true;
    return config;
}

// The heartbeat daemon writes these to kern.bigsurf_watchdog.beat.
enum Phase : uint32_t { PhaseIdle = 0, PhaseDisk = 1, PhaseNet = 2, PhaseLaunchd = 3, PhaseSpawn = 4, PhaseCount = 5 };
constexpr uint32_t BeatComplete = 0;
constexpr uint32_t FailureFlag = 0x10000;  // value = FailureFlag | phase << 12 | errno (12 bits)

enum class Mode : uint8_t { Disabled, WaitingForBeat, Armed, Stopped, Asleep, ShuttingDown, Fired };
enum class Power : uint8_t { WillSleep, HasPoweredOn, WillPowerOff, WillRestart };

// Root-domain messages to a priority sleep/wake client (IOKit/IOMessage.h, iokit_common_msg; the kext
// static_asserts them) and the capability-change fields it reads (IOPMSystemCapabilityChangeParameters).
constexpr uint32_t MsgWillPowerOff = 0xe0000250, MsgWillSleep = 0xe0000280, MsgHasPoweredOn = 0xe0000300,
                   MsgWillRestart = 0xe0000310, MsgCapabilityChange = 0xe0000340;
constexpr uint32_t CapWillChange = 0x1, CapDidChange = 0x2;  // kIOPMSystemCapabilityWillChange/DidChange
constexpr uint32_t CapGraphics = 0x2;                        // kIOPMSystemCapabilityGraphics

struct CapabilityChange {
    uint32_t changeFlags, from, to;
};

// Maps a root-domain message to a watchdog power event; false for every other message.
//
// A sleep from full wake starts with the full-to-dark capability change: the root domain tells the apps
// kIOMessageSystemWillSleep, then sends kernel priority clients only kIOMessageSystemCapabilityChange
// (graphics lost) and enters dark wake, where the sleep can stay blocked (R2 2026-11-20: "System sleep
// prevented by kPMPCIUnsupported") and user space no longer beats reliably. Priority clients see
// kIOMessageSystemWillSleep only at the later dark-to-sleep step, and after a wake into dark wake they see
// neither kIOMessageSystemHasPoweredOn nor the next WillSleep until graphics returns (xnu IOPMrootDomain
// _systemMessageClientMask: kernel clients are notified only around a full wake). So graphics lost counts
// as the sleep and graphics regained (DidChange) as the wake, next to the plain messages.
inline bool powerEvent(uint32_t message, const CapabilityChange *cap, Power *event) {
    switch (message) {
    case MsgWillSleep: *event = Power::WillSleep; return true;
    case MsgHasPoweredOn: *event = Power::HasPoweredOn; return true;
    case MsgWillPowerOff: *event = Power::WillPowerOff; return true;
    case MsgWillRestart: *event = Power::WillRestart; return true;
    case MsgCapabilityChange:
        if (!cap) return false;
        if ((cap->changeFlags & CapWillChange) && (cap->from & CapGraphics) && !(cap->to & CapGraphics)) {
            *event = Power::WillSleep;
            return true;
        }
        if ((cap->changeFlags & CapDidChange) && !(cap->from & CapGraphics) && (cap->to & CapGraphics)) {
            *event = Power::HasPoweredOn;
            return true;
        }
        return false;
    default: return false;
    }
}

// What one watchdog tick does, decided under the lock.
struct TickVerdict {
    bool fire;    // restart now
    bool sample;  // enter the thread_call liveness probe, and net/disk unless runtime standby holds
    bool armed;
};

// Network and disk samplers walk ifnet and IORegistry; skip them during BigSurfPower runtime dark standby so
// 1 Hz ticks do not allocate registry dictionaries or wake worker CPUs, while keeping the stall deadline and the
// lock-free thread_call timestamp probe active (#1041).
inline bool samplePeerIo(bool sampleVerdict, bool standbyActive) { return sampleVerdict && !standbyActive; }

// Resolution of kern.bigsurf_power.link (BigSurfPower bsp-link=1, Link.hpp) over xnu's sysctl__kern_children
// (host tests pass mirror types). BigSurfPower owns the block and never unloads, so a resolved pointer stays
// valid for the boot; null when BigSurfPower is absent, has not published the OID yet, or uses another layout.
constexpr int SysctlTypeMask = 0xf, SysctlTypeNode = 1, SysctlTypeOpaque = 5;
constexpr int SysctlMutableAnchor = int(0x80000000u);  // OID_MUTABLE_ANCHOR (INT_MIN)

inline bool sysctlNameIs(const char *a, const char *b) {
    if (!a) return false;
    for (; *a && *a == *b; ++a, ++b) {}
    return *a == *b;
}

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

template <class Req> struct LinkRequest {
    Req req;
    uint8_t bytes[sizeof(uint64_t)];
    static int out(Req *r, const void *p, size_t l) {
        LinkRequest *self = reinterpret_cast<LinkRequest *>(r);
        size_t room = r->oldlen - r->oldidx, n = l < room ? l : room;
        for (size_t i = 0; i < n; ++i) self->bytes[r->oldidx + i] = static_cast<const uint8_t *>(p)[i];
        r->oldidx += l;
        return n == l ? 0 : 12;  // ENOMEM
    }
    static int in(Req *, void *, size_t) { return 1; }  // EPERM
};

template <class List, class Req>
bsp::Link *powerLink(const List *kern) {
    auto node = sysctlChild(kern, "bigsurf_power");
    if (!node || (node->oid_kind & SysctlTypeMask) != SysctlTypeNode || node->oid_handler) return nullptr;
    auto oid = sysctlChild(static_cast<const List *>(node->oid_arg1), "link");
    if (!oid || (oid->oid_kind & SysctlTypeMask) != SysctlTypeOpaque || !oid->oid_handler) return nullptr;
    static_assert(offsetof(LinkRequest<Req>, req) == 0, "out() recovers the buffer from the request");
    LinkRequest<Req> r {};
    r.req.oldptr = decltype(r.req.oldptr)(reinterpret_cast<uintptr_t>(r.bytes));
    r.req.oldlen = sizeof(uint64_t);
    r.req.oldfunc = &LinkRequest<Req>::out;
    r.req.newfunc = &LinkRequest<Req>::in;
    r.req.lock = 1;
    if (oid->oid_handler(oid, oid->oid_arg1, oid->oid_arg2, &r.req) || r.req.oldidx != sizeof(uint64_t))
        return nullptr;
    uint64_t address = 0;
    for (unsigned i = 0; i < sizeof(address); ++i) address |= uint64_t(r.bytes[i]) << (8 * i);
    bsp::Link *l = reinterpret_cast<bsp::Link *>(uintptr_t(address));
    return l && l->version == bsp::LinkVersion && l->size >= sizeof(bsp::Link) ? l : nullptr;
}

struct Watchdog {
    Config config;
    Mode mode = Mode::WaitingForBeat;
    uint64_t lastBeatNs = 0, beats = 0;
    uint32_t phase = PhaseIdle;
    uint64_t phaseNs = 0;
    uint32_t failPhase = PhaseIdle, failErrno = 0;
    uint64_t failNs = 0, failures = 0;
    bool testIgnoringBeats = false;
    uint64_t testNs = 0;
    Mode sleptFrom = Mode::WaitingForBeat;  // the mode to resume after wake
    uint64_t resumedNs = 0;                 // the deadline counts from here after a wake
    uint64_t sleeps = 0, wakes = 0;

    // No constructor: the kernel's static instance is constant-initialised.
    void configure(const Config &c) { config = c; mode = c.enabled ? Mode::WaitingForBeat : Mode::Disabled; }

    bool accepting() const { return mode == Mode::WaitingForBeat || mode == Mode::Armed || mode == Mode::Stopped; }

    // The samplers read IOKit and ifnet state; none of it runs while the system sleeps or shuts down.
    bool sampling() const { return mode != Mode::Asleep && mode != Mode::ShuttingDown && mode != Mode::Fired; }

    // Returns 0 or an errno for the sysctl write.
    int beat(uint64_t now, uint32_t value) {
        if (value & FailureFlag) {
            const uint32_t p = (value >> 12) & 0xf;
            if ((value & ~0x1ffffU) || p == PhaseIdle || p >= PhaseCount) return 22;  // EINVAL
            failPhase = p; failErrno = value & 0xfff; failNs = now; ++failures;
            return 0;
        }
        if (value >= PhaseCount) return 22;
        if (value != BeatComplete) { phase = value; phaseNs = now; return 0; }
        phase = PhaseIdle; phaseNs = now;
        if (!accepting() || testIgnoringBeats) return 0;
        lastBeatNs = now; ++beats; mode = Mode::Armed;
        return 0;
    }

    // SIGTERM in the daemon (shutdown, launchctl bootout). A later beat re-arms.
    void daemonStop() {
        if (mode == Mode::Armed || mode == Mode::WaitingForBeat) mode = Mode::Stopped;
        else if (mode == Mode::Asleep) sleptFrom = Mode::Stopped;
    }

    // Test hook: beats stop counting, so the stall verdict follows one timeout
    // after the last real beat. Only meaningful while armed.
    int simulateMissedBeats(uint64_t now) {
        if (mode != Mode::Armed) return 16;  // EBUSY
        testIgnoringBeats = true; testNs = now;
        return 0;
    }

    // Sleep pauses the deadline; the wake resumes the mode the sleep found. An armed watchdog resumes armed
    // with the deadline counted from the wake, so the daemon gets one full timeout to beat again.
    void power(Power event, uint64_t now) {
        if (mode == Mode::Disabled || mode == Mode::Fired || mode == Mode::ShuttingDown) return;
        switch (event) {
        case Power::WillSleep:
            if (mode == Mode::Asleep) break;
            sleptFrom = mode; mode = Mode::Asleep; ++sleeps;
            break;
        case Power::HasPoweredOn:
            if (mode != Mode::Asleep) break;
            mode = sleptFrom; ++wakes;
            if (mode == Mode::Armed) resumedNs = now;
            break;
        case Power::WillPowerOff: case Power::WillRestart: mode = Mode::ShuttingDown; break;
        }
    }

    // Called once a second from the watchdog thread. True means restart now.
    bool check(uint64_t now, bool systemShuttingDown) {
        if (mode != Mode::Armed) return false;
        if (systemShuttingDown) { mode = Mode::ShuttingDown; return false; }
        const uint64_t base = resumedNs > lastBeatNs ? resumedNs : lastBeatNs;
        if (now < base || now - base < uint64_t(config.timeoutS) * NsPerS) return false;
        mode = Mode::Fired;
        return true;
    }

    TickVerdict tick(uint64_t now, bool systemShuttingDown) {
        TickVerdict v;
        v.fire = check(now, systemShuttingDown);
        v.sample = !v.fire && sampling();
        v.armed = mode == Mode::Armed;
        return v;
    }
};

// Per-interface packet progress (#113): a thread_call reads the Ethernet-family
// interfaces' counters once a second, picks the physical NICs among them and feeds
// them here; the panic line then says how long each one's receive and transmit
// counts had been still. Receive still moving means the NIC and its driver were
// alive during the stall.
//
// The Ethernet family also holds awdl, llw, ap, anpi and bridge interfaces and
// macOS's hidden enN ones (the Surface lists more than ten). The hang question
// needs the wired adapter and the Wi-Fi card, both named enN, so only an "en"
// interface of type IFT_ETHER with a non-zero hardware address is a candidate;
// up or having carried packets ranks before idle, and the chosen set is shown in
// unit order.
constexpr uint32_t NetSlots = 8;
constexpr uint32_t NetCandidates = 32;  // interfaces read per sample
constexpr uint32_t IftEther = 0x6;      // IFT_ETHER
constexpr uint16_t IffUp = 0x1, IffLoopback = 0x8;

struct NetCandidate {
    char name[16];  // ifnet_name, without the unit
    uint32_t unit, type;
    uint16_t flags;
    bool hwaddr;    // a non-zero 6-byte link-layer address
    uint64_t in, out;
};

inline bool netEligible(const NetCandidate &c) {
    return c.name[0] == 'e' && c.name[1] == 'n' && c.name[2] == 0 && c.type == IftEther && c.hwaddr &&
           !(c.flags & IffLoopback);
}

// Picks up to max eligible candidates (max <= NetSlots) into chosen as indexes
// into c, in ascending unit order, and returns how many: active ones (up or with
// packets) first, lowest units first. *leftOut gets the eligible ones that did not
// fit. At most NetCandidates entries of c are read.
inline uint32_t selectNet(const NetCandidate *c, uint32_t n, uint32_t *chosen, uint32_t max, uint32_t *leftOut) {
    if (n > NetCandidates) n = NetCandidates;
    uint32_t eligible = 0, taken = 0, used = 0;  // used: bit i set once c[i] is chosen
    for (uint32_t i = 0; i < n; ++i) eligible += netEligible(c[i]);
    for (int pass = 0; pass < 2; ++pass) {
        while (taken < max) {
            uint32_t best = n;
            for (uint32_t i = 0; i < n; ++i) {
                if ((used >> i & 1) || !netEligible(c[i])) continue;
                const bool active = (c[i].flags & IffUp) || c[i].in || c[i].out;
                if (active != (pass == 0)) continue;
                if (best == n || c[i].unit < c[best].unit) best = i;
            }
            if (best == n) break;
            used |= 1u << best;
            chosen[taken++] = best;
        }
    }
    *leftOut = eligible - taken;
    for (uint32_t i = 1; i < taken; ++i)
        for (uint32_t j = i; j > 0 && c[chosen[j]].unit < c[chosen[j - 1]].unit; --j) {
            const uint32_t t = chosen[j];
            chosen[j] = chosen[j - 1];
            chosen[j - 1] = t;
        }
    return taken;
}

struct NetCounter {
    bool used;
    uint32_t unit;
    uint64_t in, out, inNs, outNs;
};

struct NetProbe {
    NetCounter slot[NetSlots];
    uint64_t sampledNs, samples;
    uint32_t leftOut;  // eligible interfaces that did not fit in the last sample

    // The chosen interfaces' counters at now, in display order. An interface keeps
    // its still times by unit number while it stays chosen; a first sight or a
    // counter that went backwards (a re-attached interface) counts as progress.
    void update(uint64_t now, const NetCandidate *c, const uint32_t *chosen, uint32_t n, uint32_t left) {
        NetCounter next[NetSlots];
        for (uint32_t k = 0; k < NetSlots; ++k) {
            next[k].used = false;
            if (k >= n) continue;
            const NetCandidate &r = c[chosen[k]];
            NetCounter v{true, r.unit, r.in, r.out, now, now};
            for (const auto &s : slot) {
                if (!s.used || s.unit != r.unit) continue;
                if (r.in == s.in) v.inNs = s.inNs;
                if (r.out == s.out) v.outNs = s.outNs;
                break;
            }
            next[k] = v;
        }
        for (uint32_t k = 0; k < NetSlots; ++k) slot[k] = next[k];
        leftOut = left;
        sampledNs = now;
        ++samples;
    }
};

// Per-disk I/O progress (#646): a second thread_call reads each
// IOBlockStorageDriver's "Statistics" dictionary once a second (its OSNumbers are
// the driver's live counters, IOBlockStorageDriver::_statistics), and, for a disk
// behind USB, the nearest port's published port-status and connect and
// enumeration-failure counts. The panic line then says how long each disk had
// completed no read or write and whether the transport retried, failed or
// reconnected meanwhile. Operations count at completion, so a stall with the
// daemon in its disk phase and the root disk's operations still says no request
// came back from below the block driver; operations moving says the block layer
// kept completing.
constexpr uint32_t DiskSlots = 4;

// AppleUSBHostPort keeps "port-status" and "port-statistics" as objects of its own
// that serialize as an <integer> and a <dict> (ioreg prints them so), not as an
// OSNumber and an OSDictionary: copyProperty returns them and OSDynamicCast fails
// (#648, watchdog 006 readout "walk 9 AppleUSB20XHCIPort t" on the Surface). The
// kext reads them from their XML serialization, as OSNumber::serialize writes it:
// <integer size="32">0x1305</integer>, inside a dict after <key>NAME</key>.
// With key null the first <integer> counts. Returns false when there is none.
inline bool xmlInteger(const char *xml, const char *key, uint64_t *out) {
    auto find = [](const char *s, const char *what) -> const char * {
        for (; s && *s; ++s) {
            const char *a = s, *b = what;
            while (*b && *a == *b) { ++a; ++b; }
            if (!*b) return s;
        }
        return nullptr;
    };
    const char *p = xml;
    if (key) {
        // "<key>" NAME "</key>", NAME without markup (the port's statistics keys are plain).
        for (p = find(p, "<key>"); p; p = find(p + 1, "<key>")) {
            const char *a = p + 5, *b = key;
            while (*b && *a == *b) { ++a; ++b; }
            if (!*b && find(a, "</key>") == a) { p = a; break; }
        }
        if (!p) return false;
        // p is at "</key>"; the value is the next element and must be an integer.
        const char *next = p + 6;
        while (*next == ' ' || *next == '\n' || *next == '\t') ++next;
        if (find(next, "<integer") != next) return false;
        p = next;
    } else {
        p = find(p, "<integer");
        if (!p) return false;
    }
    while (*p && *p != '>') ++p;
    if (*p != '>') return false;
    ++p;
    uint64_t v = 0;
    int digits = 0;
    if (p[0] == '0' && (p[1] == 'x' || p[1] == 'X')) {
        for (p += 2; ; ++p, ++digits) {
            const char c = *p;
            const int d = c >= '0' && c <= '9' ? c - '0' : c >= 'a' && c <= 'f' ? c - 'a' + 10
                        : c >= 'A' && c <= 'F' ? c - 'A' + 10 : -1;
            if (d < 0) break;
            v = (v << 4) | uint64_t(d);
        }
    } else {
        for (; *p >= '0' && *p <= '9'; ++p, ++digits) v = v * 10 + uint64_t(*p - '0');
    }
    if (!digits || *p != '<') return false;
    *out = v;
    return true;
}

struct DiskReading {
    uint64_t id;  // registry entry ID of the IOBlockStorageDriver
    char bsd[12];  // BSD name of its whole-disk IOMedia, "" when none
    uint64_t reads, writes, retries, errors;  // read+write retries and errors
    bool usb;  // a USB port was found above it
    uint64_t portLocation, portStatus, connects, enumFailures;
    // Where the port walk stopped when it found no port (#648): the number of
    // ancestors it read, the class of the last one, and why it stopped:
    // 'c' the controller's PCI device, 'r' no parent, 'd' the depth limit,
    // 't' a "port-status" whose serialization holds no integer (walkEnd is then
    // the class of that object).
    uint32_t walkDepth;
    char walkEnd[28];
    char walkWhy;
};

struct DiskCounter {
    bool used;
    DiskReading r;
    uint64_t opsNs;    // last time reads+writes changed (or first sight)
    uint64_t faultNs;  // last time retries, errors, connects or enumeration failures changed (0: never)
};

// Up to DiskSlots readings in ascending registry ID order; returns how many fit
// in chosen (indexes into r). *leftOut gets the rest.
inline uint32_t selectDisks(const DiskReading *r, uint32_t n, uint32_t *chosen, uint32_t *leftOut) {
    uint32_t taken = 0;
    for (uint32_t i = 0; i < n; ++i) {
        uint32_t j = taken < DiskSlots ? taken++ : DiskSlots;
        if (j == DiskSlots) {
            if (r[i].id >= r[chosen[DiskSlots - 1]].id) continue;
            j = DiskSlots - 1;
        }
        chosen[j] = i;
        for (; j > 0 && r[chosen[j]].id < r[chosen[j - 1]].id; --j) {
            const uint32_t t = chosen[j];
            chosen[j] = chosen[j - 1];
            chosen[j - 1] = t;
        }
    }
    *leftOut = n - taken;
    return taken;
}

struct DiskProbe {
    DiskCounter slot[DiskSlots];
    uint64_t sampledNs, samples;
    uint32_t leftOut;

    // A disk keeps its times by registry ID while it stays chosen; a first sight or
    // an operation count that went backwards counts as progress.
    void update(uint64_t now, const DiskReading *r, const uint32_t *chosen, uint32_t n, uint32_t left) {
        DiskCounter next[DiskSlots];
        for (uint32_t k = 0; k < DiskSlots; ++k) {
            next[k].used = false;
            if (k >= n) continue;
            const DiskReading &d = r[chosen[k]];
            DiskCounter v{true, d, now, 0};
            for (const auto &s : slot) {
                if (!s.used || s.r.id != d.id) continue;
                if (d.reads + d.writes == s.r.reads + s.r.writes) v.opsNs = s.opsNs;
                const bool fault = d.retries != s.r.retries || d.errors != s.r.errors ||
                                   d.connects != s.r.connects || d.enumFailures != s.r.enumFailures;
                v.faultNs = fault ? now : s.faultNs;
                break;
            }
            next[k] = v;
        }
        for (uint32_t k = 0; k < DiskSlots; ++k) slot[k] = next[k];
        leftOut = left;
        sampledNs = now;
        ++samples;
    }
};

inline const char *phaseName(uint32_t p) {
    static const char *const names[PhaseCount] = {"idle", "disk", "net", "launchd", "spawn"};
    return p < PhaseCount ? names[p] : "?";
}

inline const char *modeName(Mode m) {
    switch (m) {
    case Mode::Disabled: return "disabled";
    case Mode::WaitingForBeat: return "waiting-for-first-beat";
    case Mode::Armed: return "armed";
    case Mode::Stopped: return "stopped-by-daemon";
    case Mode::Asleep: return "asleep";
    case Mode::ShuttingDown: return "shutting-down";
    case Mode::Fired: return "fired";
    }
    return "?";
}

}  // namespace bsw
