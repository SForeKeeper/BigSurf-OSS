// SPDX-License-Identifier: BSD-3-Clause
#include "../SofMicStream.hpp"
#include "../Capture.hpp"
#include "SdwModel.hpp"
#include <cassert>

using namespace BigSurfAudio;
using namespace BigSurfAudio::Sof;

namespace {
constexpr uint32_t kPp = 0x800, kSavedPp = 1u << 29;
constexpr uint64_t kBase = 0x80000000;
constexpr uint32_t kMap = Sdw::shimBase(0) + Sdw::shimPcmsycm(kPcm4Pdi);
constexpr uint32_t kBdl = 4096;
constexpr uint32_t kRoute = 0x11400, kTx = 0x73210, kRx = 0x73200, kDone = 0x73214;
constexpr uint32_t kBusy = 1u << 31;

struct Dsp final : Mmio {
    std::map<uint32_t, uint32_t> regs;
    std::vector<uint32_t> requests;
    uint32_t reject = 0, drop = 0;
    uint32_t read32(uint32_t offset) override {
        if (offset == kRoute + 0x20) return ((regs[kRx] | regs[kDone]) & kBusy) != 0;
        return regs[offset];
    }
    uint16_t read16(uint32_t offset) override { return uint16_t(read32(offset)); }
    uint8_t read8(uint32_t offset) override { return uint8_t(read32(offset)); }
    void write16(uint32_t offset, uint16_t value) override { write32(offset, value); }
    void write8(uint32_t offset, uint8_t value) override { write32(offset, value); }
    void write32(uint32_t offset, uint32_t value) override {
        if (offset == kRx || offset == kDone) {
            regs[offset] = 0;
        } else if (offset == kTx) {
            const uint32_t request = value & ~kBusy;
            requests.push_back(request);
            regs[kTx] = 0;
            regs[kDone] = kBusy;
            if (request != drop)
                regs[kRx] = 0xa0000000 | (request & 0x5f000000) | uint32_t(request == reject);
        } else {
            regs[offset] = value;
        }
    }
};

struct Callbacks final : WrapHook, StopScheduler {
    unsigned wraps = 0, stops = 0;
    void wrapped() override { ++wraps; }
    void scheduleStop() override { ++stops; }
};

struct OtherClient final : LinkClient {
    unsigned interrupts = 0;
    void streamInterrupt() override { ++interrupts; }
    void busError(uint32_t) override {}
};

struct Rig : SdwModel::Rig {
    Rt1320::Driver codec{link, m};
    uint8_t micBytes[5] = {0xd6, 0xc5, 0, 0, 1};
    InitTable mic{micBytes, 1};
    std::vector<uint8_t> memory;

    Rig() : memory(kBdl + kPcm4BufferBytes) {
        hda.capPP = kPp;
        hda.capSPIB = 0x700;
        hda.inputStreams = 4;
        hda.outputStreams = 2;
        m.regs[kPp + 4] = kSavedPp;
        m.dmaDevice = kBase;
        m.dmaCpu = memory.data();
        m.dmaSize = uint32_t(memory.size());
        acpi();
        m.part.classId = 1;
        m.part.reset();
        codec.setMicTables(&mic, &mic);
        link.setDriver(&codec);
        link.enableControllerInterrupts();
        assert(link.startup() == LinkStatus::Ok);
        assert(link.waitForInitialization(5000000));
        assert(codec.mic().status == Rt1320::AmpStatus::Ok);
    }

    MicDmaEndpoints select(uint32_t host = 0, uint32_t link = 0) {
        return selectMicDma(m, hda, 0x1000, host, link);
    }
    DmaRegion bdl() { return {kBase, memory.data(), kBdl}; }
    DmaRegion samples() { return {kBase + kBdl, memory.data() + kBdl, kPcm4BufferBytes}; }
    uint32_t linkCtl(unsigned index) { return kPp + 0x10 + (hda.inputStreams + hda.outputStreams + index) * 0x10; }
};

struct LiveRig : Rig {
    Dsp dsp;
    Session session;
    Callbacks callbacks;
    IpcTransport ipc{dsp, m, session};
    MicStream stream{link, codec, props, m, m, hda, select()};
    uint8_t controls[788] = {};
    Pcm4Topology topology{controls, controls, controls}; // The builder's exact payloads are tested separately.

    LiveRig() {
        session.route = kRoute;
        session.active = session.ipcUsable = true;
    }

    MicStreamStatus start() { return stream.startCapture(topology, ipc, bdl(), samples(), &callbacks, callbacks); }
    void interrupt(uint8_t status) {
        m.sdSts |= status;
        stream.streamInterrupt();
    }
    bool requested(uint32_t id) const {
        return std::find(dsp.requests.begin(), dsp.requests.end(), id) != dsp.requests.end();
    }
};
} // namespace

int main() {
    {
        const uint8_t samples[] = {0, 0xff, 0xff, 0xff, 0, 2, 0, 0,
                                   0, 1, 0, 0,       0, 2, 0, 0};
        const auto levels = measureMic(samples, 2);
        assert(levels.frames == 2 && levels.rms[0] == 1 && levels.rms[1] == 2);
        assert(levels.peak[0] == 1 && levels.peak[1] == 2);
        assert(levels.varying[0] == 1 && !levels.varying[1]);
    }
    {
        Rig r;
        const auto endpoints = r.select(1u << 0, 1u << 1);
        assert(endpoints.host == 1 && endpoints.link == 0);
        assert(r.select(0xf, 0).host == 0xff);
        assert(!selectMicDma(r.m, r.hda, kPp).valid());
        const MicDmaEndpoints bad{16, 0};
        assert(!bad.valid());
    }
    {
        Rig r;
        const auto endpoints = r.select(0, 1);
        assert(endpoints.hostTag() == 1 && endpoints.linkTag() == 2);
        const unsigned before = r.m.part.writes.size();
        MicStream stream(r.link, r.codec, r.props, r.m, r.m, r.hda, endpoints);
        assert(stream.prepare(r.bdl(), r.samples()) == MicStreamStatus::Ready);
        assert(r.m.sdFmt == 0x0041 && r.m.sdCbl == kPcm4BufferBytes && r.m.sdLvi == 31);
        assert(r.m.regs16[r.linkCtl(1) + 4] == 0x0041);
        assert((r.m.regs[r.linkCtl(1)] & 0x00f00000) == 0x00200000);
        assert(r.m.regs16[kMap] == 0x8210 && r.m.regs[kPp + 4] == (kSavedPp | (1u << 30) | 3));
        assert(stream.startHost() == MicStreamStatus::Ready);
        assert(r.m.dmaRunning);
        assert(!(r.m.regs[r.linkCtl(1)] & 2));
        assert(stream.startLink() == MicStreamStatus::Ready);
        assert(r.m.regs[r.linkCtl(1)] & 2);
        assert(r.m.part.reg(Rt1320::kPde11Actual) == Rt1320::kPs0);
        stream.stopHost();
        assert(!r.m.dmaRunning && (r.m.regs[r.linkCtl(1)] & 2));
        stream.stopLink();
        assert(stream.release());
        assert(r.m.regs16[kMap] == 0x8000 && r.m.regs[kPp + 4] == kSavedPp);
        assert(r.m.part.reg(Rt1320::kPde11Actual) == Rt1320::kPs3);
        assert(r.m.part.reg(Rt1320::kFu113Mute1) == 1 && r.m.part.reg(Rt1320::kFu14Mute1) == 1);
        assert(stream.report().dmaReleased && stream.report().busReleased);
        for (unsigned i = before; i < r.m.part.writes.size(); ++i) {
            const uint32_t address = r.m.part.writes[i].addr;
            assert(!(address & (1u << 30)) || ((address >> 22) & 7) != Rt1320::kFuncAmp);
        }
    }
    {
        Rig r;
        r.m.part.regs[Rt1320::kFu21Mute1] = 0;
        MicStream stream(r.link, r.codec, r.props, r.m, r.m, r.hda, r.select());
        assert(stream.prepare(r.bdl(), r.samples()) == MicStreamStatus::AmplifierUnsafe);
        assert(r.m.regs[kPp + 4] == kSavedPp && r.m.part.reg(Rt1320::kPde11Actual) == Rt1320::kPs3);
        assert(stream.release());
    }
    {
        Rig r;
        MicStream stream(r.link, r.codec, r.props, r.m, r.m, r.hda, r.select());
        r.m.nakAddress = Rt1320::kPde11Request;
        assert(stream.prepare(r.bdl(), r.samples()) == MicStreamStatus::MicPower);
        r.m.nakAddress = UINT32_MAX;
        stream.stopHost();
        stream.stopLink();
        assert(stream.release());
        assert(r.m.regs[kPp + 4] == kSavedPp && r.m.regs16[kMap] == 0x8000);
    }
    {
        LiveRig r;
        OtherClient other;
        r.link.setClient(&other);
        assert(r.start() == MicStreamStatus::Ready && r.stream.running());
        assert(r.start() == MicStreamStatus::Busy);
        assert(r.requested(0x13030004) && r.requested(0x13020004));
        // Cross the wrap position with two interrupts on the running descriptor.
        r.m.clock = r.m.runStart + 341000;
        r.interrupt(HdaS::INT_COMPLETE);
        assert(r.stream.currentFrame() > kPcm4RingFrames - 200);
        r.m.clock = r.m.runStart + 343000;
        r.interrupt(HdaS::INT_COMPLETE);
        assert(r.stream.currentFrame() < 300 && r.callbacks.wraps == 1);
        assert(r.stream.report().periods == 2 && r.stream.report().wraps == 1);
        const auto before = other.interrupts;
        r.link.thread();
        assert(other.interrupts == before + 1);

        r.interrupt(HdaS::INT_FIFO_ERR | HdaS::INT_COMPLETE);
        r.stream.busError(Sdw::INT_PARITY);
        assert(r.stream.report().fault == MicFault::Fifo && r.callbacks.stops == 1 && r.callbacks.wraps == 1);
        assert(r.stream.currentFrame() == 0 && r.m.dmaRunning);
        // Run the queued work, then close a second time.
        assert(r.stream.stopCapture(r.ipc) && r.stream.stopCapture(r.ipc));
        assert(!r.m.dmaRunning && r.stream.currentFrame() == 0);
        assert(r.stream.report().graphReleased && r.stream.report().dmaReleased);
        assert(r.requested(0x12020000) && r.requested(0x12030000));
        r.interrupt(HdaS::INT_COMPLETE);
        assert(r.callbacks.wraps == 1 && r.callbacks.stops == 1);
        assert(r.start() == MicStreamStatus::Ready && !r.stream.faulted());
        r.interrupt(HdaS::INT_DESC_ERR);
        assert(r.stream.report().fault == MicFault::Descriptor && r.callbacks.stops == 2);
        assert(r.stream.stopCapture(r.ipc));
        assert(!r.stream.report().levels.frames);
    }
    {
        LiveRig r;
        assert(r.start() == MicStreamStatus::Ready);
        auto *samples = r.samples().cpu;
        constexpr uint32_t periodFrames = kPcm4PeriodBytes / kPcm4FrameBytes;
        samples[1] = 8;
        samples[5] = 4;
        samples[kPcm4PeriodBytes + 1] = 127; // Next, unconfirmed period.
        r.m.clock = r.m.runStart + 12000;
        r.interrupt(HdaS::INT_COMPLETE);
        assert(r.stream.currentFrame() >= periodFrames);
        assert(r.stream.stopCapture(r.ipc));
        const auto &levels = r.stream.report().levels;
        assert(levels.frames == periodFrames && levels.peak[0] == 8 && levels.peak[1] == 4);
        assert(levels.varying[0] == 1 && levels.varying[1] == 1);
        assert(r.start() == MicStreamStatus::Ready && !r.stream.report().levels.frames);

        // Cross the ring boundary and then one period into the new cycle.
        samples[1] = 127;
        samples[kPcm4BufferBytes - kPcm4FrameBytes + 1] = 64;
        samples[kPcm4PeriodBytes + 1] = 255; // Currently written partial period.
        r.m.clock = r.m.runStart + 341000;
        r.interrupt(HdaS::INT_COMPLETE);
        r.m.clock = r.m.runStart + 355000;
        r.interrupt(HdaS::INT_COMPLETE);
        assert(r.stream.report().wraps == 1 && r.stream.currentFrame() >= periodFrames);
        assert(r.stream.stopCapture(r.ipc));
        assert(levels.frames == 8 * periodFrames && levels.peak[0] == 127);
        assert(levels.rms[0] == 1 && levels.varying[0] == 3 && !levels.peak[1]);
    }
    {
        LiveRig r;
        r.m.pde11DelayUs = UINT64_MAX; // ACK the request but remain in PS3.
        const auto start = r.m.clock;
        assert(r.start() == MicStreamStatus::MicPower);
        assert(r.m.clock - start >= uint64_t(Rt1320::kPdeRetry) * Rt1320::kPdeSleepMinUs);
        assert(!r.stream.running() && !r.m.dmaRunning && r.dsp.requests.empty());
        const auto &report = r.stream.report();
        assert(report.transfer == Xfer::Ok && report.pde11 == Rt1320::kPs3);
        assert(report.micMuted && report.micPs3 && report.busReleased && report.dmaReleased);
        assert(r.m.part.reg(Rt1320::kFu113Mute1) == 1 && r.m.part.reg(Rt1320::kFu14Mute1) == 1);
        assert(r.m.regs16[kMap] == 0x8000 && r.link.busParams().bandwidth == 0);
        r.m.pde11DelayUs = 3000;
        assert(r.start() == MicStreamStatus::Ready && r.stream.stopCapture(r.ipc));
    }
    {
        LiveRig r;
        r.m.hangAddress = Sdw::dpn(10, Sdw::DPN_OFFSETCTRL1, 1);
        const auto start = r.m.clock;
        assert(r.start() == MicStreamStatus::BusPrepare);
        assert(r.m.clock - start >= Sdw::TX_TIMEOUT_US);
        assert(!r.stream.running() && !r.m.dmaRunning && r.dsp.requests.empty());
        const auto &report = r.stream.report();
        assert(report.transfer == Xfer::Timeout && report.busReleased && report.dmaReleased);
        assert(report.micMuted && report.micPs3 && r.m.part.reg(Rt1320::kPde11Actual) == Rt1320::kPs3);
        assert(r.m.regs16[kMap] == 0x8000 && r.link.busParams().bandwidth == 0 && r.link.busParams().nextBank == 1);
    }
    {
        LiveRig r;
        assert(r.start() == MicStreamStatus::Ready);
        const auto tick = [&] {
            r.m.clock += Cap::kWatchdogUs;
            r.stream.serviceCapture();
        };
        // Healthy DMA keeps progressing even when period IRQs aren't delivered.
        for (unsigned i = 0; i < 5; ++i) tick();
        assert(r.stream.running() && !r.stream.faulted());
        const uint32_t position = r.stream.currentFrame();
        r.m.stallAtUs = r.m.clock;
        for (unsigned i = 1; i < Cap::kStallUs / Cap::kWatchdogUs; ++i) {
            tick();
            assert(r.stream.currentFrame() == position && !r.stream.faulted());
        }
        tick();
        assert(r.stream.report().fault == MicFault::Stall && r.callbacks.stops == 1);
        tick();
        assert(r.callbacks.stops == 1);
        assert(r.stream.stopCapture(r.ipc) && !r.stream.running() && !r.m.dmaRunning);
        const auto &report = r.stream.report();
        assert(report.micMuted && report.micPs3 && report.busReleased && report.dmaReleased && report.graphReleased);
        assert(r.m.regs16[kMap] == 0x8000 && r.link.busParams().bandwidth == 0);
        tick();
        r.m.stallAtUs = UINT64_MAX;
        assert(r.start() == MicStreamStatus::Ready);
        tick();
        assert(!r.stream.faulted() && r.callbacks.stops == 1 && r.stream.stopCapture(r.ipc));
    }
    {
        LiveRig r;
        r.dsp.reject = 0x11030006; // Refuse the second pipeline after creating the first.
        assert(r.start() == MicStreamStatus::GraphSetup && !r.stream.running());
        assert(r.stream.report().ipcStatus == IpcStatus::FirmwareError);
        assert(r.stream.report().ipcFailedStep == Pcm4Step::CreateHost);
        assert(r.requested(0x12020000) && !r.requested(0x12030000));
        assert(r.stream.report().graphReleased && r.stream.report().dmaReleased && r.stream.report().micPs3);
        r.dsp.reject = 0;
        assert(r.start() == MicStreamStatus::Ready);
        assert(r.stream.stopCapture(r.ipc));
    }
    {
        LiveRig r;
        r.dsp.drop = 0x11020006; // Creation may have completed even without a reply.
        assert(r.start() == MicStreamStatus::GraphSetup && !r.stream.running());
        assert(r.stream.report().ipcStatus == IpcStatus::Timeout && !r.stream.report().graphReleased);
        assert(r.stream.report().dmaReleased && r.stream.report().micPs3 && !r.m.dmaRunning);
        assert(!r.stream.stopCapture(r.ipc) && r.start() == MicStreamStatus::Busy);
    }
    {
        LiveRig r;
        bool cancelled = false;
        r.x.independent = [&] {
            if (cancelled) return;
            cancelled = true;
            assert(!r.stream.stopCapture(r.ipc));
        };
        assert(r.start() == MicStreamStatus::Interrupted && cancelled);
        assert(r.dsp.requests.empty() && r.stream.stopCapture(r.ipc));
        assert(r.stream.report().dmaReleased && r.stream.report().micPs3 && r.callbacks.stops == 0);
    }
}
