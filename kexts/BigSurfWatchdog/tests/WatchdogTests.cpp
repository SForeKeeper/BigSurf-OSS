// Host tests for the watchdog decision logic the kext runs (Watchdog.hpp).
#include "../Watchdog.hpp"
#include <cassert>
#include <cstdio>
#include <cstring>
#include <initializer_list>

static unsigned checks;
#define CHECK(x) do { ++checks; assert(x); } while (0)

using namespace bsw;
static constexpr uint64_t S = NsPerS;

static Watchdog armedAt(uint64_t t, uint32_t timeout = DefaultTimeoutS) {
    Watchdog w;
    Config c; c.timeoutS = timeout;
    w.configure(c);
    CHECK(w.beat(t, BeatComplete) == 0 && w.mode == Mode::Armed);
    return w;
}

static void arguments() {
    struct { const char *in; bool enabled; uint32_t timeout; bool invalid; } cases[] = {
        {nullptr, true, 120, false}, {"0", false, 120, false}, {"1", true, 120, false},
        {"30", true, 30, false}, {"300", true, 300, false}, {"3600", true, 3600, false},
        {"29", true, 120, true}, {"2", true, 120, true}, {"3601", true, 120, true},
        {"99999999999999", true, 120, true}, {"", true, 120, true}, {"12x", true, 120, true},
        {"-5", true, 120, true}, {"off", true, 120, true},
    };
    for (auto &c : cases) {
        Config r = parseArgument(c.in);
        CHECK(r.enabled == c.enabled && r.timeoutS == c.timeout && r.invalid == c.invalid);
    }
}

static void arming() {
    Watchdog w;
    w.configure(Config{});
    // Disarmed until the first complete beat, however long that takes.
    CHECK(!w.check(10000 * S, false) && w.mode == Mode::WaitingForBeat);
    // Phase entries and failures are not beats.
    for (uint32_t p = PhaseDisk; p < PhaseCount; ++p) CHECK(w.beat(5 * S, p) == 0);
    CHECK(w.beat(5 * S, FailureFlag | PhaseNet << 12 | 55) == 0);
    CHECK(w.mode == Mode::WaitingForBeat && w.beats == 0 && w.failPhase == PhaseNet && w.failErrno == 55);
    CHECK(w.phase == PhaseSpawn);
    CHECK(w.beat(6 * S, BeatComplete) == 0 && w.mode == Mode::Armed && w.beats == 1 && w.phase == PhaseIdle);
    // A disabled watchdog never arms.
    Config off; off.enabled = false;
    Watchdog d; d.configure(off);
    CHECK(d.beat(1, BeatComplete) == 0 && d.mode == Mode::Disabled && !d.check(1000 * S, false));
}

static void malformedWrites() {
    Watchdog w = armedAt(S);
    const uint32_t bad[] = {PhaseCount, 6, 0xffff, FailureFlag, FailureFlag | PhaseCount << 12,
                            FailureFlag | 0xf << 12, 0x20000 | PhaseDisk, FailureFlag | 0x40000 | PhaseDisk << 12, 0xffffffffu};
    for (uint32_t v : bad) CHECK(w.beat(2 * S, v) == 22);
    CHECK(w.beats == 1 && w.lastBeatNs == S && w.failures == 0);
}

static void ageCheck() {
    Watchdog w = armedAt(100 * S);
    CHECK(!w.check(100 * S + 119 * S, false));
    CHECK(!w.check(219 * S + S - 1, false));
    // A beat resets the age.
    CHECK(w.beat(200 * S, BeatComplete) == 0);
    CHECK(!w.check(319 * S, false));
    CHECK(w.check(320 * S, false) && w.mode == Mode::Fired);
    // Fires once; nothing re-arms it.
    CHECK(w.beat(321 * S, BeatComplete) == 0 && w.mode == Mode::Fired && !w.check(1000 * S, false));
    // A clock that reads earlier than the last beat never fires.
    Watchdog back = armedAt(500 * S);
    CHECK(!back.check(10 * S, false));
    // The timeout from the boot-arg is used.
    Watchdog shortW = armedAt(0, 30);
    CHECK(!shortW.check(29 * S, false) && shortW.check(30 * S, false));
}

static void stalledPhaseStillFires() {
    // The daemon enters a phase and never finishes: no beat, so it fires.
    Watchdog w = armedAt(10 * S);
    CHECK(w.beat(20 * S, PhaseNet) == 0);
    CHECK(!w.check(129 * S, false) && w.check(130 * S, false));
    CHECK(w.phase == PhaseNet && w.phaseNs == 20 * S);
    // A check that keeps failing (no complete beat) fires the same way.
    Watchdog f = armedAt(0);
    for (uint64_t t = 10; t < 130; t += 10) CHECK(f.beat(t * S, FailureFlag | PhaseDisk << 12 | 5) == 0);
    CHECK(f.check(120 * S, false) && f.failures == 12);
}

static void shutdownAndSleep() {
    // The kernel's shutdown flag disarms for good.
    Watchdog w = armedAt(0);
    CHECK(!w.check(500 * S, true) && w.mode == Mode::ShuttingDown);
    CHECK(w.beat(501 * S, BeatComplete) == 0 && w.mode == Mode::ShuttingDown && !w.check(1000 * S, false));
    // Power-off and restart notifications do the same, from any live mode, asleep included.
    for (Power e : {Power::WillPowerOff, Power::WillRestart}) {
        Watchdog p = armedAt(0);
        p.power(e, 1 * S);
        CHECK(p.mode == Mode::ShuttingDown && !p.check(1000 * S, false));
        p.power(Power::HasPoweredOn, 2 * S);
        CHECK(p.mode == Mode::ShuttingDown);
        Watchdog q; q.configure(Config{}); q.power(e, 1 * S);
        CHECK(q.mode == Mode::ShuttingDown && q.beat(1, BeatComplete) == 0 && q.mode == Mode::ShuttingDown);
        Watchdog a = armedAt(0);
        a.power(Power::WillSleep, 1 * S);
        a.power(e, 2 * S);
        CHECK(a.mode == Mode::ShuttingDown && !a.sampling());
        a.power(Power::HasPoweredOn, 3 * S);
        CHECK(a.mode == Mode::ShuttingDown && !a.check(1000 * S, false));
    }
    // Sleep pauses the deadline; beats while asleep do not count. The wake resumes armed with the
    // deadline counted from the wake, not from the stale beat.
    Watchdog s = armedAt(0);
    s.power(Power::WillSleep, 10 * S);
    CHECK(s.mode == Mode::Asleep && !s.check(1000 * S, false) && s.sleeps == 1);
    CHECK(s.beat(1001 * S, BeatComplete) == 0 && s.mode == Mode::Asleep && s.beats == 1);
    s.power(Power::WillSleep, 1002 * S);  // the full-to-dark change, then the dark-to-sleep WillSleep
    CHECK(s.sleeps == 1);
    s.power(Power::HasPoweredOn, 5000 * S);
    CHECK(s.mode == Mode::Armed && s.wakes == 1 && s.resumedNs == 5000 * S);
    CHECK(!s.check(5119 * S, false) && s.check(5120 * S, false));
    // A beat after the wake moves the deadline on as usual.
    Watchdog r = armedAt(0);
    r.power(Power::WillSleep, 10 * S);
    r.power(Power::HasPoweredOn, 600 * S);
    CHECK(r.beat(650 * S, BeatComplete) == 0 && r.mode == Mode::Armed);
    CHECK(!r.check(769 * S, false) && r.check(770 * S, false));
    // The second wake message (capability DidChange, then HasPoweredOn) does not move the deadline.
    Watchdog d = armedAt(0);
    d.power(Power::WillSleep, 10 * S);
    d.power(Power::HasPoweredOn, 600 * S);
    d.power(Power::HasPoweredOn, 700 * S);
    CHECK(d.resumedNs == 600 * S && d.wakes == 1 && d.check(720 * S, false));
    // A sleep before the first beat wakes still waiting for it.
    Watchdog w0; w0.configure(Config{});
    w0.power(Power::WillSleep, 5 * S);
    w0.power(Power::HasPoweredOn, 700 * S);
    CHECK(w0.mode == Mode::WaitingForBeat && !w0.check(5000 * S, false));
    // HasPoweredOn without a sleep (boot) changes nothing.
    Watchdog b = armedAt(0);
    b.power(Power::HasPoweredOn, 50 * S);
    CHECK(b.mode == Mode::Armed && b.resumedNs == 0 && b.wakes == 0 && b.check(120 * S, false));
    // Disabled ignores power events.
    Watchdog off; off.configure(parseArgument("0"));
    off.power(Power::WillSleep, 1 * S);
    CHECK(off.mode == Mode::Disabled);
}

// The root domain's messages to a priority client (xnu IOPMrootDomain, the R2 2026-11-20 kernel log:
// apps get kIOMessageSystemWillSleep, the watchdog only kIOMessageSystemCapabilityChange f->9).
static void powerMessages() {
    Power e = Power::WillRestart;
    CHECK(powerEvent(MsgWillSleep, nullptr, &e) && e == Power::WillSleep);
    CHECK(powerEvent(MsgHasPoweredOn, nullptr, &e) && e == Power::HasPoweredOn);
    CHECK(powerEvent(MsgWillPowerOff, nullptr, &e) && e == Power::WillPowerOff);
    CHECK(powerEvent(MsgWillRestart, nullptr, &e) && e == Power::WillRestart);
    const uint32_t full = 0x1 | CapGraphics | 0x4 | 0x8, dark = 0x1, none = 0;
    const CapabilityChange fullToDarkWill {CapWillChange, full, dark}, fullToDarkDid {CapDidChange, full, dark},
        darkToFullWill {CapWillChange, dark, full}, darkToFullDid {CapDidChange, dark, full},
        darkToSleep {CapWillChange, dark, none}, fullToSleep {CapWillChange, full, none},
        audioOnly {CapWillChange, full, full & ~0x4u};
    CHECK(powerEvent(MsgCapabilityChange, &fullToDarkWill, &e) && e == Power::WillSleep);
    CHECK(powerEvent(MsgCapabilityChange, &fullToSleep, &e) && e == Power::WillSleep);
    CHECK(powerEvent(MsgCapabilityChange, &darkToFullDid, &e) && e == Power::HasPoweredOn);
    e = Power::WillRestart;
    CHECK(!powerEvent(MsgCapabilityChange, &fullToDarkDid, &e));
    CHECK(!powerEvent(MsgCapabilityChange, &darkToFullWill, &e));
    CHECK(!powerEvent(MsgCapabilityChange, &darkToSleep, &e));
    CHECK(!powerEvent(MsgCapabilityChange, &audioOnly, &e));
    CHECK(!powerEvent(MsgCapabilityChange, nullptr, &e));  // a short or missing argument
    CHECK(!powerEvent(0xe0000270 /* kIOMessageCanSystemSleep */, nullptr, &e));
    CHECK(!powerEvent(0xe0000320 /* kIOMessageSystemWillPowerOn */, nullptr, &e) && e == Power::WillRestart);
}

struct TickCount { unsigned ticks = 0, samples = 0, fires = 0; };

// One tick a second from `from` to `to` (exclusive), as watchdogThread does; the daemon beats every 10 s
// while `beating`. Counts the sampler entries and fires.
static void run(Watchdog &w, uint64_t from, uint64_t to, bool beating, TickCount &c) {
    for (uint64_t t = from; t < to; ++t) {
        if (beating && t % 10 == 0) w.beat(t * S, BeatComplete);
        const TickVerdict v = w.tick(t * S, false);
        ++c.ticks; c.samples += v.sample; c.fires += v.fire;
        if (v.fire) return;
    }
}

// R4 2026-11-21: pmset sleepnow, the daemon stops beating through the sleep and the image write, and the
// armed watchdog panicked 120 s after the last beat. Now a 10-minute sleep passes with no fire and no sampler
// entry, and the wake gives the daemon a full timeout.
static void sleepAcrossTenMinutes() {
    Watchdog w = armedAt(0);
    TickCount awake, asleep, after;
    run(w, 1, 100, true, awake);
    CHECK(awake.fires == 0 && awake.samples == awake.ticks);
    Power e;
    const CapabilityChange fullToDark {CapWillChange, 0x1 | CapGraphics, 0x1}, darkToFull {CapDidChange, 0x1, 0x1 | CapGraphics};
    CHECK(powerEvent(MsgCapabilityChange, &fullToDark, &e));
    w.power(e, 100 * S);
    run(w, 100, 700, false, asleep);
    CHECK(asleep.ticks == 600 && asleep.fires == 0 && asleep.samples == 0 && w.mode == Mode::Asleep);
    CHECK(powerEvent(MsgCapabilityChange, &darkToFull, &e));
    w.power(e, 700 * S);
    CHECK(powerEvent(MsgHasPoweredOn, nullptr, &e));
    w.power(e, 701 * S);
    // The daemon resumes 30 s after the wake: no fire, sampling every tick.
    run(w, 700, 730, false, after);
    run(w, 730, 1000, true, after);
    CHECK(after.fires == 0 && after.samples == after.ticks && after.ticks == 300);
    // A daemon that never comes back after the wake still restarts the Surface, one timeout after the wake.
    Watchdog dead = armedAt(0);
    dead.power(Power::WillSleep, 50 * S);
    dead.power(Power::HasPoweredOn, 650 * S);
    TickCount gone;
    run(dead, 650, 2000, false, gone);
    CHECK(gone.fires == 1 && gone.ticks == 121 && dead.mode == Mode::Fired);
    // Shutdown: no sampler entry once the root domain says power-off.
    Watchdog down = armedAt(0);
    down.power(Power::WillPowerOff, 1 * S);
    TickCount off;
    run(down, 1, 600, false, off);
    CHECK(off.fires == 0 && off.samples == 0);
}

static void daemonStop() {
    Watchdog w = armedAt(0);
    w.daemonStop();
    CHECK(w.mode == Mode::Stopped && !w.check(1000 * S, false));
    // launchd restarts the daemon: its first beat re-arms.
    CHECK(w.beat(1000 * S, BeatComplete) == 0 && w.mode == Mode::Armed);
    CHECK(w.check(1120 * S, false));
    // SIGTERM while asleep: the wake keeps it stopped until the next beat.
    Watchdog s = armedAt(0);
    s.power(Power::WillSleep, 1 * S);
    s.daemonStop();
    CHECK(s.mode == Mode::Asleep);
    s.power(Power::HasPoweredOn, 600 * S);
    CHECK(s.mode == Mode::Stopped && !s.check(5000 * S, false));
    CHECK(s.beat(5000 * S, BeatComplete) == 0 && s.mode == Mode::Armed);
}

static void testHook() {
    Watchdog idle; idle.configure(Config{});
    CHECK(idle.simulateMissedBeats(0) == 16 && !idle.testIgnoringBeats);
    Watchdog w = armedAt(100 * S);
    CHECK(w.simulateMissedBeats(105 * S) == 0 && w.testIgnoringBeats);
    // Beats keep arriving but no longer count; it fires one timeout after the last real one.
    for (uint64_t t = 110; t < 220; t += 10) CHECK(w.beat(t * S, BeatComplete) == 0);
    CHECK(w.beats == 1 && w.lastBeatNs == 100 * S);
    CHECK(!w.check(219 * S, false) && w.check(220 * S, false));
    // Shutdown still wins over the test hook.
    Watchdog d = armedAt(0);
    CHECK(d.simulateMissedBeats(1) == 0);
    CHECK(!d.check(200 * S, true) && d.mode == Mode::ShuttingDown);
}

static NetCandidate iface(const char *name, uint32_t unit, uint16_t flags, uint64_t in, uint64_t out,
                          uint32_t type = IftEther, bool hwaddr = true) {
    NetCandidate c {};
    std::snprintf(c.name, sizeof(c.name), "%s", name);
    c.unit = unit; c.type = type; c.flags = flags; c.hwaddr = hwaddr; c.in = in; c.out = out;
    return c;
}

// The Surface's Ethernet-family list (kit 37 session): the hidden enN ones come
// first, en0 (USB adapter) last; awdl, llw, ap, anpi and bridge are in the family too.
static uint32_t surfaceList(NetCandidate *c, uint64_t en0in, uint64_t en1in) {
    uint32_t n = 0;
    c[n++] = iface("en", 20, IffUp, 0, 0);
    c[n++] = iface("en", 13, IffUp, 0, 0);
    c[n++] = iface("en", 1, IffUp, en1in, 100);
    c[n++] = iface("en", 128, 0, 0, 0);
    c[n++] = iface("anpi", 0, IffUp, 0, 0);
    c[n++] = iface("anpi", 1, IffUp, 0, 0);
    c[n++] = iface("ap", 1, 0, 0, 0);
    c[n++] = iface("awdl", 0, IffUp, 5, 9);
    c[n++] = iface("llw", 0, IffUp, 5, 9);
    c[n++] = iface("bridge", 0, IffUp, 0, 0, 209);
    c[n++] = iface("en", 2, IffUp, 0, 0);
    c[n++] = iface("en", 3, IffUp, 0, 0, IftEther, false);  // no hardware address
    c[n++] = iface("lo", 0, IffUp | IffLoopback, 50, 50);
    c[n++] = iface("en", 0, IffUp, en0in, 900);
    return n;
}

static void netSelection() {
    NetCandidate c[NetCandidates];
    uint32_t chosen[NetSlots], left = 9;
    const uint32_t n = surfaceList(c, 1000, 116);
    const uint32_t taken = selectNet(c, n, chosen, NetSlots, &left);
    // en0, en1, en2, en13, en20, en128: the six enN with addresses, unit order.
    const uint32_t want[] = {0, 1, 2, 13, 20, 128};
    CHECK(taken == 6 && left == 0);
    for (uint32_t k = 0; k < taken; ++k) CHECK(std::strcmp(c[chosen[k]].name, "en") == 0 && c[chosen[k]].unit == want[k]);

    // More eligible than slots: active ones (up or with packets) win over idle
    // ones, lowest units first within each group; en0 and en1 always stay.
    NetCandidate m[NetCandidates];
    uint32_t k = 0;
    for (uint32_t u = 30; u > 20; --u) m[k++] = iface("en", u, 0, 0, 0);  // idle, down
    m[k++] = iface("en", 1, 0, 3, 0);                                       // down but carried packets
    for (uint32_t u = 10; u < 17; ++u) m[k++] = iface("en", u, IffUp, 0, 0);
    m[k++] = iface("en", 0, IffUp, 7, 7);
    const uint32_t got = selectNet(m, k, chosen, NetSlots, &left);
    const uint32_t want2[] = {0, 1, 10, 11, 12, 13, 14, 15};
    CHECK(got == NetSlots && left == k - NetSlots);
    for (uint32_t i = 0; i < got; ++i) CHECK(m[chosen[i]].unit == want2[i]);

    // A list longer than NetCandidates is read up to NetCandidates entries.
    NetCandidate big[NetCandidates + 4];
    for (uint32_t i = 0; i < NetCandidates + 4; ++i) big[i] = iface("en", 100 - i, IffUp, 1, 1);
    CHECK(selectNet(big, NetCandidates + 4, chosen, NetSlots, &left) == NetSlots && left == NetCandidates - NetSlots);
    CHECK(m[0].unit == 30 && big[NetCandidates - 1].unit == 100 - (NetCandidates - 1));
    CHECK(big[chosen[0]].unit == 100 - (NetCandidates - 1));

    // Nothing eligible.
    NetCandidate none[2] = {iface("awdl", 0, IffUp, 1, 1), iface("lo", 0, IffUp | IffLoopback, 1, 1)};
    CHECK(selectNet(none, 2, chosen, NetSlots, &left) == 0 && left == 0);
}

static void netProgress() {
    NetCandidate c[NetCandidates];
    uint32_t chosen[NetSlots], left = 0;
    NetProbe p {};
    uint32_t n = surfaceList(c, 1000, 116);
    uint32_t taken = selectNet(c, n, chosen, NetSlots, &left);
    p.update(10 * S, c, chosen, taken, left);
    CHECK(p.slot[0].used && p.slot[0].unit == 0 && p.slot[0].inNs == 10 * S && p.slot[0].outNs == 10 * S);
    CHECK(p.slot[1].unit == 1 && p.samples == 1 && p.sampledNs == 10 * S && !p.slot[6].used);
    // en0 keeps receiving but stops sending; en1 goes silent both ways.
    for (uint64_t t = 11; t <= 40; ++t) {
        n = surfaceList(c, 1000 + t, 116);
        taken = selectNet(c, n, chosen, NetSlots, &left);
        p.update(t * S, c, chosen, taken, left);
    }
    CHECK(p.slot[0].inNs == 40 * S && p.slot[0].outNs == 10 * S && p.slot[0].in == 1040);
    CHECK(p.slot[1].inNs == 10 * S && p.slot[1].outNs == 10 * S);
    // A re-attached interface whose counters restart counts as progress.
    n = surfaceList(c, 1040, 0);
    taken = selectNet(c, n, chosen, NetSlots, &left);
    p.update(41 * S, c, chosen, taken, left);
    CHECK(p.slot[1].inNs == 41 * S && p.slot[1].outNs == 10 * S && p.slot[1].in == 0);
    CHECK(p.slot[0].inNs == 40 * S);
    // en0 detached: it leaves the table and the others move up, keeping their times.
    taken = selectNet(c, n - 1, chosen, NetSlots, &left);
    p.update(42 * S, c, chosen, taken, left);
    CHECK(p.slot[0].unit == 1 && p.slot[0].inNs == 41 * S && !p.slot[5].used);
    // Re-attached later: a first sight is progress at that time.
    taken = selectNet(c, n, chosen, NetSlots, &left);
    p.update(43 * S, c, chosen, taken, left);
    CHECK(p.slot[0].unit == 0 && p.slot[0].inNs == 43 * S && p.leftOut == 0 && p.samples == 34);
}

static DiskReading disk(uint64_t id, const char *bsd, uint64_t reads, uint64_t writes, bool usb = false) {
    DiskReading d {};
    d.id = id;
    std::strncpy(d.bsd, bsd, sizeof(d.bsd) - 1);
    d.reads = reads;
    d.writes = writes;
    d.usb = usb;
    if (usb) { d.portLocation = 0x14100000; d.portStatus = 0x1305; d.connects = 1; }
    return d;
}

// The Surface's two disks as the registry lists them (#646): the internal NVMe
// (disk0) and the Ugreen ASM2362 boot disk on PH01 (disk1), plus a disk image.
static void diskProgress() {
    uint32_t chosen[DiskSlots], left = 9;
    DiskReading r[6] = {disk(0x3ec, "disk1", 124800, 42522, true), disk(0x340, "disk0", 900, 50),
                        disk(0x900, "disk5", 10, 0)};
    uint32_t taken = selectDisks(r, 3, chosen, &left);
    CHECK(taken == 3 && left == 0 && r[chosen[0]].id == 0x340 && r[chosen[1]].id == 0x3ec && r[chosen[2]].id == 0x900);
    DiskProbe p {};
    p.update(10 * S, r, chosen, taken, left);
    CHECK(p.slot[1].used && p.slot[1].opsNs == 10 * S && p.slot[1].faultNs == 0 && p.slot[1].r.usb);
    CHECK(!p.slot[3].used && p.samples == 1);

    // The root disk stops completing while disk0 keeps going: disk1's still time
    // stays at the last completion, disk0's follows each sample.
    r[0].writes += 3;
    p.update(11 * S, r, chosen, taken, left);
    for (uint64_t t = 12; t <= 120; ++t) {
        r[1].reads += 1;
        p.update(t * S, r, chosen, taken, left);
    }
    CHECK(p.slot[1].opsNs == 11 * S && p.slot[0].opsNs == 120 * S && p.slot[1].faultNs == 0);
    // A transport retry (BOT timeout and reset) is a fault, not progress.
    r[0].retries = 1;
    p.update(121 * S, r, chosen, taken, left);
    CHECK(p.slot[1].opsNs == 11 * S && p.slot[1].faultNs == 121 * S);
    p.update(122 * S, r, chosen, taken, left);
    CHECK(p.slot[1].faultNs == 121 * S);
    // A reconnect on the port is a fault too.
    r[0].connects = 2;
    p.update(123 * S, r, chosen, taken, left);
    CHECK(p.slot[1].faultNs == 123 * S && p.slot[1].opsNs == 11 * S);

    // The disk re-attaches under a new registry ID with counters from zero: a first sight.
    r[0] = disk(0xa00, "disk1", 0, 0, true);
    taken = selectDisks(r, 3, chosen, &left);
    p.update(124 * S, r, chosen, taken, left);
    CHECK(taken == 3 && p.slot[1].r.id == 0x900 && p.slot[2].r.id == 0xa00 && p.slot[2].opsNs == 124 * S);
    CHECK(p.slot[2].faultNs == 0 && p.slot[1].opsNs == 10 * S);
    // Same ID, counters backwards: progress.
    r[0].reads = 5;
    p.update(125 * S, r, chosen, taken, left);
    r[0].reads = 2;
    p.update(126 * S, r, chosen, taken, left);
    CHECK(p.slot[2].opsNs == 126 * S);

    // More disks than slots: the lowest registry IDs (the physical disks attach first) stay.
    DiskReading many[6] = {disk(0x950, "disk7", 0, 0), disk(0x3ec, "disk1", 1, 1, true), disk(0x940, "disk6", 0, 0),
                           disk(0x900, "disk5", 0, 0), disk(0x340, "disk0", 1, 1), disk(0x930, "disk4", 0, 0)};
    taken = selectDisks(many, 6, chosen, &left);
    const uint64_t want[] = {0x340, 0x3ec, 0x900, 0x930};
    CHECK(taken == DiskSlots && left == 2);
    for (uint32_t k = 0; k < taken; ++k) CHECK(many[chosen[k]].id == want[k]);
    CHECK(selectDisks(many, 0, chosen, &left) == 0 && left == 0);
}

// #648: the port's properties as XNU's XML serializer writes them (OSNumber::serialize,
// OSDictionary::serialize with ID attributes), read by the kext through xmlInteger.
static void portXml() {
    uint64_t v = 0;
    CHECK(xmlInteger("<integer size=\"32\">0x1305</integer>", nullptr, &v) && v == 0x1305);
    CHECK(xmlInteger("<integer size=\"64\" ID=\"3\">0x1000000014100000</integer>", nullptr, &v) &&
          v == 0x1000000014100000ull);
    CHECK(xmlInteger("<integer size=\"32\">4869</integer>", nullptr, &v) && v == 4869);
    const char *dict = "<dict ID=\"0\"><key>kPortStatEOF2ViolationCurrentConnectCount</key>"
                       "<integer size=\"32\" ID=\"1\">0x0</integer><key>kPortStatPowerStateTime</key><dict ID=\"2\">"
                       "<key>kPowerStateOff</key><string ID=\"3\">0ms (0%)</string></dict>"
                       "<key>kPortStatConnectCount</key><integer size=\"32\" ID=\"4\">0x2</integer>"
                       "<key>kPortStatEnumerationFailureCount</key><integer size=\"32\" ID=\"5\">0x0</integer></dict>";
    CHECK(xmlInteger(dict, "kPortStatConnectCount", &v) && v == 2);
    CHECK(xmlInteger(dict, "kPortStatEnumerationFailureCount", &v) && v == 0);
    // A key that is a prefix of another does not match the longer one; a key whose value is no integer fails.
    CHECK(!xmlInteger(dict, "kPortStat", &v));
    CHECK(!xmlInteger(dict, "kPortStatPowerStateTime", &v));
    CHECK(!xmlInteger(dict, "kPortStatMissing", &v));
    v = 7;
    CHECK(!xmlInteger("<string>port</string>", nullptr, &v) && v == 7);
    CHECK(!xmlInteger("<integer size=\"32\"></integer>", nullptr, &v) && v == 7);
}

namespace {
struct TestReq {
    void *p;
    int lock;
    uintptr_t oldptr;
    size_t oldlen, oldidx;
    int (*oldfunc)(TestReq *, const void *, size_t);
    uintptr_t newptr;
    size_t newlen, newidx;
    int (*newfunc)(TestReq *, void *, size_t);
};

struct TestOid;
struct TestOidList { TestOid *slh_first; };
struct TestOid {
    TestOidList *oid_parent;
    struct { TestOid *sle_next; } oid_link;
    int oid_number, oid_kind;
    void *oid_arg1;
    int oid_arg2;
    const char *oid_name;
    int (*oid_handler)(TestOid *, void *, int, TestReq *);
};

bsp::Link testLinkBlock {bsp::LinkVersion, sizeof(bsp::Link), nullptr, 0, 0, {}, {}, 0};
int testLinkError = 0;
unsigned testLinkCalls = 0;

int testLinkHandler(TestOid *, void *, int, TestReq *req) {
    ++testLinkCalls;
    if (testLinkError) return testLinkError;
    if (req->newptr) return 1;
    const uint64_t addr = reinterpret_cast<uintptr_t>(&testLinkBlock);
    return req->oldfunc(req, &addr, sizeof(addr));
}

int testModeHandler(TestOid *, void *, int, TestReq *) { return 0; }
}  // namespace

// Resolution of kern.bigsurf_power.link and pausing of ifnet/IORegistry sampling during runtime dark standby
// while keeping the stall deadline and thread_call timestamp probe active (#1041).
static void standbyAndPowerLink() {
    TestOidList kern {}, kernMutable {}, powerChildren {};
    TestOid anchor {}, node {}, mode {}, link {};
    anchor = {nullptr, {nullptr}, SysctlMutableAnchor, 0, &kernMutable, 0, "", nullptr};
    node = {&kernMutable, {nullptr}, 101, SysctlTypeNode, &powerChildren, 0, "bigsurf_power", nullptr};
    mode = {&powerChildren, {&link}, 100, 3 /* string */, nullptr, 0, "mode", testModeHandler};
    link = {&powerChildren, {nullptr}, 101, SysctlTypeOpaque, nullptr, 0, "link", testLinkHandler};
    kern.slh_first = &anchor;
    kernMutable.slh_first = &node;
    powerChildren.slh_first = &mode;

    auto find = [&] { return powerLink<TestOidList, TestReq>(&kern); };
    CHECK(find() == &testLinkBlock && testLinkCalls == 1);
    testLinkBlock.size = sizeof(bsp::Link) + 8;  // forward-compatible size >= sizeof(bsp::Link)
    CHECK(find() == &testLinkBlock);
    testLinkBlock.size = sizeof(bsp::Link) - 1;  // truncated block refused
    CHECK(find() == nullptr);
    testLinkBlock.size = sizeof(bsp::Link);
    testLinkBlock.version = bsp::LinkVersion + 1;  // mismatched version refused
    CHECK(find() == nullptr);
    testLinkBlock.version = bsp::LinkVersion;
    testLinkError = 1;  // handler error (EPERM) refused
    CHECK(find() == nullptr);
    testLinkError = 0;
    link.oid_kind = 3;  // non-opaque OID refused without calling handler
    const unsigned callsBefore = testLinkCalls;
    CHECK(find() == nullptr && testLinkCalls == callsBefore);
    link.oid_kind = SysctlTypeOpaque;
    mode.oid_link.sle_next = nullptr;  // BigSurfPower without bsp-link=1
    CHECK(find() == nullptr);
    mode.oid_link.sle_next = &link;
    kernMutable.slh_first = nullptr;  // BigSurfPower not loaded yet
    CHECK(find() == nullptr);
    kernMutable.slh_first = &node;

    // Runtime dark standby (pmset displaysleepnow with disablesleep=1): CapGraphics stays set so the watchdog stays
    // Armed. Before link resolution (nullptr) and when standby == 0, both probe and net/disk samplers run; across a
    // 66 s standby window (standby == 1), probe keeps running while net/disk skip all 66 ticks, then resume on the
    // very first tick after standby clears to 0.
    Watchdog w = armedAt(0);
    CHECK(samplePeerIo(true, bsp::linkStandby(nullptr)));
    bsp::Link *resolved = find();
    CHECK(resolved == &testLinkBlock);
    __atomic_store_n(&resolved->standby, 0, __ATOMIC_RELEASE);
    {
        const TickVerdict v = w.tick(1 * S, false);
        CHECK(v.sample && samplePeerIo(v.sample, bsp::linkStandby(resolved)));
    }
    __atomic_store_n(&resolved->standby, 1, __ATOMIC_RELEASE);
    unsigned probeEntries = 0, ioEntries = 0;
    for (uint64_t t = 2; t < 68; ++t) {
        if (t % 10 == 0) CHECK(w.beat(t * S, BeatComplete) == 0);
        const TickVerdict v = w.tick(t * S, false);
        CHECK(!v.fire && v.armed && v.sample);
        probeEntries += v.sample;
        ioEntries += samplePeerIo(v.sample, bsp::linkStandby(resolved));
    }
    CHECK(probeEntries == 66 && ioEntries == 0);
    __atomic_store_n(&resolved->standby, 0, __ATOMIC_RELEASE);
    {
        const TickVerdict v = w.tick(68 * S, false);
        CHECK(!v.fire && v.sample && samplePeerIo(v.sample, bsp::linkStandby(resolved)));
    }

    // Stall timeout safety is never weakened during runtime standby: if beats stop while standby == 1, the watchdog
    // fires at the exact 120 s timeout.
    Watchdog stalled = armedAt(10 * S);
    __atomic_store_n(&resolved->standby, 1, __ATOMIC_RELEASE);
    {
        const TickVerdict before = stalled.tick(129 * S, false);
        CHECK(!before.fire && before.sample && !samplePeerIo(before.sample, bsp::linkStandby(resolved)));
        const TickVerdict fire = stalled.tick(130 * S, false);
        CHECK(fire.fire && !fire.sample && !samplePeerIo(fire.sample, bsp::linkStandby(resolved)));
        CHECK(stalled.mode == Mode::Fired);
    }
    __atomic_store_n(&resolved->standby, 0, __ATOMIC_RELEASE);
    CHECK(!samplePeerIo(false, false));
}

int main() {
    portXml();
    netSelection();
    netProgress();
    diskProgress();
    arguments();
    arming();
    malformedWrites();
    ageCheck();
    stalledPhaseStillFires();
    shutdownAndSleep();
    powerMessages();
    sleepAcrossTenMinutes();
    daemonStop();
    testHook();
    standbyAndPowerLink();
    std::printf("WatchdogTests: %u checks passed\n", checks);
    return 0;
}
