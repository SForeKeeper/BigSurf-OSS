// Host tests of StandbyB2.hpp's B2Cycle, the production ordering, rollback and relight-retry code BigSurfPower runs
// under its standby gate. The seams stand in for BigSurfXe's standby platform function, the package/PMC sample and
// the runtime-C10 gate. The faults are what those return on the Surface: a display commit that times out in link
// training or panel power (-ETIMEDOUT), BigSurfXe refusing a call during a system sleep or an unload (-EBUSY), the
// service not being reachable, a failed boundary sample and a runtime-C10 gate that does not open or drain. For
// macOS display sleep: a framebuffer relighting its head before the entry reaches BigSurfXe, a forcewake domain
// that does not acknowledge when the GT is put back (-EIO), and BigSurfXe running one of its stages (-EBUSY).
// The PMC's LTR_IGN hold is a register the double keeps as one flag; its seams cannot fail, so what is checked is
// where the hold and the release fall among the other steps and that no way out of an interval leaves it set.
// Interval CPU, uncore and telemetry holds (#1041) run the production CstDemoteHold + StandbyEpbHold
// (MSR_PKG_CST_CONFIG_CONTROL 0xe2 and MSR_IA32_ENERGY_PERF_BIAS 0x1b0 piggybacked on the same rendezvous passes, with
// injected #GP read/write/readback/restore faults and shared package/module bit scopes), UncoreLimitHold
// (MSR_UNCORE_RATIO_LIMIT 0x620 standby ceiling clamp and restore), Engine::enterStandby / leaveStandby
// (IA32_HWP_REQUEST StandbyRow 0xc0001901 / 0xc0001501 switch and restore before DISPLAY_ON), and StandbyTelemetryGate.
// The everyday mode's tests run the same pipeline under Controller::armEveryday: repeated display sleeps and
// wakes, the missing deadline, and each of the faults above ending the mode for the boot.
#include "../StandbyB2.hpp"
#include "../Engine.hpp"
#include "../Link.hpp"
#include "../Telemetry.hpp"
#include <cassert>
#include <cstdint>
#include <cstring>
#include <vector>

using namespace bsp::standby;

namespace {

enum Event { DisplayOff, Capture, Start, Stop, DisplayOn, DisplaySlept };
constexpr int32_t Busy = -16, NoDev = -19, TimedOut = -60, NoAck = -5;
// Surface Lunar Lake MSR_PKG_CST_CONFIG_CONTROL firmware value (BigSurfPowerEngine IORegistry property, 25G241).
constexpr uint64_t FirmwareCstConfig = UINT64_C(0x74008008);
constexpr uint64_t HeldCstConfig = UINT64_C(0x00008008);
constexpr uint64_t FirmwareUncoreLimit = UINT64_C(0x042c);
constexpr uint64_t HeldUncoreLimit = UINT64_C(0x0408);
constexpr uint64_t FirmwareEpb = UINT64_C(6);
constexpr uint64_t HeldEpb = UINT64_C(15);
constexpr uint64_t CapsP = UINT64_C(0x01051937), CapsE = UINT64_C(0x01041523);

struct CstMsr {
    uint64_t value {FirmwareCstConfig};
    uint64_t stickyMask {};  // hardware bits that ignore clearing
    unsigned reads {}, writes {};
    unsigned failReadAt {}, failWriteAt {};
};

struct EpbMsr {
    uint64_t value {FirmwareEpb};
    unsigned reads {}, writes {};
    unsigned failReadAt {}, failWriteAt {};
};

struct UncoreMsr {
    uint64_t value {FirmwareUncoreLimit};
    unsigned reads {}, writes {};
    unsigned failReadAt {}, failWriteAt {};
};

struct HwpSim {
    struct CpuIo {
        uint64_t enable {1}, caps {CapsP}, request {0x3701};
        bool read(uint32_t m, uint64_t &v) {
            v = m == bsp::Enable ? enable : m == bsp::Capabilities ? caps : request;
            return true;
        }
        bool write(uint32_t m, uint64_t v) {
            if (m == bsp::Enable) enable |= v;
            else if (m == bsp::Request) request = v;
            return true;
        }
    };
    bsp::CPU cpus[bsp::MaxCPUs] {};
    CpuIo io[StandbyCPUs] {};
    bsp::engine::Engine engine {};
    bsp::engine::StandbyHold hold {};
    bsp::engine::Mode requested {bsp::engine::Mode::Performance};
    bool lifecycleRunning {true};
    unsigned tickRearms {};

    HwpSim() {
        bsp::Options opts = bsp::engine::startupOptions(bsp::Options {});
        for (unsigned i = 0; i < StandbyCPUs; ++i) {
            auto &c = cpus[i];
            c.seen = c.valid = true;
            c.type = i < 4 ? 0x40 : 0x20;
            c.apic = i * 2;
            c.signature = 0xb06d1;
            c.features = (1U << 7) | (1U << 8) | (1U << 10);
            c.perfFeatures = CpuPerfFeatureEpb;
            io[i].caps = i < 4 ? CapsP : CapsE;
            io[i].enable = 0;
            io[i].request = 0x8000ff01;
            bsp::apply(c, io[i], opts);
            assert(c.applied);
        }
        bsp::engine::start(engine, cpus, opts, bsp::engine::Mode::Performance);
    }
    void commit(uint64_t now) {
        for (unsigned i = 0; i < StandbyCPUs; ++i)
            bsp::engine::commit(engine.cpu[i], cpus[i], io[i], bsp::engine::row(engine, cpus[i]), engine.cap.capped);
        if (!bsp::engine::finish(engine, cpus, now))
            for (unsigned i = 0; i < StandbyCPUs; ++i) bsp::engine::commitStatic(engine.cpu[i], cpus[i], io[i]);
    }
    static StandbyHwpMode mapMode(bsp::engine::State s, bsp::engine::Mode m, bool standby = false) {
        if (s == bsp::engine::State::Off) return StandbyHwpMode::Off;
        if (s == bsp::engine::State::Static) return StandbyHwpMode::Static;
        if (s == bsp::engine::State::Stopped) return StandbyHwpMode::Stopped;
        if (standby) return StandbyHwpMode::Standby;
        return m == bsp::engine::Mode::Performance ? StandbyHwpMode::Performance :
               m == bsp::engine::Mode::Balanced ? StandbyHwpMode::Balanced : StandbyHwpMode::Saver;
    }
};

// One scripted answer of BigSurfXe to DISPLAY_OFF, DISPLAY_SLEPT or DISPLAY_ON.
struct XeAnswer {
    bool called {true};
    uint32_t transitioned {1};
    int32_t transitionRc {}, beforeRc {}, afterRc {}, recoveryRc {};
    uint32_t headsAsleep {}, gtReleased {};
    int32_t gtRc {};  // this call's GT step result; 0 leaves Fake::gtRc
};

struct Fake final : B2Seams {
    std::vector<Event> events;
    uint64_t now {100};
    XeAnswer off;
    XeAnswer slept = asleepAnswer();  // DISPLAY_SLEPT: one head asleep, no head held, the GT released
    std::vector<XeAnswer> on;  // consumed front to back; an empty list answers with a successful relight
    bool captureOk {true}, stopOk {true};
    Failure startFailure {Failure::None};
    // LTR_IGN holds every ignore bit. ltrHolds counts the holds taken; ltrAtCapture is the flag at each sample.
    bool ltrHeld {};
    unsigned ltrHolds {};
    std::vector<bool> ltrAtCapture;
    // 0xe2 C-state auto-demotion, 0x1b0 EPB powersave, 0x620 uncore ceiling, HWP StandbyRow and -bsp-telemetry holds.
    CstMsr cstMsr[StandbyCPUs] {};
    EpbMsr epbMsr[StandbyCPUs] {};
    UncoreMsr uncoreMsr {};
    bool cstSharedScopes {};  // bits 30:29 package-shared across 0..7, bits 28:25 module-shared across E-cores 4..7
    CstDemoteHold cstHold {};
    StandbyEpbHold epbHold {};
    UncoreLimitHold uncoreHold {};
    unsigned cpuRendezvousPasses {};
    std::vector<bool> tuningAtCapture;
    bsp::Link link {bsp::LinkVersion, sizeof(bsp::Link), nullptr, 0, 0, {}, {}, 0};
    HwpSim hwp {};
    bsp::StandbyTelemetryGate telemetryGate {};
    bool telemetryEnabled {true};
    unsigned skippedSamplesDuringInterval {};
    unsigned telemetryRearms {};
    int32_t gtRc {};  // BigSurfXe's GT step result, the same for both calls
    unsigned disarms {};  // stopRuntime calls that disarm the runtime-C10 admission

    uint64_t nowNS() override { return now; }
    // The cycle reuses one request and one sample for all its calls. Each must arrive empty: BigSurfXe's answer is
    // read from the request's fields, and the production sample ORs its per-CPU valid bits into the snapshot.
    bool xe(uint32_t action, bsxe_standby_request &request) override {
        assert(request.version == BSXE_STANDBY_ABI_VERSION && request.size == sizeof(request) && request.action == action);
        assert(!request.rc && !request.transitioned && !request.transition_rc && !request.recovery_rc &&
               !request.gt_rc && !request.heads_asleep && !request.gt_released && !request.before.valid &&
               !request.after.valid);
        XeAnswer answer;
        if (action == BSXE_STANDBY_DISPLAY_OFF) {
            events.push_back(DisplayOff);
            answer = off;
        } else if (action == BSXE_STANDBY_DISPLAY_SLEPT) {
            events.push_back(DisplaySlept);
            answer = slept;
        } else {
            assert(action == BSXE_STANDBY_DISPLAY_ON);
            // Device tolerances, 0xe2 auto-demotion, 0x1b0 EPB, 0x620 uncore limit, HWP mode and telemetry are restored before relight().
            assert(!ltrHeld && !cstHold.active && !epbHold.active && !uncoreHold.active &&
                   !bsp::engine::standbyActive(hwp.hold) && !bsp::telemetryQuieted(telemetryGate));
            events.push_back(DisplayOn);
            if (!on.empty()) { answer = on.front(); on.erase(on.begin()); }
        }
        request.transitioned = answer.transitioned;
        request.transition_rc = answer.transitionRc;
        request.before_rc = answer.beforeRc;
        request.after_rc = answer.afterRc;
        request.recovery_rc = answer.recoveryRc;
        request.gt_rc = answer.gtRc ? answer.gtRc : gtRc;
        request.heads_asleep = answer.headsAsleep;
        request.gt_released = answer.gtReleased;
        request.rc = answer.transitionRc ? answer.transitionRc : answer.beforeRc ? answer.beforeRc : answer.afterRc;
        request.before.valid = BSXE_STANDBY_DISPLAY_STATE;
        request.after.valid = BSXE_STANDBY_DC_STATE;
        return answer.called;
    }
    bool capture(Snapshot &snapshot) override {
        assert(!snapshot.timeNS && !snapshot.packageValid && !snapshot.coreValidMask && !snapshot.xeTransitioned &&
               !snapshot.xeGtRc && !snapshot.xeBefore.valid && !snapshot.xeAfter.valid &&
               !snapshot.cstDemote.active && !snapshot.standbyEpb.active && !snapshot.uncoreLimit.active &&
               !snapshot.standbyHwp.applied && !snapshot.telemetryPause.paused);
        events.push_back(Capture);
        ltrAtCapture.push_back(ltrHeld);
        platformAtCapture.push_back(pepdActive);
        tuningAtCapture.push_back(cstHold.active && epbHold.active && uncoreHold.active &&
                                  bsp::engine::standbyActive(hwp.hold) && bsp::telemetryQuieted(telemetryGate));
        snapshot.timeNS = now;
        snapshot.packageValid = captureOk;
        return captureOk;
    }
    bool pepdActive {};
    bool inversePending {};
    std::vector<bool> platformAtCapture;
    int32_t entryRc {}, exitRc {};
    int32_t enterDisplayPlatform(uint32_t &attempted) override {
        assert(!pepdActive && !inversePending && !ltrHeld && !cstHold.active);
        pepdActive = true;
        attempted = 7;
        return entryRc;
    }
    int32_t leaveDisplayPlatform(uint32_t &pending) override {
        assert((pepdActive && events.back() == Capture) || inversePending);
        pepdActive = false;
        inversePending = exitRc != 0;
        pending = exitRc ? 1 : 0;
        return exitRc;
    }
    // No CPU may ask for C10 before the PMC disregards tolerances and tuning holds 0xe2/0x1b0/0x620/HWP/telemetry.
    Failure startRuntime() override {
        assert(pepdActive && ltrHeld && cstHold.active && epbHold.active && uncoreHold.active &&
               bsp::engine::standbyActive(hwp.hold) && bsp::telemetryQuieted(telemetryGate));
        for (unsigned n = 0; n < skippedSamplesDuringInterval; ++n)
            assert(bsp::skipTelemetrySample(telemetryGate));
        events.push_back(Start);
        return startFailure;
    }
    bool stopRuntime(bool disarm) override { events.push_back(Stop); disarms += disarm; return stopOk; }
    // The hold follows the entry sample, which so reads the running LTR_IGN; a second hold would save the held
    // value as the running one.
    void holdLtr() override {
        assert(!ltrHeld && !events.empty() && events.back() == Capture);
        ltrHeld = true;
        ++ltrHolds;
    }
    // The release follows the boundary sample, which so reads LTR_IGN as the interval held it.
    void releaseLtr() override {
        assert(!events.empty() && events.back() == Capture);
        ltrHeld = false;
    }
    void holdTuning() override {
        assert(ltrHeld && !cstHold.active && !epbHold.active && !uncoreHold.active &&
               !bsp::engine::standbyActive(hwp.hold) && !bsp::telemetryQuieted(telemetryGate) &&
               !bsp::linkStandby(&link));
        __atomic_store_n(&link.standby, 1u, __ATOMIC_RELEASE);
        holdStandbyCpuMsrs(
            cstHold, epbHold,
            [&] {
                ++cpuRendezvousPasses;
                for (unsigned cpu = 0; cpu < StandbyCPUs; ++cpu) {
                    if (!hwp.cpus[cpu].seen) continue;
                    auto io = makeCstIo(cpu);
                    saveCstDemoteCpu(cstHold, cpu, io);
                    saveStandbyEpbCpu(epbHold, cpu, (hwp.cpus[cpu].perfFeatures & CpuPerfFeatureEpb) != 0, io);
                }
            },
            [&] {
                ++cpuRendezvousPasses;
                for (unsigned cpu = 0; cpu < StandbyCPUs; ++cpu) {
                    if (!hwp.cpus[cpu].seen) continue;
                    auto io = makeCstIo(cpu);
                    applyCstDemoteCpu(cstHold, cpu, io);
                    applyStandbyEpbCpu(epbHold, cpu, (hwp.cpus[cpu].perfFeatures & CpuPerfFeatureEpb) != 0, io);
                }
            });
        auto uncoreIo = makeUncoreIo();
        holdUncoreLimit(uncoreHold, hwp.cpus[0].seen && hwp.cpus[0].signature == LunarLakeSignature, uncoreIo);
        bsp::engine::enterStandby(hwp.engine, hwp.hold, hwp.lifecycleRunning, now,
                                  [&](uint64_t t) { hwp.commit(t); });
        bsp::pauseTelemetry(telemetryGate, telemetryEnabled);
    }
    void releaseTuning(Snapshot &snapshot) override {
        assert(!ltrHeld && !events.empty() && events.back() == Capture);
        __atomic_store_n(&link.standby, 0u, __ATOMIC_RELEASE);
        releaseStandbyCpuMsrs(cstHold, snapshot.cstDemote, epbHold, snapshot.standbyEpb, [&] {
            ++cpuRendezvousPasses;
            for (unsigned cpu = 0; cpu < StandbyCPUs; ++cpu) {
                if (!hwp.cpus[cpu].seen) continue;
                auto io = makeCstIo(cpu);
                restoreCstDemoteCpu(cstHold, cpu, io);
                restoreStandbyEpbCpu(epbHold, cpu, io);
            }
        });
        auto uncoreIo = makeUncoreIo();
        releaseUncoreLimit(uncoreHold, snapshot.uncoreLimit, uncoreIo);
        bsp::engine::StandbyLeave hwpOut;
        bsp::engine::leaveStandby(hwp.engine, hwp.hold, hwp.requested, hwp.lifecycleRunning, now, hwpOut,
                                  [&](uint64_t t) { hwp.commit(t); });
        if (hwpOut.resumeTick) ++hwp.tickRearms;
        snapshot.standbyHwp.applied = hwpOut.applied;
        snapshot.standbyHwp.preMode = HwpSim::mapMode(hwpOut.preState, hwpOut.preMode, hwpOut.preStandby);
        snapshot.standbyHwp.standbyMode = HwpSim::mapMode(hwpOut.standbyState, hwpOut.standbyMode, hwpOut.standbyHeld);
        snapshot.standbyHwp.restoredMode = HwpSim::mapMode(hwpOut.restoredState, hwpOut.restoredMode, hwpOut.restoredStandby);
        snapshot.standbyHwp.cpu0Written = hwpOut.cpu0Written;
        snapshot.standbyHwp.cpu4Written = hwpOut.cpu4Written;
        bsp::TelemetryResume telOut;
        bsp::resumeTelemetry(telemetryGate, telemetryEnabled, hwp.lifecycleRunning, telOut);
        if (telOut.scheduleCall) ++telemetryRearms;
        snapshot.telemetryPause.paused = telOut.paused;
        snapshot.telemetryPause.skippedSamples = telOut.skipped;
    }

    struct CstIo {
        Fake &self;
        unsigned cpu;
        bool read(uint32_t msr, uint64_t &v) {
            if (msr == EnergyPerfBiasMSR) {
                auto &e = self.epbMsr[cpu];
                ++e.reads;
                if (e.reads == e.failReadAt) return false;
                v = e.value;
                return true;
            }
            assert(msr == PkgCstConfigControlMSR);
            auto &m = self.cstMsr[cpu];
            ++m.reads;
            if (m.reads == m.failReadAt) return false;
            v = m.value;
            return true;
        }
        bool write(uint32_t msr, uint64_t v) {
            if (msr == EnergyPerfBiasMSR) {
                auto &e = self.epbMsr[cpu];
                ++e.writes;
                if (e.writes == e.failWriteAt) return false;
                e.value = v;
                return true;
            }
            assert(msr == PkgCstConfigControlMSR);
            auto &m = self.cstMsr[cpu];
            ++m.writes;
            if (m.writes == m.failWriteAt) return false;
            const uint64_t next = (v & ~m.stickyMask) | (m.value & m.stickyMask);
            m.value = next;
            if (self.cstSharedScopes) {
                constexpr uint64_t PkgDemoteBits = UINT64_C(0x60000000);
                constexpr uint64_t CoreDemoteBits = UINT64_C(0x1e000000);
                for (unsigned peer = 0; peer < StandbyCPUs; ++peer)
                    self.cstMsr[peer].value = (self.cstMsr[peer].value & ~PkgDemoteBits) | (next & PkgDemoteBits);
                if (cpu >= 4) {
                    for (unsigned peer = 4; peer < StandbyCPUs; ++peer)
                        self.cstMsr[peer].value = (self.cstMsr[peer].value & ~CoreDemoteBits) | (next & CoreDemoteBits);
                }
            }
            return true;
        }
    };
    struct UncoreIo {
        Fake &self;
        bool read(uint32_t msr, uint64_t &v) {
            assert(msr == UncoreRatioLimitMSR);
            ++self.uncoreMsr.reads;
            if (self.uncoreMsr.reads == self.uncoreMsr.failReadAt) return false;
            v = self.uncoreMsr.value;
            return true;
        }
        bool write(uint32_t msr, uint64_t v) {
            assert(msr == UncoreRatioLimitMSR);
            ++self.uncoreMsr.writes;
            if (self.uncoreMsr.writes == self.uncoreMsr.failWriteAt) return false;
            self.uncoreMsr.value = v;
            return true;
        }
    };
    CstIo makeCstIo(unsigned cpu) { return {*this, cpu}; }
    UncoreIo makeUncoreIo() { return {*this}; }
    static XeAnswer asleepAnswer() {
        XeAnswer a;
        a.transitioned = 0;
        a.headsAsleep = 1;
        a.gtReleased = 1;
        return a;
    }
    unsigned count(Event event) const {
        unsigned n = 0;
        for (Event e : events) n += e == event;
        return n;
    }
};

XeAnswer refused() { XeAnswer a; a.transitioned = 0; a.transitionRc = Busy; return a; }
XeAnswer commitFailed() { XeAnswer a; a.transitioned = 0; a.transitionRc = TimedOut; return a; }

Controller armed(uint64_t duration = 1000, uint32_t triggers = 0) {
    Controller controller;
    assert(controller.arm(duration, triggers) == Result::Accepted);
    return controller;
}
constexpr uint32_t DisplayTrigger = 1;  // triggerBit(Trigger::Display)

// The LTR hold spans exactly the committed interval, whatever ends it: an explicit exit, a cancel, the deadline,
// macOS display wake, a disarm, and the will-sleep path (a lifecycle failure with a disarm). The entry sample is
// taken without the hold and the exit sample with it.
void ltrHeldAcrossTheInterval() {
    struct Way { FinishKind kind; Trigger trigger; bool disarm; Failure requested; };
    const Way ways[] = {
        {FinishKind::Exit, Trigger::Explicit, false, Failure::None},
        {FinishKind::Cancel, Trigger::Explicit, false, Failure::None},
        {FinishKind::Timeout, Trigger::Explicit, false, Failure::None},
        {FinishKind::DisplayWake, Trigger::Display, false, Failure::None},
        {FinishKind::Disarm, Trigger::Explicit, true, Failure::None},
        {FinishKind::Failure, Trigger::Display, true, Failure::Lifecycle},
    };
    for (const Way &way : ways) {
        Controller controller = armed(1000, DisplayTrigger);
        B2Cycle cycle;
        Fake seams;
        assert(cycle.enter(controller, way.trigger, seams) == Result::Accepted);
        assert(seams.ltrHeld && seams.ltrHolds == 1 && seams.ltrAtCapture == std::vector<bool>{false});
        seams.now = 2000;
        cycle.finish(controller, way.kind, controller.interval(), seams, way.disarm, way.requested);
        assert(!seams.ltrHeld && seams.ltrHolds == 1 && (seams.ltrAtCapture == std::vector<bool>{false, true}));
        assert((seams.platformAtCapture == std::vector<bool>{true, true}) && !seams.pepdActive);
        assert(controller.state() == State::Active);
    }
}

// Entries that end before or at the runtime-C10 step. The hold is taken only once the entry sample exists, and
// an entry that took it gives it back in its abort: BigSurfXe refusing the display off, a framebuffer relighting
// its head before DISPLAY_SLEPT, a failed boundary sample (an MSR read that faults), and a runtime-C10 gate that
// does not open because the idle lifecycle changed.
void ltrHoldOnFailedEntries() {
    {
        Controller controller = armed();
        B2Cycle cycle;
        Fake seams;
        seams.off = refused();
        assert(cycle.enter(controller, Trigger::Explicit, seams) == Result::Aborted);
        assert(!seams.ltrHeld && seams.ltrHolds == 0);
    }
    {
        Controller controller = armed(1000, DisplayTrigger);
        B2Cycle cycle;
        Fake seams;
        seams.slept.headsAsleep = 0;
        seams.slept.gtReleased = 0;
        assert(cycle.enter(controller, Trigger::Display, seams) == Result::Aborted);
        assert(!seams.ltrHeld && seams.ltrHolds == 0);
    }
    {
        Controller controller = armed();
        B2Cycle cycle;
        Fake seams;
        seams.captureOk = false;
        assert(cycle.enter(controller, Trigger::Explicit, seams) == Result::Aborted);
        assert(!seams.ltrHeld && seams.ltrHolds == 0);
    }
    {
        Controller controller = armed();
        B2Cycle cycle;
        Fake seams;
        seams.startFailure = Failure::Lifecycle;
        assert(cycle.enter(controller, Trigger::Explicit, seams) == Result::Aborted);
        assert(!seams.ltrHeld && seams.ltrHolds == 1 && controller.report().failure == Failure::Lifecycle);
        // The abort's sample still read the held value; the relight came after the release.
        assert((seams.ltrAtCapture == std::vector<bool>{false, true}));
    }
}

// Runtime C10 does not drain at the exit (a CPU still inside its idle entry): the interval fails, and the hold is
// released all the same, because the panel is relit and the session runs on.
void ltrReleasedWhenTheDrainFails() {
    Controller controller = armed();
    B2Cycle cycle;
    Fake seams;
    assert(cycle.enter(controller, Trigger::Explicit, seams) == Result::Accepted);
    seams.stopOk = false;
    cycle.finish(controller, FinishKind::Exit, controller.interval(), seams, false);
    assert(!seams.ltrHeld && controller.report().failure == Failure::Drain);
}

void successOrdering() {
    Controller controller = armed();
    B2Cycle cycle;
    Fake seams;
    assert(cycle.enter(controller, Trigger::Explicit, seams) == Result::Accepted);
    assert((seams.events == std::vector<Event>{DisplayOff, Capture, Start}));
    assert(cycle.displayHeld() && controller.state() == State::Standby);
    seams.now = 700;
    assert(cycle.finish(controller, FinishKind::Exit, controller.interval(), seams, false) == Result::Completed);
    assert((seams.events == std::vector<Event>{DisplayOff, Capture, Start, Stop, Capture, DisplayOn}));
    assert(!cycle.displayHeld() && !cycle.retryDue() && controller.report().outcome == Outcome::Completed);
    assert(controller.report().entry.xeTransitioned == 1 && controller.report().exit.xeTransitioned == 1);
}

// The panel refuses the off commit and stays lit: nothing is held, so nothing is relit.
void refusedDisplayOffHoldsNothing() {
    Controller controller = armed();
    B2Cycle cycle;
    Fake seams;
    seams.off = commitFailed();
    assert(cycle.enter(controller, Trigger::Explicit, seams) == Result::Aborted);
    assert((seams.events == std::vector<Event>{DisplayOff, Stop, Capture}));
    assert(!cycle.displayHeld() && controller.report().failure == Failure::XeDisplayOff);
    assert(controller.reportSequence() == 1);
}

// A second head refuses its off after the internal panel went dark, and the panel's relight inside BigSurfXe
// times out too: the call fails with a head still held. The abort relights it, and when that is refused as well
// the retry keeps asking until the panel is back. One report is published for the interval.
void failedDisplayOffWithFailedRecoveryIsRelit() {
    Controller controller = armed();
    B2Cycle cycle;
    Fake seams;
    seams.off.transitionRc = TimedOut;
    seams.off.recoveryRc = TimedOut;
    seams.off.transitioned = 1;
    assert(cycle.enter(controller, Trigger::Explicit, seams) == Result::Aborted);
    assert((seams.events == std::vector<Event>{DisplayOff, Stop, Capture, DisplayOn}));
    assert(!cycle.displayHeld() && controller.report().failure == Failure::XeDisplayOff);
    assert(controller.report().exit.xeTransitioned == 1 && controller.reportSequence() == 1);

    controller = armed();
    cycle = B2Cycle();
    seams = Fake();
    seams.off.transitionRc = TimedOut;
    seams.off.recoveryRc = TimedOut;
    seams.off.transitioned = 1;
    seams.on = {commitFailed(), commitFailed()};
    assert(cycle.enter(controller, Trigger::Explicit, seams) == Result::Aborted);
    assert(cycle.displayHeld() && cycle.retryDue() && controller.report().failure == Failure::XeDisplayOff);
    assert(!cycle.retryDisplayOn(seams) && cycle.displayHeld());
    assert(cycle.retryDisplayOn(seams) && !cycle.displayHeld() && !cycle.retryDue());
    assert(seams.count(DisplayOn) == 3 && controller.reportSequence() == 1);
}

void snapshotFailureAfterDisplayOffRelights() {
    Controller controller = armed();
    B2Cycle cycle;
    Fake seams;
    seams.off.afterRc = -5;
    assert(cycle.enter(controller, Trigger::Explicit, seams) == Result::Aborted);
    assert((seams.events == std::vector<Event>{DisplayOff, Stop, Capture, DisplayOn}));
    assert(!cycle.displayHeld() && controller.report().failure == Failure::XeSnapshot);
    assert(controller.reportSequence() == 1);
}

void runtimeFailureRelights() {
    Controller controller = armed();
    B2Cycle cycle;
    Fake seams;
    seams.startFailure = Failure::RuntimeDeep;
    assert(cycle.enter(controller, Trigger::Explicit, seams) == Result::Aborted);
    assert((seams.events == std::vector<Event>{DisplayOff, Capture, Start, Stop, Capture, DisplayOn}));
    assert(!cycle.displayHeld() && controller.report().failure == Failure::RuntimeDeep);
    assert(controller.reportSequence() == 1);
}

void exitFailuresStillRelight() {
    Controller controller = armed();
    B2Cycle cycle;
    Fake seams;
    assert(cycle.enter(controller, Trigger::Explicit, seams) == Result::Accepted);
    seams.captureOk = false;
    seams.now = 700;
    assert(cycle.finish(controller, FinishKind::Exit, controller.interval(), seams, false) == Result::Aborted);
    assert(seams.events.back() == DisplayOn && !cycle.displayHeld());
    assert(controller.report().failure == Failure::Snapshot);

    controller = armed();
    cycle = B2Cycle();
    seams = Fake();
    assert(cycle.enter(controller, Trigger::Explicit, seams) == Result::Accepted);
    seams.stopOk = false;
    seams.now = 700;
    assert(cycle.finish(controller, FinishKind::Cancel, controller.interval(), seams, false) == Result::Aborted);
    assert(seams.events.back() == DisplayOn && !cycle.displayHeld());
    assert(controller.report().failure == Failure::Drain);
}

// BigSurfXe refuses the relight at the interval's end because a system sleep is in progress, and for the next two
// asks as well. The interval ends as a failure with its one report, the display stays owed, and the retry lights
// the panel when BigSurfXe accepts. Refusals change no hardware, so they do not use up the commit retries.
void refusedDisplayOnIsRetriedUntilAccepted() {
    Controller controller = armed(1000);
    B2Cycle cycle;
    Fake seams;
    assert(cycle.enter(controller, Trigger::Explicit, seams) == Result::Accepted);
    seams.on = {refused(), refused(), refused()};
    seams.now = 1100;
    assert(cycle.finish(controller, FinishKind::Timeout, controller.interval(), seams, false) == Result::Aborted);
    assert(controller.report().failure == Failure::XeDisplayOn && controller.reportSequence() == 1);
    assert(controller.state() == State::Active && cycle.displayHeld() && cycle.retryDue());
    for (unsigned i = 0; i < 2; ++i) assert(!cycle.retryDisplayOn(seams) && cycle.retryDue());
    assert(cycle.retryDisplayOn(seams) && !cycle.displayHeld() && !cycle.retryDue());
    assert(seams.count(DisplayOn) == 4 && cycle.relightAttempts() == 4 && controller.reportSequence() == 1);
    assert(cycle.retryDisplayOn(seams) && seams.count(DisplayOn) == 4);  // nothing owed: no further call

    // The call never reaches BigSurfXe (the service is not registered at that moment): the same retry.
    controller = armed();
    cycle = B2Cycle();
    seams = Fake();
    assert(cycle.enter(controller, Trigger::Explicit, seams) == Result::Accepted);
    XeAnswer unreachable;
    unreachable.called = false;
    seams.on = {unreachable};
    seams.now = 700;
    assert(cycle.finish(controller, FinishKind::Exit, controller.interval(), seams, false) == Result::Aborted);
    assert(controller.report().failure == Failure::XeDisplayOn && cycle.displayHeld() && cycle.retryDue());
    assert(cycle.retryDisplayOn(seams) && !cycle.displayHeld());
}

// The relight commit itself keeps timing out. Each retry is a full mode set, so they stop after CommitRetries and
// BigSurfXe's dark timer owns the dark panel; an explicit disarm still asks once more, and a new interval is refused
// while the relight is owed.
void failedRelightCommitsAreBounded() {
    Controller controller = armed();
    B2Cycle cycle;
    Fake seams;
    assert(cycle.enter(controller, Trigger::Explicit, seams) == Result::Accepted);
    seams.on.assign(B2Cycle::CommitRetries + 2, commitFailed());
    seams.now = 700;
    assert(cycle.finish(controller, FinishKind::Exit, controller.interval(), seams, false) == Result::Aborted);
    assert(controller.report().failure == Failure::XeDisplayOn && cycle.retryDue());
    while (cycle.retryDue()) assert(!cycle.retryDisplayOn(seams));
    assert(seams.count(DisplayOn) == B2Cycle::CommitRetries && cycle.displayHeld());

    const unsigned before = seams.count(DisplayOff);
    assert(cycle.enter(controller, Trigger::Explicit, seams) == Result::Illegal);  // one more relight, still dark
    assert(seams.count(DisplayOff) == before && controller.state() == State::Active);

    seams.on.clear();
    assert(cycle.finish(controller, FinishKind::Disarm, controller.interval(), seams, true) == Result::Accepted);
    assert(!cycle.displayHeld() && !controller.policy().armed);
}

void timeoutAndDisarm() {
    Controller controller = armed(1000);
    B2Cycle cycle;
    Fake seams;
    assert(cycle.enter(controller, Trigger::Explicit, seams) == Result::Accepted);
    seams.now = 1100;
    assert(cycle.finish(controller, FinishKind::Timeout, controller.interval(), seams, false) == Result::Aborted);
    assert(controller.report().outcome == Outcome::TimedOut && !cycle.displayHeld());
    // A timeout ends the interval, not the arming: the policy admits another interval until `inactive`. That
    // command then finds no interval, so it closes runtime C10 and samples, and neither relights nor reports.
    assert(controller.policy().armed && controller.state() == State::Active);
    seams.now = 1500;
    seams.gtRc = -5;
    assert(cycle.finish(controller, FinishKind::Disarm, controller.interval(), seams, true) == Result::Accepted);
    assert(!controller.policy().armed && seams.count(DisplayOn) == 1 && seams.count(Capture) == 3);
    assert(controller.reportSequence() == 1 && controller.report().outcome == Outcome::TimedOut);
    assert(controller.report().endedNS == 1100 && controller.report().exit.xeGtRc == 0);

    controller = armed();
    cycle = B2Cycle();
    seams = Fake();
    assert(cycle.enter(controller, Trigger::Explicit, seams) == Result::Accepted);
    seams.now = 500;
    assert(cycle.finish(controller, FinishKind::Disarm, controller.interval(), seams, true) == Result::Aborted);
    assert(!controller.policy().armed && controller.report().outcome == Outcome::Disarmed && !cycle.displayHeld());
}

// rc6ResidencyUs and execCalls on the counters BigSurfXe samples: a GT that spent the interval in RC6, the 32-bit
// residency counter wrapping inside the interval, a GT with no reading, and the exec count zeroed in between.
void gtIntervalReadings() {
    bsxe_standby_snapshot from {}, to {};
    from.valid = to.valid = BSXE_STANDBY_RC6_RESIDENCY | BSXE_STANDBY_GT_STATE;
    from.rc6_valid_mask = to.rc6_valid_mask = 0x1;
    uint64_t value = 1;
    from.rc6_residency[0] = 34700286;
    to.rc6_residency[0] = 34700286 + 46875000;  // 60 s at 1.28 us a tick
    assert(rc6ResidencyUs(from, to, 0, value) && value == 60000000);
    to.rc6_residency[0] = 34700286;             // the counter did not move: no RC6 time
    assert(rc6ResidencyUs(from, to, 0, value) && value == 0);
    from.rc6_residency[0] = 0xffffff00;
    to.rc6_residency[0] = 0x00000090;           // wrapped: 0x190 ticks
    assert(rc6ResidencyUs(from, to, 0, value) && value == 0x190 * 32 / 25);
    assert(!rc6ResidencyUs(from, to, 1, value));  // GT 1 has no reading
    assert(!rc6ResidencyUs(from, to, BSXE_STANDBY_MAX_GTS, value));
    to.valid = BSXE_STANDBY_GT_STATE;
    assert(!rc6ResidencyUs(from, to, 0, value));  // the exit sample found no GT

    from.exec_calls = 1000;
    to.exec_calls = 1173;
    assert(execCalls(from, to, value) && value == 173);
    to.exec_calls = 12;                           // zeroed inside the interval
    assert(!execCalls(from, to, value));
    to.exec_calls = 1173;
    from.valid = BSXE_STANDBY_RC6_RESIDENCY;
    assert(!execCalls(from, to, value));
}

// The GT step's result travels with the display call's and does not change what the cycle does with the display.
void gtStepResultIsRecorded() {
    Controller controller = armed();
    B2Cycle cycle;
    Fake seams;
    seams.gtRc = -5;  // a forcewake domain did not acknowledge
    assert(cycle.enter(controller, Trigger::Explicit, seams) == Result::Accepted);
    assert(cycle.displayHeld() && controller.state() == State::Standby);
    assert(cycle.finish(controller, FinishKind::Exit, controller.interval(), seams, false) == Result::Completed);
    assert(controller.report().entry.xeGtRc == -5 && controller.report().exit.xeGtRc == -5);
    assert(controller.report().outcome == Outcome::Completed && !cycle.displayHeld());
}

}  // namespace

// macOS display sleep and wake: the entry turns no head off and holds none, the GT is released for the heads
// asleep, and the wake's DISPLAY_ON puts the GT back while the framebuffer relights. The report names both ends.
void displaySleepOrdering() {
    Controller controller = armed(1000, DisplayTrigger);
    B2Cycle cycle;
    Fake seams;
    assert(displayStep(controller, false) == DisplayStep::None);
    assert(displayStep(controller, true) == DisplayStep::Enter);
    assert(cycle.enter(controller, Trigger::Display, seams) == Result::Accepted);
    assert((seams.events == std::vector<Event>{DisplaySlept, Capture, Start}));
    assert(!cycle.displayHeld() && cycle.gtReleased() && cycle.owed() && controller.state() == State::Standby);
    // A second asleep edge during the interval starts nothing; the wake ends it.
    assert(displayStep(controller, true) == DisplayStep::None);
    assert(displayStep(controller, false) == DisplayStep::Exit);
    seams.now = 700;
    assert(cycle.finish(controller, FinishKind::DisplayWake, controller.interval(), seams, false) == Result::Completed);
    assert((seams.events == std::vector<Event>{DisplaySlept, Capture, Start, Stop, Capture, DisplayOn}));
    assert(!cycle.owed() && !cycle.retryDue());
    const Report &report = controller.report();
    assert(report.outcome == Outcome::Completed && report.entryReason == Trigger::Display &&
           report.exitReason == Trigger::Display && report.wakeCause == WakeCause::Display);
    assert(report.entry.xeHeadsAsleep == 1 && report.entry.xeGtReleased == 1 && report.entry.xeTransitioned == 0);
    assert(report.exit.xeGtReleased == 0 && report.durationNS == 600);
    assert(displayStep(controller, false) == DisplayStep::None);
}

// The display woke between the asleep edge and the entry's call: BigSurfXe finds a head lit and changes nothing.
// The interval ends as cancelled, with no runtime C10 and no DISPLAY_ON, and the next sleep can enter.
void displayWokeBeforeEntry() {
    Controller controller = armed(1000, DisplayTrigger);
    B2Cycle cycle;
    Fake seams;
    seams.slept.headsAsleep = 0;
    seams.slept.gtReleased = 0;
    assert(cycle.enter(controller, Trigger::Display, seams) == Result::Aborted);
    assert((seams.events == std::vector<Event>{DisplaySlept, Stop, Capture}));
    assert(!cycle.owed() && controller.state() == State::Active);
    assert(controller.report().outcome == Outcome::Cancelled && controller.report().failure == Failure::None);
    assert(controller.report().entryReason == Trigger::Display && controller.reportSequence() == 1);
    assert(displayStep(controller, true) == DisplayStep::Enter);
}

// Display sleep starts an interval only when `arm` named the display trigger, and a wake ends an interval the
// control sysctl started as well: its head is then the framebuffer's again.
void displayTriggerNeedsItsBit() {
    Controller controller = armed();
    B2Cycle cycle;
    Fake seams;
    assert(displayStep(controller, true) == DisplayStep::None);
    assert(cycle.enter(controller, Trigger::Display, seams) == Result::TriggerDisabled && seams.events.empty());
    assert(cycle.enter(controller, Trigger::Explicit, seams) == Result::Accepted);
    assert(displayStep(controller, false) == DisplayStep::Exit);
    assert(cycle.finish(controller, FinishKind::DisplayWake, controller.interval(), seams, false) == Result::Completed);
    assert(controller.report().entryReason == Trigger::Explicit && controller.report().wakeCause == WakeCause::Display);
    Controller idle;
    assert(displayStep(idle, true) == DisplayStep::None && displayStep(idle, false) == DisplayStep::None);
}

// At the wake a forcewake domain does not acknowledge, so BigSurfXe cannot retake the session's reference and the
// GT stays in the standby's state. The interval's report is not a failure (the display part succeeded), the debt
// is retried, a refusal while BigSurfXe runs a stage is not counted, repeated hardware failures stop at
// CommitRetries, and no new interval starts while the GT is still owed.
void gtPutBackIsRetried() {
    Controller controller = armed(1000, DisplayTrigger);
    B2Cycle cycle;
    Fake seams;
    XeAnswer noAck;
    noAck.gtRc = NoAck;
    noAck.gtReleased = 1;
    XeAnswer busy = noAck;
    busy.gtRc = Busy;
    assert(cycle.enter(controller, Trigger::Display, seams) == Result::Accepted);
    seams.on = {noAck};
    assert(cycle.finish(controller, FinishKind::DisplayWake, controller.interval(), seams, false) == Result::Completed);
    assert(controller.report().failure == Failure::None && controller.report().exit.xeGtRc == NoAck &&
           controller.report().exit.xeGtReleased == 1);
    assert(!cycle.displayHeld() && cycle.gtReleased() && cycle.retryDue());

    seams.on = {busy, busy, busy, busy, busy, busy, busy};
    for (unsigned i = 0; i < 7; ++i) assert(!cycle.retryDisplayOn(seams) && cycle.retryDue());
    seams.on = {noAck};
    seams.events.clear();
    assert(cycle.enter(controller, Trigger::Display, seams) == Result::Illegal);
    assert((seams.events == std::vector<Event>{DisplayOn}) && controller.reportSequence() == 1);

    unsigned failures = 2;  // the wake's and the refused entry's
    while (cycle.retryDue()) {
        seams.on = {noAck};
        assert(!cycle.retryDisplayOn(seams));
        ++failures;
    }
    assert(failures == B2Cycle::CommitRetries && cycle.owed());
    // `inactive` or the next entry asks once more; the domain answers and the debt is gone.
    seams.on.clear();
    assert(cycle.retryDisplayOn(seams) && !cycle.owed() && !cycle.retryDue());
}

// The interval's deadline passes while macOS keeps the display asleep: the GT goes back to the session's state and
// the report is a timeout. The later wake finds no interval and asks for nothing.
void timeoutDuringDisplaySleep() {
    Controller controller = armed(1000, DisplayTrigger);
    B2Cycle cycle;
    Fake seams;
    assert(cycle.enter(controller, Trigger::Display, seams) == Result::Accepted);
    seams.now = 1100;
    assert(cycle.finish(controller, FinishKind::Timeout, controller.interval(), seams, false) == Result::Aborted);
    assert(seams.count(DisplayOn) == 1 && !cycle.owed());
    assert(controller.report().outcome == Outcome::TimedOut && controller.policy().armed);
    assert(displayStep(controller, false) == DisplayStep::None);
}

// Runtime C10 does not open after the GT was released for a sleeping display: the abort puts the GT back with
// DISPLAY_ON although no head is held, and the report carries the entry's failure.
void entryFailureAfterDisplaySleepPutsGtBack() {
    Controller controller = armed(1000, DisplayTrigger);
    B2Cycle cycle;
    Fake seams;
    seams.startFailure = Failure::RuntimeDeep;
    assert(cycle.enter(controller, Trigger::Display, seams) == Result::Aborted);
    assert((seams.events == std::vector<Event>{DisplaySlept, Capture, Start, Stop, Capture, DisplayOn}));
    assert(!cycle.owed() && controller.report().failure == Failure::RuntimeDeep);
}

Controller everyday() {
    Controller controller;
    assert(controller.armEveryday() == Result::Accepted);
    assert(controller.policy().armed && controller.policy().everyday && controller.everyday().enabled);
    return controller;
}

// The everyday mode over three display sleeps and wakes: each sleep enters, each wake completes its interval, and
// the policy and the runtime-C10 admission stay armed in between, so nothing has to arm the next cycle.
void everydayRepeatsCycles() {
    Controller controller = everyday();
    B2Cycle cycle;
    Fake seams;
    for (uint64_t n = 1; n <= 3; ++n) {
        assert(displayStep(controller, true) == DisplayStep::Enter);
        assert(cycle.enter(controller, Trigger::Display, seams) == Result::Accepted);
        assert(controller.state() == State::Standby && seams.ltrHeld && controller.interval() == n);
        assert(displayStep(controller, false) == DisplayStep::Exit);
        seams.now += 500;
        assert(cycle.finish(controller, FinishKind::DisplayWake, n, seams, false) == Result::Completed);
        assert(!cycle.owed() && !seams.ltrHeld && controller.reportSequence() == n);
        assert(controller.report().outcome == Outcome::Completed && controller.report().wakeCause == WakeCause::Display);
        assert(controller.policy().armed && controller.policy().everyday && controller.everyday().intervals == n);
    }
    assert(seams.disarms == 0 && seams.ltrHolds == 3 && seams.count(DisplaySlept) == 3 && seams.count(DisplayOn) == 3);
    assert(!controller.everyday().failed && controller.everyday().failures == 0);
}

// An everyday interval has no deadline: far past the longest interval `arm` accepts it is neither due nor open to
// a timeout, and the wake ends it as completed. The sysctl's `enter` is refused under the policy, before
// BigSurfXe is asked for anything.
void everydayHasNoDeadline() {
    Controller controller = everyday();
    B2Cycle cycle;
    Fake seams;
    assert(cycle.enter(controller, Trigger::Explicit, seams) == Result::TriggerDisabled && seams.events.empty());
    assert(cycle.enter(controller, Trigger::Display, seams) == Result::Accepted);
    assert(!controller.bounded() && controller.deadlineNS() == UnboundedNS);
    const uint64_t later = 100 + 1000 * MaxIntervalMS * 1000000;
    assert(!controller.due(later) && !controller.due(UINT64_MAX - 1));
    Snapshot at;
    at.timeNS = later;
    assert(controller.timeout(controller.interval(), at) == Result::Illegal && controller.state() == State::Standby);
    seams.now = later;
    assert(cycle.finish(controller, FinishKind::DisplayWake, controller.interval(), seams, false) == Result::Completed);
    assert(controller.report().outcome == Outcome::Completed && controller.report().durationNS == later - 100);
    assert(controller.policy().everyday && displayStep(controller, true) == DisplayStep::Enter);
}

// What one failed interval leaves of the everyday mode: off until the next boot, the fault counted and named, the
// policy and the runtime-C10 admission disarmed (once), the LTR hold released, no head held, and the next display
// sleep starting nothing. `arm` is unaffected by the latch.
void everydayEnded(Controller &controller, const B2Cycle &cycle, const Fake &seams, Failure failure) {
    const Everyday &mode = controller.everyday();
    assert(mode.failed && !mode.enabled && mode.failures == 1 && mode.lastFailure == failure);
    assert(mode.failedInterval == controller.interval() && controller.report().failure == failure);
    assert(!controller.policy().armed && !controller.policy().everyday && controller.state() == State::Active);
    assert(seams.disarms == 1 && !seams.ltrHeld && !cycle.displayHeld());
    assert(displayStep(controller, true) == DisplayStep::None && displayStep(controller, false) == DisplayStep::None);
    assert(controller.armEveryday() == Result::Disarmed && !controller.policy().armed);
    assert(controller.arm(1000, DisplayTrigger) == Result::Accepted && !controller.policy().everyday);
}

// Each fault inside an everyday interval ends the mode. At the entry: the runtime-C10 gate does not open, the
// boundary sample fails, BigSurfXe is not reachable. At the wake: the runtime-C10 drain fails, BigSurfXe refuses
// the DISPLAY_ON (-EBUSY), the boundary sample fails. And the will-sleep path, which fails the interval with the
// lifecycle and disarms in the same step.
void everydayFailureDisables() {
    {
        Controller controller = everyday();
        B2Cycle cycle;
        Fake seams;
        seams.startFailure = Failure::RuntimeDeep;
        assert(cycle.enter(controller, Trigger::Display, seams) == Result::Aborted);
        assert(seams.count(DisplayOn) == 1 && !cycle.owed());  // the GT released for the sleep is put back
        everydayEnded(controller, cycle, seams, Failure::RuntimeDeep);
    }
    {
        Controller controller = everyday();
        B2Cycle cycle;
        Fake seams;
        seams.captureOk = false;
        assert(cycle.enter(controller, Trigger::Display, seams) == Result::Aborted);
        assert(seams.count(Start) == 0 && !cycle.owed());
        everydayEnded(controller, cycle, seams, Failure::Snapshot);
    }
    {
        Controller controller = everyday();
        B2Cycle cycle;
        Fake seams;
        seams.slept.called = false;
        assert(cycle.enter(controller, Trigger::Display, seams) == Result::Aborted);
        assert(seams.count(Start) == 0 && !cycle.owed());
        everydayEnded(controller, cycle, seams, Failure::XeDisplayOff);
    }
    {
        Controller controller = everyday();
        B2Cycle cycle;
        Fake seams;
        assert(cycle.enter(controller, Trigger::Display, seams) == Result::Accepted);
        seams.stopOk = false;
        assert(cycle.finish(controller, FinishKind::DisplayWake, controller.interval(), seams, false) == Result::Aborted);
        assert(seams.count(DisplayOn) == 1 && !cycle.owed());
        everydayEnded(controller, cycle, seams, Failure::Drain);
    }
    {
        Controller controller = everyday();
        B2Cycle cycle;
        Fake seams;
        assert(cycle.enter(controller, Trigger::Display, seams) == Result::Accepted);
        XeAnswer busy = refused();
        busy.gtReleased = 1;
        seams.on = {busy};
        assert(cycle.finish(controller, FinishKind::DisplayWake, controller.interval(), seams, false) == Result::Aborted);
        // The GT's return is still owed and the timer retries it; the mode does not wait for that.
        assert(cycle.gtReleased() && cycle.retryDue());
        everydayEnded(controller, cycle, seams, Failure::XeDisplayOn);
        assert(cycle.retryDisplayOn(seams) && !cycle.owed());
    }
    {
        Controller controller = everyday();
        B2Cycle cycle;
        Fake seams;
        assert(cycle.enter(controller, Trigger::Display, seams) == Result::Accepted);
        seams.captureOk = false;
        assert(cycle.finish(controller, FinishKind::DisplayWake, controller.interval(), seams, false) == Result::Aborted);
        everydayEnded(controller, cycle, seams, Failure::Snapshot);
    }
    {
        Controller controller = everyday();
        B2Cycle cycle;
        Fake seams;
        assert(cycle.enter(controller, Trigger::Display, seams) == Result::Accepted);
        assert(cycle.finish(controller, FinishKind::Failure, controller.interval(), seams, true, Failure::Lifecycle) ==
               Result::Aborted);
        everydayEnded(controller, cycle, seams, Failure::Lifecycle);
    }
}

// What is not a fault keeps the mode on. A display that woke before the entry reached BigSurfXe cancels that
// interval. A forcewake domain that does not acknowledge at the wake (-EIO) leaves the GT's return owed with a
// completed report; when the timer's retry settles it, the next display sleep enters as usual.
void everydayKeepsGoingWithoutAFault() {
    Controller controller = everyday();
    B2Cycle cycle;
    Fake seams;
    seams.slept.headsAsleep = 0;
    seams.slept.gtReleased = 0;
    assert(cycle.enter(controller, Trigger::Display, seams) == Result::Aborted);
    assert(controller.report().outcome == Outcome::Cancelled && controller.policy().everyday);
    assert(!controller.everyday().failed && seams.disarms == 0);

    seams.slept = Fake::asleepAnswer();
    assert(cycle.enter(controller, Trigger::Display, seams) == Result::Accepted);
    XeAnswer noAck;
    noAck.gtRc = NoAck;
    noAck.gtReleased = 1;
    seams.on = {noAck};
    assert(cycle.finish(controller, FinishKind::DisplayWake, controller.interval(), seams, false) == Result::Completed);
    assert(cycle.gtReleased() && cycle.retryDue() && controller.policy().everyday && !controller.everyday().failed);
    assert(cycle.retryDisplayOn(seams) && !cycle.owed());
    assert(displayStep(controller, true) == DisplayStep::Enter);
    assert(cycle.enter(controller, Trigger::Display, seams) == Result::Accepted);
    assert(controller.everyday().intervals == 3 && seams.disarms == 0);
}

// The forcewake domain still does not acknowledge when the display sleeps again: the entry is refused as for any
// policy, and under the everyday policy the mode ends there instead of asking again at every display sleep.
void everydayEndsOnADebtThatStays() {
    Controller controller = everyday();
    B2Cycle cycle;
    Fake seams;
    XeAnswer noAck;
    noAck.gtRc = NoAck;
    noAck.gtReleased = 1;
    assert(cycle.enter(controller, Trigger::Display, seams) == Result::Accepted);
    seams.on = {noAck, noAck};
    assert(cycle.finish(controller, FinishKind::DisplayWake, controller.interval(), seams, false) == Result::Completed);
    assert(controller.policy().everyday && seams.disarms == 0);
    assert(cycle.enter(controller, Trigger::Display, seams) == Result::Illegal);
    const Everyday &mode = controller.everyday();
    assert(mode.failed && !mode.enabled && mode.failures == 1 && mode.lastFailure == Failure::XeDisplayOn);
    assert(mode.failedInterval == 1 && controller.interval() == 1 && controller.reportSequence() == 1);
    assert(!controller.policy().armed && seams.disarms == 1 && seams.count(DisplaySlept) == 1);
    assert(displayStep(controller, true) == DisplayStep::None && controller.armEveryday() == Result::Disarmed);
}

// `arm` beside the mode. An explicit arm takes the policy's place and keeps its deadline and its own failure
// handling: a failed interval leaves it armed and does not touch the mode, which stays the one to return to.
// After the disarm the everyday policy arms again. Switching the mode off leaves an explicit arm alone.
void explicitArmIsUnaffected() {
    Controller controller = everyday();
    B2Cycle cycle;
    Fake seams;
    controller.disarm(Snapshot {});
    assert(controller.arm(1000, DisplayTrigger) == Result::Accepted);
    assert(!controller.policy().everyday && controller.everyday().enabled);
    assert(cycle.enter(controller, Trigger::Display, seams) == Result::Accepted);
    assert(controller.bounded() && controller.deadlineNS() == 1100 && !controller.due(1099) && controller.due(1100));
    seams.now = 1100;
    assert(cycle.finish(controller, FinishKind::Timeout, controller.interval(), seams, false) == Result::Aborted);
    assert(controller.report().outcome == Outcome::TimedOut && controller.policy().armed);

    seams.startFailure = Failure::RuntimeDeep;
    assert(cycle.enter(controller, Trigger::Display, seams) == Result::Aborted);
    assert(controller.report().failure == Failure::RuntimeDeep && controller.policy().armed);
    assert(!controller.everyday().failed && controller.everyday().failures == 0 && controller.everyday().enabled);
    assert(seams.disarms == 0 && controller.everyday().intervals == 0);
    seams.startFailure = Failure::None;
    assert(cycle.enter(controller, Trigger::Explicit, seams) == Result::Accepted);
    assert(cycle.finish(controller, FinishKind::Exit, controller.interval(), seams, false) == Result::Completed);

    controller.disarm(Snapshot {});
    assert(controller.armEveryday() == Result::Accepted && controller.policy().everyday);
    controller.disarm(Snapshot {});
    assert(controller.arm(1000, 0) == Result::Accepted);
    controller.disableEveryday();
    assert(!controller.everyday().enabled && controller.policy().armed && !controller.policy().everyday);
}

// Stage 0 of BigSurfXe (registered at start() before stage 1's nmx_port_start and before AuxKC's framebuffer opens
// the userspace window, #1041): bsp-standby=1 waits on BigSurfXeAccel rather than BigSurfXe, and standbyPrerequisites
// refuses both `everyday 1` and `arm` before probing or registering the watcher until BigSurfXeAccel is published.
void bootWaitsForReadyService() {
    assert(std::strcmp(StandbyPlatformService, "BigSurfXe") == 0);
    assert(std::strcmp(StandbyReadyService, "BigSurfXeAccel") == 0);
    Controller controller;
    EverydayBoot boot;
    assert(std::strcmp(boot.status(controller), "off") == 0 && !boot.waitForReadyService());

    boot.configureBoot(true);
    assert(boot.boot && std::strcmp(boot.status(controller), "off: bsp-standby=1 waits for the power backend") == 0);
    assert(boot.waitForReadyService() && std::strcmp(boot.status(controller), "off: waiting for BigSurfXeAccel") == 0);

    // BigSurfXe is published at stage 0, BigSurfXeAccel is not (early boot or AuxKC disabled): neither probe nor
    // watcher runs, and a premature `everyday 1` refusal does not cancel the pending boot match.
    unsigned probes = 0, watches = 0;
    const auto probe = [&] { ++probes; return true; };
    const auto watch = [&] { ++watches; return true; };
    assert(!standbyPrerequisites(true, false, DisplayTrigger, probe, watch));
    assert(!standbyPrerequisites(true, false, 0, probe, watch));
    assert(!standbyPrerequisites(false, true, DisplayTrigger, probe, watch));
    assert(probes == 0 && watches == 0);

    boot.armRefused();
    assert(std::strcmp(boot.status(controller), "off: the arm was refused, see runtime_deep_status") == 0);

    // BigSurfXeAccel publishes once stages 1..5 and the KMS bridge are up: the boot match fires once, arms the
    // watcher and everyday policy, and starts an interval immediately if the display is already asleep.
    assert(boot.consumeBootMatch(controller) && !boot.consumeBootMatch(controller));
    assert(standbyPrerequisites(true, true, DisplayTrigger, probe, watch) && probes == 1 && watches == 1);
    assert(controller.armEveryday() == Result::Accepted && std::strcmp(boot.status(controller), "on") == 0);
    assert(displayStep(controller, true) == DisplayStep::Enter);

    // `everyday 0` or system will-sleep before BigSurfXeAccel publishes cancels the pending boot match.
    {
        Controller c;
        EverydayBoot b;
        b.configureBoot(true);
        assert(b.waitForReadyService());
        b.off();
        assert(!b.consumeBootMatch(c) && std::strcmp(b.status(c), "off") == 0);
    }
    {
        Controller c;
        EverydayBoot b;
        b.configureBoot(true);
        assert(b.waitForReadyService());
        b.willSleep();
        assert(!b.consumeBootMatch(c));
        assert(std::strcmp(b.status(c), "off: a system sleep closed the idle lifecycle") == 0);
    }
}

// Boot-match readiness path of standbyEverydayMatched -> standbyEverydayBootAction -> standbyEverydayArm -> standbyArm
// (#1041): a live BigSurfXeAccel delivered by gIOMatchedNotification arms the everyday policy even when a separate
// IOService::getMatchingServices lookup has not observed kIOServiceMatchedState yet, whereas a null or terminating
// (`isInactive()`) notification service is rejected before probing the backend or registering the display watcher
// unless a separate lookup finds a live service.
void bootMatchSuppliesReadyServiceAndRejectsInactive() {
    struct StubService {
        bool inactive {};
        bool isInactive() const { return inactive; }
    };
    const StubService liveAccel {false}, terminatingAccel {true};
    assert(matchedReadyService(&liveAccel));
    assert(!matchedReadyService<StubService>(nullptr));
    assert(!matchedReadyService(&terminatingAccel));

    // Live gIOMatchedNotification service: arms without calling or depending on a separate registry lookup.
    {
        Controller controller;
        EverydayBoot boot;
        boot.configureBoot(true);
        assert(boot.waitForReadyService());
        unsigned lookups = 0, probes = 0, watches = 0;
        const bool readyMatched = matchedReadyService(&liveAccel);
        assert(boot.consumeBootMatch(controller));
        const bool accelPresent = readyServicePresent(readyMatched, [&] {
            ++lookups;
            return matchedReadyService<StubService>(nullptr);
        });
        assert(readyMatched && accelPresent && lookups == 0);
        assert(standbyPrerequisites(true, accelPresent, DisplayTrigger,
                                    [&] { ++probes; return true; },
                                    [&] { ++watches; return true; }));
        assert(probes == 1 && watches == 1);
        assert(controller.armEveryday() == Result::Accepted && std::strcmp(boot.status(controller), "on") == 0);
    }

    // Null or terminating (`isInactive()`) notification service with no live service in the registry: rejected before
    // probing or registering the watcher, and everyday stays disarmed with the refusal status.
    for (const StubService *candidate : {static_cast<const StubService *>(nullptr), &terminatingAccel}) {
        Controller controller;
        EverydayBoot boot;
        boot.configureBoot(true);
        assert(boot.waitForReadyService());
        unsigned lookups = 0, probes = 0, watches = 0;
        const bool readyMatched = matchedReadyService(candidate);
        assert(!readyMatched && boot.consumeBootMatch(controller));
        const bool accelPresent = readyServicePresent(readyMatched, [&] {
            ++lookups;
            return matchedReadyService(&terminatingAccel);
        });
        assert(!accelPresent && lookups == 1);
        assert(!standbyPrerequisites(true, accelPresent, DisplayTrigger,
                                     [&] { ++probes; return true; },
                                     [&] { ++watches; return true; }));
        assert(probes == 0 && watches == 0);
        controller.disableEveryday();
        boot.armRefused();
        assert(!controller.policy().armed && !controller.everyday().enabled);
        assert(std::strcmp(boot.status(controller), "off: the arm was refused, see runtime_deep_status") == 0);
    }

    // Post-boot command path (`readyMatched == false`): lookup finds the live matched BigSurfXeAccel.
    {
        unsigned lookups = 0, probes = 0, watches = 0;
        const bool accelPresent = readyServicePresent(false, [&] {
            ++lookups;
            return matchedReadyService(&liveAccel);
        });
        assert(accelPresent && lookups == 1);
        assert(standbyPrerequisites(true, accelPresent, DisplayTrigger,
                                    [&] { ++probes; return true; },
                                    [&] { ++watches; return true; }));
        assert(probes == 1 && watches == 1);
    }
}

// BigSurfXe refuses DISPLAY_OFF or DISPLAY_SLEPT with -ENODEV before a device is held (#1041): no head or GT debt
// is owed, no DISPLAY_ON is issued, and under the everyday policy the mode ends cleanly.
void refusedNoDeviceHoldsNothing() {
    XeAnswer noDevice;
    noDevice.transitioned = 0;
    noDevice.transitionRc = NoDev;
    {
        Controller controller = armed();
        B2Cycle cycle;
        Fake seams;
        seams.off = noDevice;
        assert(cycle.enter(controller, Trigger::Explicit, seams) == Result::Aborted);
        assert(!cycle.owed() && !cycle.retryDue() && seams.count(DisplayOn) == 0 && !seams.ltrHeld);
        assert(controller.report().outcome == Outcome::Failed && controller.report().failure == Failure::XeDisplayOff);
    }
    {
        Controller controller = everyday();
        B2Cycle cycle;
        Fake seams;
        seams.slept = noDevice;
        assert(cycle.enter(controller, Trigger::Display, seams) == Result::Aborted);
        assert(!cycle.owed() && !cycle.retryDue() && seams.count(DisplayOn) == 0);
        everydayEnded(controller, cycle, seams, Failure::XeDisplayOff);
    }
}

// Link::standby peer signal, 0xe2 auto-demotion + 0x1b0 EPB powersave holds, 0x620 uncore ceiling clamp, HWP
// StandbyRow and -bsp-telemetry suppression across every FinishKind (#1041): entry sample runs before the holds,
// runtime C10 runs with Link::standby=1, 0xe2 cleared to 0x00008008, 0x1b0 held at 15 (in 2 shared rendezvous passes),
// 0x620 clamped to 0x0408, HWP on StandbyRow (0xc0001901 / 0xc0001501) and telemetry quieted, exit sample runs before
// release, and release clears Link::standby=0 and restores 0x74008008, EPB 6 (in 1 shared rendezvous pass), uncore
// 0x042c, HWP Performance (0x3701 / 0x2301) and recurring telemetry ahead of DISPLAY_ON.
void tuningHeldAcrossEveryFinishKind() {
    struct Way { FinishKind kind; Trigger trigger; bool disarm; Failure requested; };
    const Way ways[] = {
        {FinishKind::Exit, Trigger::Explicit, false, Failure::None},
        {FinishKind::Cancel, Trigger::Explicit, false, Failure::None},
        {FinishKind::Timeout, Trigger::Explicit, false, Failure::None},
        {FinishKind::DisplayWake, Trigger::Display, false, Failure::None},
        {FinishKind::Disarm, Trigger::Explicit, true, Failure::None},
        {FinishKind::Failure, Trigger::Display, true, Failure::Lifecycle},
    };
    for (const Way &way : ways) {
        Controller controller = armed(1000, DisplayTrigger);
        B2Cycle cycle;
        Fake seams;
        seams.cstSharedScopes = true;
        seams.skippedSamplesDuringInterval = 1;
        assert(cycle.enter(controller, way.trigger, seams) == Result::Accepted);
        assert(bsp::linkStandby(&seams.link) && seams.cstHold.active && seams.epbHold.active &&
               seams.uncoreHold.active && seams.cpuRendezvousPasses == 2 &&
               bsp::engine::standbyActive(seams.hwp.hold) && bsp::telemetryQuieted(seams.telemetryGate));
        assert(seams.uncoreMsr.value == HeldUncoreLimit && seams.uncoreMsr.reads == 2 && seams.uncoreMsr.writes == 1);
        for (unsigned cpu = 0; cpu < StandbyCPUs; ++cpu) {
            assert(seams.cstMsr[cpu].value == HeldCstConfig);
            assert(seams.cstMsr[cpu].reads == 2 && seams.cstMsr[cpu].writes == 1);
            assert(seams.epbMsr[cpu].value == HeldEpb);
            assert(seams.epbMsr[cpu].reads == 2 && seams.epbMsr[cpu].writes == 1);
            assert(seams.hwp.io[cpu].request == (cpu < 4 ? UINT64_C(0xc0001901) : UINT64_C(0xc0001501)));
        }
        seams.now = 2000;
        cycle.finish(controller, way.kind, controller.interval(), seams, way.disarm, way.requested);
        assert(!bsp::linkStandby(&seams.link) && !seams.cstHold.active && !seams.epbHold.active &&
               !seams.uncoreHold.active && seams.cpuRendezvousPasses == 3 &&
               !bsp::engine::standbyActive(seams.hwp.hold) && !bsp::telemetryQuieted(seams.telemetryGate));
        assert((seams.tuningAtCapture == std::vector<bool>{false, true}));
        assert(seams.hwp.tickRearms == 1 && seams.telemetryRearms == 1 && seams.hwp.engine.foreignCPU == -1);
        assert(seams.uncoreMsr.value == FirmwareUncoreLimit && seams.uncoreMsr.reads == 2 && seams.uncoreMsr.writes == 2);
        for (unsigned cpu = 0; cpu < StandbyCPUs; ++cpu) {
            assert(seams.cstMsr[cpu].value == FirmwareCstConfig);
            assert(seams.cstMsr[cpu].reads == 2 && seams.cstMsr[cpu].writes == 2);
            assert(seams.epbMsr[cpu].value == FirmwareEpb);
            assert(seams.epbMsr[cpu].reads == 2 && seams.epbMsr[cpu].writes == 2);
            assert(seams.hwp.io[cpu].request == (cpu < 4 ? UINT64_C(0x3701) : UINT64_C(0x2301)));
            assert(!seams.hwp.engine.cpu[cpu].foreign && !seams.hwp.engine.cpu[cpu].fault);
        }
        const auto &exit = controller.report().exit;
        assert(exit.cstDemote.active && exit.cstDemote.validMask == 0xff && exit.cstDemote.wroteMask == 0xff &&
               exit.cstDemote.clearedMask == 0xff && exit.cstDemote.restoredMask == 0xff &&
               exit.cstDemote.faultMask == 0);
        assert(exit.cstDemote.cpu0Saved == FirmwareCstConfig && exit.cstDemote.cpu0Held == HeldCstConfig);
        assert(exit.cstDemote.cpu4Saved == FirmwareCstConfig && exit.cstDemote.cpu4Held == HeldCstConfig);
        assert(exit.standbyEpb.active && exit.standbyEpb.validMask == 0xff && exit.standbyEpb.wroteMask == 0xff &&
               exit.standbyEpb.restoredMask == 0xff && exit.standbyEpb.faultMask == 0 &&
               exit.standbyEpb.cpu0Saved == FirmwareEpb && exit.standbyEpb.cpu0Held == HeldEpb &&
               exit.standbyEpb.cpu4Saved == FirmwareEpb && exit.standbyEpb.cpu4Held == HeldEpb);
        assert(exit.uncoreLimit.active && exit.uncoreLimit.readOk && exit.uncoreLimit.wrote &&
               exit.uncoreLimit.restored && !exit.uncoreLimit.fault &&
               exit.uncoreLimit.saved == FirmwareUncoreLimit && exit.uncoreLimit.held == HeldUncoreLimit);
        assert(exit.standbyHwp.applied && exit.standbyHwp.preMode == StandbyHwpMode::Performance &&
               exit.standbyHwp.standbyMode == StandbyHwpMode::Standby &&
               exit.standbyHwp.restoredMode == StandbyHwpMode::Performance &&
               exit.standbyHwp.cpu0Written == UINT64_C(0xc0001901) &&
               exit.standbyHwp.cpu4Written == UINT64_C(0xc0001501));
        assert(exit.telemetryPause.paused && exit.telemetryPause.skippedSamples == 1);
    }
}

// Failed entries before holdTuning (refused DISPLAY_OFF, display awake before DISPLAY_SLEPT, failed entry
// sample) touch neither 0xe2/0x1b0/0x620 nor HWP/telemetry; failures after holdTuning (startRuntime
// RuntimeDeep/Lifecycle, exit drain failure) restore every CPU's 0xe2/0x1b0, package 0x620, HWP mode and telemetry
// before DISPLAY_ON.
void tuningOnFailedEntriesAndDrainFailure() {
    for (unsigned earlyCase = 0; earlyCase < 3; ++earlyCase) {
        Controller controller = armed(1000, DisplayTrigger);
        B2Cycle cycle;
        Fake seams;
        Trigger trigger = Trigger::Explicit;
        if (earlyCase == 0) seams.off = refused();
        else if (earlyCase == 1) { trigger = Trigger::Display; seams.slept.headsAsleep = 0; seams.slept.gtReleased = 0; }
        else seams.captureOk = false;
        assert(cycle.enter(controller, trigger, seams) == Result::Aborted);
        assert(!bsp::linkStandby(&seams.link) && !seams.cstHold.active && !seams.epbHold.active &&
               !seams.uncoreHold.active && !bsp::engine::standbyActive(seams.hwp.hold) &&
               !bsp::telemetryQuieted(seams.telemetryGate));
        assert(seams.cstMsr[0].reads == 0 && seams.cstMsr[0].writes == 0 &&
               seams.epbMsr[0].reads == 0 && seams.epbMsr[0].writes == 0 &&
               seams.uncoreMsr.reads == 0 && seams.uncoreMsr.writes == 0 &&
               seams.cpuRendezvousPasses == 0 && seams.hwp.tickRearms == 0 && seams.telemetryRearms == 0);
        const auto &exit = controller.report().exit;
        assert(!exit.cstDemote.active && !exit.standbyEpb.active && !exit.uncoreLimit.active &&
               !exit.standbyHwp.applied && !exit.telemetryPause.paused);
    }
    for (Failure fail : {Failure::RuntimeDeep, Failure::Lifecycle}) {
        Controller controller = armed();
        B2Cycle cycle;
        Fake seams;
        seams.cstSharedScopes = true;
        seams.startFailure = fail;
        assert(cycle.enter(controller, Trigger::Explicit, seams) == Result::Aborted);
        assert(controller.report().failure == fail);
        assert((seams.tuningAtCapture == std::vector<bool>{false, true}));
        assert(!bsp::linkStandby(&seams.link) && !seams.cstHold.active && !seams.epbHold.active &&
               !seams.uncoreHold.active && seams.hwp.tickRearms == 1 && seams.telemetryRearms == 1);
        assert(seams.uncoreMsr.value == FirmwareUncoreLimit);
        for (unsigned cpu = 0; cpu < StandbyCPUs; ++cpu) {
            assert(seams.cstMsr[cpu].value == FirmwareCstConfig);
            assert(seams.epbMsr[cpu].value == FirmwareEpb);
            assert(seams.hwp.io[cpu].request == (cpu < 4 ? UINT64_C(0x3701) : UINT64_C(0x2301)));
            assert(!seams.hwp.engine.cpu[cpu].foreign);
        }
        assert(controller.report().exit.cstDemote.active && controller.report().exit.cstDemote.restoredMask == 0xff);
        assert(controller.report().exit.standbyEpb.active && controller.report().exit.standbyEpb.restoredMask == 0xff);
        assert(controller.report().exit.uncoreLimit.active && controller.report().exit.uncoreLimit.restored);
        assert(controller.report().exit.standbyHwp.applied);
    }
    {
        Controller controller = armed();
        B2Cycle cycle;
        Fake seams;
        assert(cycle.enter(controller, Trigger::Explicit, seams) == Result::Accepted);
        seams.stopOk = false;
        assert(cycle.finish(controller, FinishKind::Exit, controller.interval(), seams, false) == Result::Aborted);
        assert(controller.report().failure == Failure::Drain);
        assert(!bsp::linkStandby(&seams.link) && seams.uncoreMsr.value == FirmwareUncoreLimit);
        for (unsigned cpu = 0; cpu < StandbyCPUs; ++cpu) {
            assert(seams.cstMsr[cpu].value == FirmwareCstConfig);
            assert(seams.epbMsr[cpu].value == FirmwareEpb);
            assert(seams.hwp.io[cpu].request == (cpu < 4 ? UINT64_C(0x3701) : UINT64_C(0x2301)));
        }
        assert(controller.report().exit.cstDemote.restoredMask == 0xff &&
               controller.report().exit.standbyEpb.restoredMask == 0xff &&
               controller.report().exit.uncoreLimit.restored && seams.hwp.tickRearms == 1);
    }
}

// CstDemoteHold pure edge cases: idempotent release when not held, double hold without clobbering saved,
// firmware 0xe2 with bits 30:25 already clear (zero WRMSRs at entry and exit), sticky hardware demote bit,
// and #GP faults on entry read, entry write, post-write readback, and exit restore write.
void cstDemoteIdempotencySharedScopeAndFaults() {
    // Release when not active is idempotent and touches no MSR.
    {
        Fake seams;
        CstDemoteSummary summary {};
        summary.active = true;
        unsigned restoreCalls = 0;
        releaseCstDemote(seams.cstHold, summary, [&] { ++restoreCalls; });
        assert(!summary.active && !summary.validMask && !summary.restoredMask && restoreCalls == 0);
    }
    // Double hold does not overwrite saved with the cleared value.
    {
        Fake seams;
        seams.cstSharedScopes = true;
        unsigned savePasses = 0, applyPasses = 0;
        auto save = [&] {
            ++savePasses;
            for (unsigned cpu = 0; cpu < StandbyCPUs; ++cpu) { auto io = seams.makeCstIo(cpu); saveCstDemoteCpu(seams.cstHold, cpu, io); }
        };
        auto apply = [&] {
            ++applyPasses;
            for (unsigned cpu = 0; cpu < StandbyCPUs; ++cpu) { auto io = seams.makeCstIo(cpu); applyCstDemoteCpu(seams.cstHold, cpu, io); }
        };
        holdCstDemote(seams.cstHold, save, apply);
        holdCstDemote(seams.cstHold, save, apply);
        assert(savePasses == 1 && applyPasses == 1 && seams.cstHold.saved[4] == FirmwareCstConfig);
        CstDemoteSummary out {};
        releaseCstDemote(seams.cstHold, out, [&] {
            for (unsigned cpu = 0; cpu < StandbyCPUs; ++cpu) { auto io = seams.makeCstIo(cpu); restoreCstDemoteCpu(seams.cstHold, cpu, io); }
        });
        assert(out.active && out.restoredMask == 0xff && seams.cstMsr[4].value == FirmwareCstConfig);
    }
    // Firmware already left bits 30:25 clear: one read per CPU, zero writes at entry, zero writes at exit.
    {
        Controller controller = armed();
        B2Cycle cycle;
        Fake seams;
        for (auto &m : seams.cstMsr) m.value = HeldCstConfig;
        assert(cycle.enter(controller, Trigger::Explicit, seams) == Result::Accepted);
        for (const auto &m : seams.cstMsr) assert(m.reads == 1 && m.writes == 0);
        seams.now = 500;
        assert(cycle.finish(controller, FinishKind::Exit, controller.interval(), seams, false) == Result::Completed);
        for (const auto &m : seams.cstMsr) assert(m.reads == 1 && m.writes == 0 && m.value == HeldCstConfig);
        const auto &cst = controller.report().exit.cstDemote;
        assert(cst.active && cst.validMask == 0xff && cst.wroteMask == 0 && cst.clearedMask == 0xff &&
               cst.restoredMask == 0 && cst.faultMask == 0 && cst.cpu0Saved == HeldCstConfig &&
               cst.cpu0Held == HeldCstConfig);
    }
    // Hardware keeps bit 30 sticky on CPU 4: validMask stays 0xff, clearedMask clears bit 4, and restore still restores.
    {
        Controller controller = armed();
        B2Cycle cycle;
        Fake seams;
        seams.cstMsr[4].stickyMask = UINT64_C(1) << 30;
        assert(cycle.enter(controller, Trigger::Explicit, seams) == Result::Accepted);
        seams.now = 500;
        assert(cycle.finish(controller, FinishKind::Exit, controller.interval(), seams, false) == Result::Completed);
        const auto &cst = controller.report().exit.cstDemote;
        assert(cst.validMask == 0xff && cst.wroteMask == 0xff && cst.clearedMask == 0xef && cst.restoredMask == 0xff &&
               cst.faultMask == 0 && cst.cpu4Held == (HeldCstConfig | (UINT64_C(1) << 30)));
    }
    // #GP faults on CPU 2 entry read, CPU 5 entry write, CPU 6 post-write readback, and CPU 7 restore write.
    {
        Controller controller = armed();
        B2Cycle cycle;
        Fake seams;
        seams.cstMsr[2].failReadAt = 1;   // entry save read faults: never written or restored
        seams.cstMsr[5].failWriteAt = 1;  // entry clear write faults: never restored
        seams.cstMsr[6].failReadAt = 2;   // entry write succeeds, readback faults: still restored on exit
        seams.cstMsr[7].failWriteAt = 2;  // entry succeeds, exit restore write faults
        assert(cycle.enter(controller, Trigger::Explicit, seams) == Result::Accepted);
        assert(seams.cstMsr[2].writes == 0);
        assert(seams.cstMsr[5].value == FirmwareCstConfig);
        assert(seams.cstMsr[6].value == HeldCstConfig);
        seams.now = 500;
        assert(cycle.finish(controller, FinishKind::Exit, controller.interval(), seams, false) == Result::Completed);
        const auto &cst = controller.report().exit.cstDemote;
        constexpr uint8_t expectedFaults = (1U << 2) | (1U << 5) | (1U << 6) | (1U << 7);
        assert(cst.active && cst.faultMask == expectedFaults);
        assert(cst.wroteMask == uint8_t(0xff & ~((1U << 2) | (1U << 5))));
        assert(cst.validMask == uint8_t(0xff & ~((1U << 2) | (1U << 5) | (1U << 6))));
        assert(cst.restoredMask == uint8_t(cst.wroteMask & ~(1U << 7)));
        assert(seams.cstMsr[6].value == FirmwareCstConfig);  // restored despite readback fault
        assert(!seams.cstHold.active);
    }
}

// engineModeSysctl updates engineRequested mid-standby: wake restores the newly requested Balanced mode
// before DISPLAY_ON and records pre=performance, standby=standby, restored=balanced in the report; subsequent
// Balanced and Saver cycles (including live Lunar Lake 0x01071937 P-core / 0x010a1523 E-core caps ->
// 0xc0001901 / 0xc0001501, plus advisory 0x620/0x1b0 #GP faults that never fail the interval) each enter
// StandbyRow and restore cleanly with foreignCPU=-1.
void standbyHwpModeChangeMidInterval() {
    Controller controller = everyday();
    B2Cycle cycle;
    Fake seams;
    seams.uncoreMsr.failReadAt = 1;  // advisory 0x620 #GP fault does not abort standby
    seams.epbMsr[3].failReadAt = 1;  // advisory 0x1b0 #GP fault on CPU 3 does not abort standby
    assert(cycle.enter(controller, Trigger::Display, seams) == Result::Accepted);
    assert(bsp::linkStandby(&seams.link));
    seams.hwp.requested = bsp::engine::Mode::Balanced;
    seams.now = 65000000000ULL;
    assert(cycle.finish(controller, FinishKind::DisplayWake, controller.interval(), seams, false) == Result::Completed);
    assert(!bsp::linkStandby(&seams.link));
    const auto &exit1 = controller.report().exit;
    assert(exit1.uncoreLimit.active && !exit1.uncoreLimit.readOk && exit1.uncoreLimit.fault);
    assert(exit1.standbyEpb.active && exit1.standbyEpb.faultMask == (1U << 3) &&
           exit1.standbyEpb.restoredMask == uint8_t(0xff & ~(1U << 3)));
    const auto &hwp = exit1.standbyHwp;
    assert(hwp.applied && hwp.preMode == StandbyHwpMode::Performance &&
           hwp.standbyMode == StandbyHwpMode::Standby && hwp.restoredMode == StandbyHwpMode::Balanced);
    for (unsigned cpu = 0; cpu < StandbyCPUs; ++cpu) {
        assert(seams.hwp.io[cpu].request == (cpu < 4 ? UINT64_C(0x80003701) : UINT64_C(0x80002301)));
        assert(!seams.hwp.engine.cpu[cpu].foreign);
    }
    seams.uncoreMsr = UncoreMsr {};
    seams.epbMsr[3] = EpbMsr {};
    for (unsigned cpu = 0; cpu < 4; ++cpu) seams.hwp.io[cpu].caps = UINT64_C(0x01071937);
    for (unsigned cpu = 4; cpu < 8; ++cpu) seams.hwp.io[cpu].caps = UINT64_C(0x010a1523);
    seams.hwp.engine.target = seams.hwp.requested = bsp::engine::Mode::Saver;
    seams.hwp.commit(66000000000ULL);
    seams.now = 67000000000ULL;
    assert(cycle.enter(controller, Trigger::Display, seams) == Result::Accepted);
    for (unsigned cpu = 0; cpu < StandbyCPUs; ++cpu)
        assert(seams.hwp.io[cpu].request == (cpu < 4 ? UINT64_C(0xc0001901) : UINT64_C(0xc0001501)));
    seams.now = 130000000000ULL;
    assert(cycle.finish(controller, FinishKind::DisplayWake, controller.interval(), seams, false) == Result::Completed);
    const auto &saverHwp = controller.report().exit.standbyHwp;
    assert(saverHwp.applied && saverHwp.preMode == StandbyHwpMode::Saver &&
           saverHwp.standbyMode == StandbyHwpMode::Standby && saverHwp.restoredMode == StandbyHwpMode::Saver &&
           saverHwp.cpu0Written == UINT64_C(0xc0001901) && saverHwp.cpu4Written == UINT64_C(0xc0001501));
    for (unsigned cpu = 0; cpu < StandbyCPUs; ++cpu) {
        assert(seams.hwp.io[cpu].request == (cpu < 4 ? UINT64_C(0xc0001901) : UINT64_C(0xc0001501)));
        assert(!seams.hwp.engine.cpu[cpu].foreign);
    }
    assert(seams.hwp.engine.foreignCPU == -1);
}

// AML may fail on either display edge. Entry failure must unwind the device and CPU holds
// without admitting C10. Exit failure must still put the GT back and end the interval.
static void firmwareFailures() {
    for (bool entryFails : {true, false}) {
        Controller controller = armed(1000, DisplayTrigger);
        B2Cycle cycle;
        Fake seams;
        seams.entryRc = entryFails ? -1 : 0;
        seams.exitRc = entryFails ? 0 : -1;
        Result result = cycle.enter(controller, Trigger::Display, seams);
        if (!entryFails) {
            assert(result == Result::Accepted && seams.pepdActive);
            result = cycle.finish(controller, FinishKind::DisplayWake, controller.interval(), seams, false);
        }
        const auto &report = controller.report();
        assert(result == Result::Aborted && !seams.pepdActive && !seams.ltrHeld && !cycle.owed());
        assert(report.failure == (entryFails ? Failure::PepdEntry : Failure::PepdExit));
        assert(report.exit.pepdAttempted == 7 && report.exit.pepdEntryRc == seams.entryRc);
        assert(report.exit.pepdExitRc == seams.exitRc && seams.count(Start) == (entryFails ? 0u : 1u));
    }
    // A refused wake AML method leaves an inverse owed. An explicit interval following
    // that display-triggered wake must finish recovery before reopening runtime C10.
    Controller controller = armed(1000, DisplayTrigger);
    B2Cycle cycle;
    Fake seams;
    assert(cycle.enter(controller, Trigger::Display, seams) == Result::Accepted);
    seams.exitRc = -1;
    assert(cycle.finish(controller, FinishKind::DisplayWake, controller.interval(), seams, false) == Result::Aborted);
    assert(seams.inversePending && cycle.platformOwed() && cycle.platformRetryDue());
    // Interval-owned timer retry recovers a failed platform/peer restore while Active, bounded at CommitRetries.
    assert(!cycle.retryPlatformRestore(seams) && cycle.platformOwed() && cycle.platformRetryDue());
    seams.exitRc = 0;
    assert(cycle.retryPlatformRestore(seams) && !cycle.platformOwed() && !cycle.platformRetryDue() && !seams.inversePending);
    // Also verify recovery at the start of a subsequent explicit interval when timer retries did not complete yet.
    assert(controller.arm(1000, DisplayTrigger) == Result::Accepted);
    assert(cycle.enter(controller, Trigger::Display, seams) == Result::Accepted);
    seams.exitRc = -1;
    assert(cycle.finish(controller, FinishKind::DisplayWake, controller.interval(), seams, false) == Result::Aborted);
    for (unsigned i = 0; i < B2Cycle::CommitRetries; ++i) {
        assert(cycle.platformRetryDue());
        assert(!cycle.retryPlatformRestore(seams));
    }
    assert(cycle.platformOwed() && !cycle.platformRetryDue());
    seams.exitRc = 0;
    assert(controller.arm(1000, 0) == Result::Accepted);
    assert(cycle.enter(controller, Trigger::Explicit, seams) == Result::Accepted);
    assert(!seams.inversePending && seams.pepdActive);
    cycle.finish(controller, FinishKind::Disarm, controller.interval(), seams, true);
    assert(!seams.pepdActive && !seams.ltrHeld);

}

int main() {
    firmwareFailures();
    bootWaitsForReadyService();
    bootMatchSuppliesReadyServiceAndRejectsInactive();
    refusedNoDeviceHoldsNothing();
    tuningHeldAcrossEveryFinishKind();
    tuningOnFailedEntriesAndDrainFailure();
    cstDemoteIdempotencySharedScopeAndFaults();
    standbyHwpModeChangeMidInterval();
    everydayRepeatsCycles();
    everydayHasNoDeadline();
    everydayFailureDisables();
    everydayKeepsGoingWithoutAFault();
    everydayEndsOnADebtThatStays();
    explicitArmIsUnaffected();
    ltrHeldAcrossTheInterval();
    ltrHoldOnFailedEntries();
    ltrReleasedWhenTheDrainFails();
    displaySleepOrdering();
    displayWokeBeforeEntry();
    displayTriggerNeedsItsBit();
    gtPutBackIsRetried();
    timeoutDuringDisplaySleep();
    entryFailureAfterDisplaySleepPutsGtBack();
    gtIntervalReadings();
    gtStepResultIsRecorded();
    successOrdering();
    refusedDisplayOffHoldsNothing();
    failedDisplayOffWithFailedRecoveryIsRelit();
    snapshotFailureAfterDisplayOffRelights();
    runtimeFailureRelights();
    exitFailuresStillRelight();
    refusedDisplayOnIsRetriedUntilAccepted();
    failedRelightCommitsAreBounded();
    timeoutAndDisarm();
    return 0;
}
