// SPDX-License-Identifier: BSD-3-Clause
#include "../SofOutputControls.hpp"
#include "../SofPlaybackStream.hpp"
#include "../Capture.hpp"
#include "../SofMicStream.hpp"
#include "../Stages.hpp"
#include "LinuxVcPreset.hpp"
#include "SdwModel.hpp"
#include <cassert>
#include <cstdio>
#include <cstring>
#include <fstream>

using namespace BigSurfAudio;
using namespace BigSurfAudio::Sof;

namespace {
constexpr uint32_t Route = 0x11400, Rx = 0x73200, Tx = 0x73210, Done = 0x73214;
constexpr uint32_t RxExtension = 0x73300, TxExtension = 0x73380, Busy = 1u << 31;
constexpr uint32_t Down = 0x188000, Up = 0x181000, Pp = 0x804;
constexpr uint32_t Ceiling = 0x44020007, CeilingGet = 0x43020007;
constexpr uint32_t HostGain = 0x44000007, HostGainGet = 0x43000007;
constexpr uint64_t Base = 0x80000000;
constexpr bool Continue = false;

struct Dsp final : Mmio {
    std::map<uint32_t, uint32_t> regs;
    std::vector<uint32_t> requests;
    SdwModel::Model &host;
    uint32_t reject = 0, drop = 0, cap = 0, hostGain = 0;
    bool wrongGain = false, nonzeroHostGain = false, linkBeforeHost = false, capReadBeforeHost = false;
    bool hostRun = false, hostReadMutedAfterRun = false, wrongHostGain = false;
    explicit Dsp(SdwModel::Model &hardware) : host(hardware) {}
    uint32_t read32(uint32_t o) override {
        if (o == Route + 0x20) return ((regs[Rx] | regs[Done]) & Busy) != 0;
        return regs[o];
    }
    uint16_t read16(uint32_t o) override { return uint16_t(read32(o)); }
    uint8_t read8(uint32_t o) override { return uint8_t(read32(o)); }
    void write16(uint32_t o, uint16_t v) override { write32(o, v); }
    void write8(uint32_t o, uint8_t v) override { write32(o, v); }
    void write32(uint32_t o, uint32_t v) override {
        if (o == Rx || o == Done) { regs[o] = 0; return; }
        regs[o] = v;
        if (o != Tx) return;
        const uint32_t primary = v & ~Busy;
        requests.push_back(primary);
        regs[Tx] = 0;
        regs[Done] = Busy;
        if (primary == drop) return;
        const uint32_t status = primary == reject ? 3 : 0;
        regs[Rx] = 0xa0000000 | (primary & 0x5f000000) | status;
        regs[RxExtension] = regs[TxExtension];
        if (primary == HostGain) {
            hostGain = regs[Down + 4];
            nonzeroHostGain |= hostGain != 0;
        }
        if (primary == 0x13000004) hostRun = true;
        if (primary == 0x13000003) hostRun = false;
        if (primary == HostGainGet) {
            assert(regs[TxExtension] == 0x20000030);
            hostReadMutedAfterRun = hostRun && host.out.running &&
                host.part.reg(Rt1320::kFu21Mute1) == 1 && host.part.reg(Rt1320::kFu21Mute2) == 1 &&
                host.part.reg(Rt1320::kPde23Actual) == Rt1320::kPs0;
            regs[Up] = 0;
            regs[Up + 4] = hostGain;
            regs[Up + 24] = 1;
            regs[Up + 28] = hostGain - unsigned(wrongHostGain);
        }
        if (primary == Ceiling) cap = regs[Down + 4];
        if (primary == CeilingGet) {
            assert(regs[TxExtension] == 0x20000030);
            capReadBeforeHost |= !host.out.running;
            regs[Up] = 0;
            regs[Up + 4] = cap;
            regs[Up + 24] = 1;
            regs[Up + 28] = cap + unsigned(wrongGain);
        }
        if (primary == 0x13010004) linkBeforeHost = !host.out.running;
    }
};

struct PlaybackHda : SdwModel::Model {
    bool allowDspDrain = true;
    void write32(uint32_t o, uint32_t v) override {
        const bool starting = o == kOutSd && (v & 2) && !out.running;
        SdwModel::Model::write32(o, v);
        if (!starting) return;
        constexpr uint32_t linkCtl = 0x800 + 0x10 + (11 + 9 + 11) * 0x10;
        // Unlike a coupled A6 route, the DSP pulls from the host FIFO even
        // with the physical amp muted. Require its separate link descriptor.
        if (!(regs[Pp] & (1u << SdwModel::kIss))) return;
        out.entryEnd = 0;
        if (allowDspDrain && (regs[linkCtl] & 2) && (regs16[SdwModel::kSdwLosidv] & 2)) {
            uint64_t address;
            uint32_t bytes;
            bool ioc;
            if (outEntry(0, address, bytes, ioc)) out.entryEnd = bytes / 8;
        }
    }
};

struct Rig {
    PlaybackHda m;
    SdwModel::Exec x{m};
    ControllerReport hda = SdwModel::controller();
    LinkProperties props = SdwModel::linkProperties();
    SoundWireLink link{m, m, x, hda, 0, props};
    Rt1320::Driver codec{link, m};
    // A class-1 SmartAmp ACPI table at its smallest: one vendor write Linux's
    // preset does not have (0xcd00), two MCU patch writes, the mailbox with the
    // table's 0x03. The driver takes the patch writes and nothing else from it.
    uint8_t ampBytes[20] = {0x00, 0xcd, 0, 0, 0xf5, 0x00, 0x70, 0x00, 0x10, 0x67, 0x01, 0x70, 0x00, 0x10, 0x80,
                            0xc0, 0xbf, 0xc2, 0x3f, 3};
    InitTable amp{ampBytes, 4};
    uint8_t micBytes[5] = {0xd6, 0xc5, 0, 0, 1};
    InitTable mic{micBytes, 1};
    std::vector<uint8_t> memory = std::vector<uint8_t>(4096 + kPcm4BufferBytes, 0xa5);
    Dsp dsp{m};
    Session session;

    Rig() {
        hda.capPP = 0x800;
        hda.capSPIB = 0x700;
        m.regs[Pp] = 1u << 29;
        m.dmaDevice = Base;
        m.dmaCpu = memory.data();
        m.dmaSize = uint32_t(memory.size());
        x.link = &link;
        link.addPeripheral(SdwModel::adr(0), Rt1320::clockStopProps(true));
        link.addPeripheral(SdwModel::adr(1), Rt1320::clockStopProps(true));
        m.part.classId = 1;
        m.part.chipVersion = Rt1320::kVersionVC;
        m.part.reset();
        codec.setInitTables(&amp, &amp);
        codec.enableRegisterDump();
        codec.setMicTables(&mic, &mic);
        link.setDriver(&codec);
        link.enableControllerInterrupts();
        assert(link.startup() == LinkStatus::Ok && link.waitForInitialization(5000000));
        assert(codec.amplifierReady());
        // SAPU 29 ProtectionStatus as the amplifier answered under Linux on the
        // device with the preset in and the speakers playing (kernel 7.4.0-rc3,
        // regmap read), one of the two values PlaybackStream unmutes under.
        m.part.regs[Rt1320::kSapuProtectionStatus] = 0x03;
        session.active = session.ipcUsable = true;
        session.route = Route;
    }

    PlaybackReport probe(const Pcm2Topology &topology) {
        const auto endpoints = selectPlaybackDma(m, hda, 0x80000);
        assert(endpoints.valid() && endpoints.playback && endpoints.hostTag() == 1 && endpoints.linkTag() == 1);
        PlaybackStream stream(link, codec, props, m, m, hda, endpoints);
        IpcTransport ipc(dsp, m, session);
        const bool stop = false;
        return stream.probeMuted({Base, memory.data(), 4096},
                                  {Base + 4096, memory.data() + 4096, kPcm4BufferBytes},
                                  topology, ipc, x, stop, stop);
    }

    PlaybackReport cue(PlaybackStream &stream, const Pcm2Topology &topology, CueCapture &capture) {
        IpcTransport ipc(dsp, m, session);
        const bool stop = false;
        return stream.probeCue({Base, memory.data(), 4096},
                               {Base + 4096, memory.data() + 4096, kPcm4BufferBytes},
                               topology, ipc, x, stop, stop, capture);
    }

    bool requested(uint32_t word) const {
        return std::find(dsp.requests.begin(), dsp.requests.end(), word) != dsp.requests.end();
    }

    void captureThenRelease() {
        const auto endpoints = selectMicDma(m, hda, 0x80000);
        MicStream stream(link, codec, props, m, m, hda, endpoints);
        assert(stream.prepare({Base, memory.data(), 4096},
                              {Base + 4096, memory.data() + 4096, kPcm4BufferBytes}) == MicStreamStatus::Ready);
        assert(stream.startHost() == MicStreamStatus::Ready && stream.startLink() == MicStreamStatus::Ready);
        stream.stopHost();
        stream.stopLink();
        assert(stream.release() && !m.dmaRunning && m.regs.at(Pp) == 1u << 29);
    }

    // Everything the codec was sent from its attach to the stream's unmute, against
    // the tests' own copy of Linux's list: the init (Rt1320::Driver::initAmplifier)
    // puts rt1320_vc_blind_write on the bus entry for entry, its PS0 phase between
    // the preset's own PS0 and PS3 requests included, the MCU patch ahead of
    // 0x3fc2bf83 and a KR0_INT_READY read ahead of the PS0 request. The SmartMic
    // table's writes follow the preset's PS3 request. No FU21 mute is cleared until
    // the preset is through and the amplifier is back at PS3. From firstStart, the
    // number of writes the part had seen before the first stream start, nothing
    // addresses the MCU parameter block, 0xd540 or the nine analog registers:
    // a start only powers PDE23 up, as rt1320_pde23_event does.
    void checkLinuxPresetThenUnmute(size_t firstStart) const {
        std::vector<LinuxVcPreset::Entry> expected;
        for (const auto &e : LinuxVcPreset::kEntries) {
            if (e.address == LinuxVcPreset::kPatchBefore)
                for (size_t k = 0; k < amp.count; ++k)
                    if (amp.address(k) >= 0x10007000 && amp.address(k) <= 0x10007fff)
                        expected.push_back({amp.address(k), amp.value(k)});
            expected.push_back(e);
        }
        for (size_t k = 0; k < mic.count; ++k) expected.push_back({mic.address(k), mic.value(k)});
        assert(expected.size() == LinuxVcPreset::kCount + 2 + mic.count);
        assert(firstStart <= m.part.writes.size());
        for (size_t i = firstStart; i < m.part.writes.size(); ++i) {
            const uint32_t address = m.part.writes[i].addr;
            for (const auto &e : Rt1320::kVcPs0Parameters) assert(address != e.address);
            for (const auto &e : Rt1320::kVcAnalogTail) assert(address != e.address);
        }
        size_t next = 0, ps0At = SIZE_MAX, ps3At = SIZE_MAX, unmuteAt = SIZE_MAX;
        for (size_t i = 0; i < m.part.writes.size(); ++i) {
            const auto &w = m.part.writes[i];
            if (w.addr == Rt1320::kFu21Mute1 || w.addr == Rt1320::kFu21Mute2) {
                if (!w.value && unmuteAt == SIZE_MAX) unmuteAt = i;
                continue;
            }
            const bool vendor = w.addr >= 0xc000 && !(w.addr & (1u << 30));
            if ((!vendor && w.addr != LinuxVcPreset::kPde23) || next == expected.size()) continue;
            assert(w.addr == expected[next].address && w.value == expected[next].value);
            if (w.addr == LinuxVcPreset::kPde23) (w.value == Rt1320::kPs0 ? ps0At : ps3At) = i;
            ++next;
        }
        assert(next == expected.size() && ps0At < ps3At && ps3At < firstStart && firstStart <= unmuteAt &&
               unmuteAt != SIZE_MAX);
        // rt1320_vc_preset's MCU-ready wait: KR0_INT_READY is read with nothing but
        // the request's page writes between the read and the PS0 request.
        bool waited = false;
        for (const size_t at : m.part.kr0Reads) {
            bool only = at <= ps0At;
            for (size_t i = at; only && i < ps0At; ++i) only = m.part.writes[i].addr < 0xc000;
            waited |= only;
        }
        assert(waited);
    }

    void checkQuiet(size_t first) const {
        for (size_t i = first; i < m.part.writes.size(); ++i) {
            const auto &w = m.part.writes[i];
            if (w.addr == Rt1320::kPde23Request) assert(w.value == Rt1320::kPs3);
            if (w.addr == Rt1320::kFu21Mute1 || w.addr == Rt1320::kFu21Mute2) assert(w.value == 1);
        }
        assert(!dsp.nonzeroHostGain && !m.out.running);
        assert(m.regs.at(Pp) == 1u << 29);
    }
};
}

int main(int argc, char **argv) {
    assert(stageFor(12) && (stageFor(12)->steps & kStepSofPlayback));
    assert((stageFor(12)->steps & kStepSofMic) && !(stageFor(12)->steps & (kStepSpeaker | kStepDevice)));
    assert(stageFor(13) && (stageFor(13)->steps & kStepSofCue) &&
           !(stageFor(13)->steps & (kStepSofPlayback | kStepSpeaker | kStepDevice)));
    assert(stageFor(15) && (stageFor(15)->steps & (kStepDevice | kStepSofHalOutput | kStepSofCue)) ==
                          (kStepDevice | kStepSofHalOutput | kStepSofCue));
    assert(!(stageFor(14)->steps & kStepSofHalOutput));
    std::vector<uint8_t> blob(kPcm2TopologyBytes);
    Pcm2Topology topology{blob.data(), blob.data(), blob.data()};
    if (argc == 2) {
        std::ifstream file(argv[1], std::ios::binary | std::ios::ate);
        assert(file && file.tellg() == kPcm2TopologyBytes);
        file.seekg(0);
        assert(file.read(reinterpret_cast<char *>(blob.data()), blob.size()));
        topology = parsePcm2Topology(blob.data(), blob.size());
        assert(topology.valid());
    }
    for (const bool wrongPosture : {false, true}) {
        struct Stop final : StopScheduler {
            void scheduleStop() override {}
        } stop;
        Rig r;
        PlaybackStream out(r.link, r.codec, r.props, r.m, r.m, r.hda, selectPlaybackDma(r.m, r.hda, 0x80000));
        IpcTransport ipc(r.dsp, r.m, r.session);
        const DmaRegion bdl{Base, r.memory.data(), 4096};
        const DmaRegion ring{Base + 4096, r.memory.data() + 4096, kPcm4BufferBytes};
        assert(out.primeMuted(Level::kFu21Floor, Continue, Continue));
        assert(out.startPlayback(bdl, ring, topology, ipc, nullptr, stop, 0, 0x2f, true));
        const size_t first = r.m.part.writes.size();
        bool injected = false;
        r.x.independent = [&] {
            if (r.m.part.reg(Rt1320::kPde23Actual) == Rt1320::kPs0) {
                if (wrongPosture) r.m.part.regs[Rt1320::kPpu21Posture] = 1;
                else r.m.nakReadAddress = Rt1320::kFu21Volume1;
                injected = true;
            }
        };
        assert(!out.setOutputMute(ipc, false) && injected);
        r.x.independent = {};
        r.m.nakReadAddress = UINT32_MAX;
        assert(out.stopPlayback(ipc) && out.report().ampQuiet);
        if (wrongPosture) assert(out.report().postureActive == 1);
        for (size_t i = first; i < r.m.part.writes.size(); ++i) {
            const auto &write = r.m.part.writes[i];
            if (write.addr == Rt1320::kFu21Mute1 || write.addr == Rt1320::kFu21Mute2) assert(write.value == 1);
        }
        assert(!r.dsp.nonzeroHostGain);
    }
    for (bool outputFirst : {false, true}) {
        struct Stop final : StopScheduler {
            unsigned faults = 0;
            void scheduleStop() override { ++faults; }
        } stop;
        Rig r;
        // The live base SOF session retains the shared PP enable bit. PCM
        // owners borrow only their direction's descriptor bits.
        constexpr uint32_t sessionPp = (1u << 29) | (1u << 30);
        r.m.regs[Pp] = sessionPp;
        const auto offset = uint32_t(r.memory.size());
        r.memory.resize(2 * offset);
        r.m.dmaCpu = r.memory.data();
        r.m.dmaSize = uint32_t(r.memory.size());
        IpcTransport ipc(r.dsp, r.m, r.session);
        PlaybackStream output(r.link, r.codec, r.props, r.m, r.m, r.hda, selectPlaybackDma(r.m, r.hda, 0x80000));
        MicStream mic(r.link, r.codec, r.props, r.m, r.m, r.hda, selectMicDma(r.m, r.hda, 0x80000));
        assert(r.codec.ps0Done());
        uint8_t controls[788] = {};
        auto startMic = [&] {
            assert(mic.startCapture({controls, controls, controls}, ipc,
                                    {Base + offset, r.memory.data() + offset, 4096},
                                    {Base + offset + 4096, r.memory.data() + offset + 4096, kPcm4BufferBytes},
                                    nullptr, stop, output.outputActive()) == MicStreamStatus::Ready);
            assert(mic.setCaptureVolume(0x17));
        };
        auto startOutput = [&] {
            assert(output.startPlayback({Base, r.memory.data(), 4096},
                                        {Base + 4096, r.memory.data() + 4096, kPcm4BufferBytes},
                                        topology, ipc, nullptr, stop, 0, 0x2f, true));
            assert(!output.outputActive() && r.m.part.reg(Rt1320::kPde23Actual) == Rt1320::kPs3);
            assert(output.setOutputMute(ipc, false));
        };
        const auto checkPort = [&](unsigned port, unsigned offset, unsigned horizontal) {
            const auto bank = r.m.masterBank;
            assert(r.m.part.reg(Sdw::dpn(port, Sdw::DPN_CHANNELEN, bank)) == 3);
            assert(r.m.part.reg(Sdw::dpn(port, Sdw::DPN_OFFSETCTRL1, bank)) == offset);
            assert(r.m.part.reg(Sdw::dpn(port, Sdw::DPN_HCTRL, bank)) == horizontal);
        };
        const auto checkDuplex = [&](bool micFirst) {
            const unsigned bank = r.m.masterBank;
            const unsigned micOffset = micFirst ? 1 : 49;
            const unsigned speakerOffset = micFirst ? 97 : 1;
            assert(r.link.busParams().bandwidth == 144 * 48000);
            checkPort(Rt1320::kMicPortA, micOffset, 0x13);
            checkPort(Rt1320::kMicPortB, micOffset + 48, 0x13);
            checkPort(Rt1320::kSpkPort, speakerOffset, 0x13);
            assert(r.m.regs.at(SdwModel::kCdns + Sdw::cdnsDpn(kPcm4Pdi, Sdw::CDNS_DPN_CH_EN, bank)) == 3);
            assert(r.m.regs.at(SdwModel::kCdns + Sdw::cdnsDpn(kPcm4Pdi, Sdw::CDNS_DPN_OFFSET_CTRL, bank)) ==
                   micOffset);
            assert(r.m.regs.at(SdwModel::kCdns + Sdw::cdnsDpn(kPcm2Pdi, Sdw::CDNS_DPN_OFFSET_CTRL, bank)) ==
                   speakerOffset);
        };
        if (outputFirst) {
            startOutput();
            startMic();
        } else {
            startMic();
            startOutput();
        }
        checkDuplex(!outputFirst);
        assert(output.outputActive() && mic.running());
        Completion timeout;
        r.x.wait(timeout, 30000);
        assert(mic.currentFrame() && output.currentFrame() && stop.faults == 0);
        if (outputFirst) {
            assert(output.stopPlayback(ipc) && mic.running() && r.m.dmaRunning);
            assert(r.m.regs.at(Pp) == (sessionPp | 1u));
            assert(r.link.busParams().bandwidth == 96 * 48000);
            checkPort(Rt1320::kMicPortA, 1, 0x23);
            checkPort(Rt1320::kMicPortB, 49, 0x23);
            startOutput();
            checkDuplex(true);
        } else {
            assert(mic.stopCapture(ipc) && output.running() && r.m.out.running);
            assert(r.m.regs.at(Pp) == (sessionPp | (1u << SdwModel::kIss)));
            assert(r.link.busParams().bandwidth == 48 * 48000);
            checkPort(Rt1320::kSpkPort, 1, 0x33);
            startMic();
            checkDuplex(false);
        }
        assert(mic.stopCapture(ipc) && output.stopPlayback(ipc));
        assert(r.link.busParams().bandwidth == 0);
        assert(r.m.regs.at(Pp) == sessionPp && r.m.part.reg(Rt1320::kPde23Actual) == Rt1320::kPs3);
    }
    {
        struct Hooks final : WrapHook, StopScheduler {
            unsigned wraps = 0, faults = 0;
            void wrapped() override { ++wraps; }
            void scheduleStop() override { ++faults; }
        } hooks;
        Rig r;
        PlaybackStream output(r.link, r.codec, r.props, r.m, r.m, r.hda, selectPlaybackDma(r.m, r.hda, 0x80000));
        IpcTransport ipc(r.dsp, r.m, r.session);
        const DmaRegion bdl{Base, r.memory.data(), 4096};
        const DmaRegion ring{Base + 4096, r.memory.data() + 4096, kPcm4BufferBytes};
        constexpr uint32_t frames = kPcm4BufferBytes / kCueFrameBytes;
        const size_t firstStart = r.m.part.writes.size();
        assert(r.codec.ps0Done());   // the init's
        assert(!output.startPlayback(bdl, ring, topology, ipc, &hooks, hooks, 2, Level::kFu21Floor + 1, false));
        assert(output.startPlayback(bdl, ring, topology, ipc, &hooks, hooks, 2, 0, true));
        assert(std::strcmp(output.report().primeStatus, "already-primed") == 0);
        assert(r.m.part.reg(Rt1320::kPde23Actual) == Rt1320::kPs3);
        assert(output.running() && r.m.out.running && !r.dsp.nonzeroHostGain && output.report().capVerified);
        const int32_t mutedBlock[]{INT32_MIN, 7, 0, 0};
        output.writeOutput(mutedBlock, 10, 2);
        const auto mutedMeter = output.outputMeterReading();
        assert(mutedMeter.frames == 2 && mutedMeter.nonzero == 1 && mutedMeter.peak[0] == 0x80000000u &&
               mutedMeter.activeNonzero == 0 && !output.takeFirstActiveOutputReading());
        assert(!output.setOutputLevel(ipc, Level::kFu21Floor + 1) && output.setOutputLevel(ipc, 1));
        assert(output.setOutputMute(ipc, false) && r.dsp.nonzeroHostGain);
        assert(r.dsp.hostReadMutedAfterRun && output.report().hostGainVerified && output.outputActive());
        r.checkLinuxPresetThenUnmute(firstStart);
        const auto volumeWrites = r.m.part.writes.size();
        const auto volumeRequests = r.dsp.requests.size();
        assert(output.setOutputLevel(ipc, 8));
        assert(output.report().hostGain[0] == 0x0469aa00 && output.report().hostGain[1] == 0x0469aa00);
        assert(output.report().fu21Volume[0] == 0xe200 && output.report().fu21Volume[1] == 0xe200);
        assert(r.dsp.requests.size() == volumeRequests + 2);
        assert(r.m.part.writes.size() == volumeWrites && output.outputActive());
        const int32_t block[]{100, 200, -300, 400};
        output.writeOutput(block, frames - 1, 2);
        const auto activeMeter = output.outputMeterReading();
        assert(activeMeter.frames == 4 && activeMeter.nonzero == 3 && activeMeter.activeNonzero == 2);
        assert(activeMeter.peak[0] == 0x80000000u && activeMeter.peak[1] == 400);
        assert(activeMeter.activePeak[0] == 300 && activeMeter.activePeak[1] == 400);
        assert(output.takeFirstActiveOutputReading() && !output.takeFirstActiveOutputReading());
        assert(output.report().pdeDuring == Rt1320::kPs0 &&
               output.report().muteActive[0] == 0 && output.report().muteActive[1] == 0);
        const auto *samples = reinterpret_cast<const int32_t *>(ring.cpu);
        assert(samples[2 * frames - 2] == 100 && samples[2 * frames - 1] == 200);
        assert(samples[0] == -300 && samples[1] == 400);
        output.eraseOutput(frames - 1, 2);
        assert(!samples[2 * frames - 2] && !samples[2 * frames - 1] && !samples[0] && !samples[1]);
        Completion elapsed;
        r.x.wait(elapsed, 700000);
        assert(hooks.wraps == 1 && hooks.faults == 0 && output.currentFrame() < frames);
        // The first protection poll of every start runs while PDE23 is PS0 and FU21
        // is unmuted. It replaces the passive codec readout so a report cannot carry
        // values from an earlier Core Audio stream; the poll itself writes nothing.
        assert(!r.codec.amp().analogWhilePlaying.attempted && !output.takeFirstProtectionPoll());
        Completion untilPoll;
        r.x.wait(untilPoll, Spk::kProtectionPollUs - 700000);
        const size_t writesBeforePoll = r.m.part.writes.size();
        output.servicePlayback();
        const Rt1320::AnalogReadout playing = r.codec.amp().analogWhilePlaying;
        assert(hooks.faults == 0 && output.report().sapu.valid && output.report().sapuPolls == 1 &&
               output.report().sapuModeSeen == output.report().sapu.mode &&
               output.report().sapuStatusSeen == output.report().sapu.status &&
               output.takeFirstProtectionPoll() && !output.takeFirstProtectionPoll() &&
               playing.attempted && !playing.failures);
        assert(r.m.part.reg(Rt1320::kPde23Actual) == Rt1320::kPs0 && !r.m.part.reg(Rt1320::kFu21Mute1));
        for (size_t i = 0; i < Rt1320::kAnalogReadoutCount; ++i) {
            const uint32_t address = Rt1320::analogReadoutEntry(i).address;
            assert(playing.result[i] == Xfer::Ok && playing.value[i] == r.m.part.reg(address));
        }
        assert(playing.value[0] == 0xfc && playing.value[9] == 0x01 && playing.value[11] == 0x73);   // 0xc01b, 0xe801, 0xc900
        for (size_t i = writesBeforePoll; i < r.m.part.writes.size(); ++i) assert(r.m.part.writes[i].addr < 0xc000);
        // The stream's register dump starts with that poll and takes
        // kDumpChunk reads on each later run of the service that has no poll to
        // make, with no write, until every address of kDumpRanges is read.
        assert(r.codec.playingDump().started && r.codec.playingDump().next == 0);
        const unsigned readsBeforeDump = r.m.part.reads;
        output.servicePlayback();
        assert(r.codec.playingDump().next == Rt1320::kDumpChunk && r.m.part.reads - readsBeforeDump == Rt1320::kDumpChunk);
        size_t dumpRuns = 1;
        for (; r.codec.playingDump().pending(); ++dumpRuns) output.servicePlayback();
        const Rt1320::RegisterDump &dump = r.codec.playingDump();
        assert(hooks.faults == 0 && dump.complete() && !dump.failures &&
               dumpRuns >= (Rt1320::kDumpCount + Rt1320::kDumpChunk - 1) / Rt1320::kDumpChunk);
        for (size_t i = 0; i < Rt1320::kDumpCount; ++i)
            assert(dump.answered[i] && dump.value[i] == r.m.part.reg(Rt1320::dumpAddress(i)));
        for (size_t i = writesBeforePoll; i < r.m.part.writes.size(); ++i) assert(r.m.part.writes[i].addr < 0xc000);
        assert(r.m.part.reg(Rt1320::kPde23Actual) == Rt1320::kPs0 && !r.m.part.reg(Rt1320::kFu21Mute1));
        Completion nextPoll;
        r.x.wait(nextPoll, Spk::kProtectionPollUs);
        const unsigned commandsBeforePoll = r.link.counters().commands;
        output.servicePlayback();
        assert(hooks.faults == 0 && output.report().sapuPolls == 2 &&
               r.link.counters().commands - commandsBeforePoll == 2 * 3);   // SAPU 29 alone
        assert(output.setOutputMute(ipc, true) && r.m.out.running);
        assert(output.stopPlayback(ipc) && output.report().ampQuiet && !r.m.out.running);
        assert(output.outputMeterReading().activeNonzero == 2);
        const size_t secondStart = r.m.part.writes.size();
        assert(output.startPlayback(bdl, ring, topology, ipc, &hooks, hooks, 2, 0, false));
        assert(std::strcmp(output.report().primeStatus, "already-primed") == 0 && output.report().sapuPolls == 0);
        for (size_t i = secondStart; i < r.m.part.writes.size(); ++i) {
            const uint32_t address = r.m.part.writes[i].addr;
            assert(!((address >= 0x1000db00 && address <= 0x1000db23) || address == 0xd540));
        }
        r.m.part.regs[0xc900] = 0x70;
        Completion secondPoll;
        r.x.wait(secondPoll, Spk::kProtectionPollUs);
        output.servicePlayback();
        assert(output.report().sapuPolls == 1 && output.takeFirstProtectionPoll() &&
               !output.takeFirstProtectionPoll() && r.codec.amp().analogWhilePlaying.value[11] == 0x70);
        r.m.clock += Spk::kIrqLostUs;
        output.servicePlayback();
        output.servicePlayback();
        assert(hooks.faults == 1);
        assert(output.stopPlayback(ipc) && output.report().ampQuiet && output.report().dmaReleased);
        assert(!output.startPlayback(bdl, ring, topology, ipc, &hooks, hooks, 2, 0, false));
    }
    {
        struct Stop final : StopScheduler {
            unsigned calls = 0;
            void scheduleStop() override { ++calls; }
        } stop;
        Rig r;
        PlaybackStream output(r.link, r.codec, r.props, r.m, r.m, r.hda, selectPlaybackDma(r.m, r.hda, 0x80000));
        IpcTransport ipc(r.dsp, r.m, r.session);
        const DmaRegion bdl{Base, r.memory.data(), 4096};
        const DmaRegion ring{Base + 4096, r.memory.data() + 4096, kPcm4BufferBytes};
        assert(output.startPlayback(bdl, ring, topology, ipc, nullptr, stop, 2, 0, false));
        r.dsp.wrongHostGain = true;
        assert(!output.setOutputLevel(ipc, 2) && stop.calls == 1);
        assert(r.m.part.regs.at(Rt1320::kFu21Mute1) == 1 && r.m.part.regs.at(Rt1320::kFu21Mute2) == 1);
        assert(r.m.part.regs.at(Rt1320::kPde23Actual) == Rt1320::kPs3);
        assert(output.stopPlayback(ipc) && output.report().ampQuiet);
    }
    // PlaybackStream::startPlayback against each answer Rt1320::protectionPlayable
    // refuses at the read prepareCueAmp takes at PS0, muted: ProtectionStatus
    // 0x00 and 0x01 (bit 1 clear), 0x04 (a bit above bit 1), and a NAKed read. The
    // start fails, no FU21 mute write of 0 reaches the bus, the raw value or the
    // failed transfer stays in the report, and the amplifier ends muted at PS3.
    for (const int refused : {0x00, 0x01, 0x04, -1}) {
        struct Stop final : StopScheduler {
            void scheduleStop() override {}
        } stop;
        Rig r;
        if (refused < 0) r.m.nakReadAddress = Rt1320::kSapuProtectionStatus;
        else r.m.part.regs[Rt1320::kSapuProtectionStatus] = static_cast<uint8_t>(refused);
        PlaybackStream output(r.link, r.codec, r.props, r.m, r.m, r.hda, selectPlaybackDma(r.m, r.hda, 0x80000));
        IpcTransport ipc(r.dsp, r.m, r.session);
        const DmaRegion bdl{Base, r.memory.data(), 4096};
        const DmaRegion ring{Base + 4096, r.memory.data() + 4096, kPcm4BufferBytes};
        assert(!output.startPlayback(bdl, ring, topology, ipc, nullptr, stop, 2, 0, false));
        assert(!output.running() && !output.outputActive() && !r.m.out.running && !r.dsp.nonzeroHostGain);
        assert(std::strcmp(output.report().status, "amp-activate") == 0);
        if (refused < 0)
            assert(!output.report().sapu.valid && output.report().sapu.result == Xfer::Nak &&
                   output.report().sapu.failedAddress == Rt1320::kSapuProtectionStatus);
        else assert(output.report().sapu.valid && output.report().sapu.status == refused);
        assert(output.report().sapuPolls == 0);
        assert(output.report().pdeDuring == Rt1320::kPs0);   // the read was taken at PS0
        for (const auto &write : r.m.part.writes)
            if (write.addr == Rt1320::kFu21Mute1 || write.addr == Rt1320::kFu21Mute2) assert(write.value == 1);
        assert(r.m.part.reg(Rt1320::kFu21Mute1) == 1 && r.m.part.reg(Rt1320::kFu21Mute2) == 1);
        assert(r.m.part.reg(Rt1320::kPde23Actual) == Rt1320::kPs3 && output.report().ampQuiet);
    }
    // The same start with ProtectionStatus 0x02, the value the amplifier answers
    // on the device, unmutes and plays, and a poll that reads 0x02 again keeps
    // the stream running.
    {
        struct Stop final : StopScheduler {
            unsigned calls = 0;
            void scheduleStop() override { ++calls; }
        } stop;
        Rig r;
        r.m.part.regs[Rt1320::kSapuProtectionStatus] = Rt1320::kSapuStatusPlayableBit0Clear;
        PlaybackStream output(r.link, r.codec, r.props, r.m, r.m, r.hda, selectPlaybackDma(r.m, r.hda, 0x80000));
        IpcTransport ipc(r.dsp, r.m, r.session);
        const DmaRegion bdl{Base, r.memory.data(), 4096};
        const DmaRegion ring{Base + 4096, r.memory.data() + 4096, kPcm4BufferBytes};
        assert(output.startPlayback(bdl, ring, topology, ipc, nullptr, stop, 2, 0, false));
        assert(output.running() && output.outputActive() && output.report().sapu.valid &&
               output.report().sapu.status == 0x02);
        assert(!r.m.part.reg(Rt1320::kFu21Mute1) && !r.m.part.reg(Rt1320::kFu21Mute2));
        Completion poll;
        r.x.wait(poll, Spk::kProtectionPollUs);
        output.servicePlayback();
        assert(stop.calls == 0 && !output.faulted() && output.running() && output.report().sapuPolls == 1 &&
               output.report().sapuStatusSeen == 0x02);
        assert(!r.m.part.reg(Rt1320::kFu21Mute1) && !r.m.part.reg(Rt1320::kFu21Mute2));
        assert(output.stopPlayback(ipc) && output.report().ampQuiet && !r.m.out.running);
    }
    // The start with ProtectionStatus 0x03 unmutes and plays. The amplifier then
    // answers 0x01 at one of servicePlayback's once-a-second polls: the poll
    // schedules the stop, the stop mutes FU21 and returns PDE23 to PS3, and the
    // report carries the raw 0x01 although the ORed StatusSeen still reads 0x03.
    {
        struct Stop final : StopScheduler {
            unsigned calls = 0;
            void scheduleStop() override { ++calls; }
        } stop;
        Rig r;
        PlaybackStream output(r.link, r.codec, r.props, r.m, r.m, r.hda, selectPlaybackDma(r.m, r.hda, 0x80000));
        IpcTransport ipc(r.dsp, r.m, r.session);
        const DmaRegion bdl{Base, r.memory.data(), 4096};
        const DmaRegion ring{Base + 4096, r.memory.data() + 4096, kPcm4BufferBytes};
        assert(output.startPlayback(bdl, ring, topology, ipc, nullptr, stop, 2, 0, false));
        assert(output.running() && output.outputActive() && output.report().sapu.status == Rt1320::kSapuStatusPlayable);
        assert(!r.m.part.reg(Rt1320::kFu21Mute1) && !r.m.part.reg(Rt1320::kFu21Mute2));
        Completion firstPoll;
        r.x.wait(firstPoll, Spk::kProtectionPollUs);
        output.servicePlayback();
        assert(stop.calls == 0 && !output.faulted() && output.report().sapuPolls == 1 &&
               output.report().sapuStatusSeen == 0x03);
        r.m.part.regs[Rt1320::kSapuProtectionStatus] = 0x01;
        Completion secondPoll;
        r.x.wait(secondPoll, Spk::kProtectionPollUs);
        output.servicePlayback();
        assert(stop.calls == 1 && output.faulted() && output.report().sapuPolls == 2);
        assert(output.report().sapu.valid && output.report().sapu.status == 0x01 &&
               output.report().sapuStatusSeen == 0x03);
        assert(output.stopPlayback(ipc) && output.report().ampQuiet && !r.m.out.running);
        assert(r.m.part.reg(Rt1320::kFu21Mute1) == 1 && r.m.part.reg(Rt1320::kFu21Mute2) == 1);
        assert(r.m.part.reg(Rt1320::kPde23Actual) == Rt1320::kPs3 && output.report().sapu.status == 0x01);
    }
    {
        struct Stop final : StopScheduler {
            unsigned calls = 0;
            void scheduleStop() override { ++calls; }
        } stop;
        Rig r;
        PlaybackStream output(r.link, r.codec, r.props, r.m, r.m, r.hda, selectPlaybackDma(r.m, r.hda, 0x80000));
        IpcTransport ipc(r.dsp, r.m, r.session);
        const DmaRegion bdl{Base, r.memory.data(), 4096};
        const DmaRegion ring{Base + 4096, r.memory.data() + 4096, kPcm4BufferBytes};
        assert(output.startPlayback(bdl, ring, topology, ipc, nullptr, stop, 0, Level::kFu21Floor, false));
        const int32_t block[]{256, -256};
        output.writeOutput(block, 0, 1);
        r.m.clock += Spk::kHangUs + 1;
        assert(output.playbackHangActive() && output.checkPlaybackHang() && output.faulted());
        output.writeOutput(block, 0, 1);
        assert(std::all_of(ring.cpu, ring.cpu + ring.size, [](uint8_t value) { return value == 0; }));
        assert(r.m.out.running);
        r.m.clock += Spk::kHangCheckUs;
        assert(!output.checkPlaybackHang() && !output.playbackHangActive() && !r.m.out.running);
        output.servicePlayback();
        assert(stop.calls == 1 && output.stopPlayback(ipc) && output.report().ampQuiet);
    }
    for (const bool failStart : {false, true}) {
        struct Stop final : StopScheduler {
            unsigned calls = 0;
            void scheduleStop() override { ++calls; }
        } stop;
        Rig r;
        PlaybackStream output(r.link, r.codec, r.props, r.m, r.m, r.hda, selectPlaybackDma(r.m, r.hda, 0x80000));
        IpcTransport ipc(r.dsp, r.m, r.session);
        const DmaRegion bdl{Base, r.memory.data(), 4096};
        const DmaRegion ring{Base + 4096, r.memory.data() + 4096, kPcm4BufferBytes};
        if (!failStart) assert(output.startPlayback(bdl, ring, topology, ipc, nullptr, stop, 0, Level::kFu21Floor, true));
        r.dsp.wrongHostGain = true;
        const size_t firstWrite = r.m.part.writes.size();
        if (failStart) {
            assert(!output.startPlayback(bdl, ring, topology, ipc, nullptr, stop, 0, Level::kFu21Floor, false));
            assert(!stop.calls && !r.m.out.running);
        } else {
            assert(!output.setOutputMute(ipc, false) && stop.calls == 1);
        }
        assert(r.dsp.hostReadMutedAfterRun && !output.report().hostGainVerified && !output.outputActive());
        for (size_t i = firstWrite; i < r.m.part.writes.size(); ++i) {
            const auto &write = r.m.part.writes[i];
            if (write.addr == Rt1320::kFu21Mute1 || write.addr == Rt1320::kFu21Mute2) assert(write.value == 1);
        }
        assert(output.stopPlayback(ipc) && output.faulted() && output.report().ampQuiet);
        r.dsp.wrongHostGain = false;
        const size_t requestsAfterFault = r.dsp.requests.size();
        assert(!output.startPlayback(bdl, ring, topology, ipc, nullptr, stop, 0, Level::kFu21Floor, false));
        assert(r.dsp.requests.size() == requestsAfterFault);
    }
    for (const unsigned calibratedLevel : {0u, kLegacyProductionTarget, Level::kZeroDb}) {
        struct Stop final : StopScheduler {
            void scheduleStop() override { assert(false); }
        } stop;
        Rig r;
        PlaybackStream output(r.link, r.codec, r.props, r.m, r.m, r.hda, selectPlaybackDma(r.m, r.hda, 0x80000));
        IpcTransport ipc(r.dsp, r.m, r.session);
        const DmaRegion bdl{Base, r.memory.data(), 4096};
        const DmaRegion ring{Base + 4096, r.memory.data() + 4096, kPcm4BufferBytes};
        const bool unity = calibratedLevel == Level::kZeroDb;
        // The unity case is the driver's start in every build: the controls as
        // Sof::OutputControls constructs them, nothing raised, and the streams the
        // HAL then opens through PlaybackStream::startPlayback. They carry Linux's
        // values: FU21 0x0000 on both channels (rt1320_mbq_defaults), unity after
        // the DRC. The other cases start from the reset a fault leaves.
        OutputControls controls;
        assert(controls.level() == Level::kZeroDb && controls.ceiling() == Level::kFu21Top &&
               controls.volume() == Level::kFu21Top);
        if (!unity) controls.setCalibrationLevel(0);
        const auto mute = [&](bool muted, unsigned) { return output.setOutputMute(ipc, muted); };
        const auto level = [&](unsigned step) { return output.setOutputLevel(ipc, step); };
        const unsigned volume = unity ? controls.volume() : calibratedLevel ? 23 : 33;
        const uint32_t target = unity ? 0x7fffffff : calibratedLevel ? 0x05b7b100 : 0x040c3700;
        const uint16_t fu21 = Rt1320::fu21Value(Sof::fu21Ceiling(calibratedLevel));
        const size_t writesInitially = r.m.part.writes.size();
        assert(controls.setVolume(volume, false, false, level));
        assert(controls.setMute(false, false, false, mute));
        assert(r.m.part.writes.size() == writesInitially && r.dsp.requests.empty());
        assert(r.m.part.reg(Rt1320::kPde23Actual) == Rt1320::kPs3 && !r.m.out.running);
        if (calibratedLevel && !unity) {
            assert(controls.level() == 0 && ceilingRaiseMatch(controls.level(), ceilingRaiseRequest(0, calibratedLevel)) ==
                   CeilingRaiseMatch::Apply);
            assert(output.startPlayback(bdl, ring, topology, ipc, nullptr, stop,
                                        calibratedLevel, controls.volume(), true));
            assert(!output.outputActive() && !r.dsp.nonzeroHostGain);
            assert(output.report().capVerified && output.report().capRead[0] == target &&
                   output.report().capRead[1] == target);
            assert(output.stopPlayback(ipc) && output.report().ampQuiet);
            controls.setCalibrationLevel(calibratedLevel);
        }
        const auto start = [&] {
            return output.startPlayback(bdl, ring, topology, ipc, nullptr, stop, controls.level(),
                                        controls.volume(), controls.requestedMute());
        };
        for (unsigned reopen = 0; reopen < 2; ++reopen) {
            assert(start());
            assert(output.outputActive() && r.dsp.hostReadMutedAfterRun);
            const auto &report = output.report();
            assert(report.capVerified && report.capRead[0] == target && report.capRead[1] == target);
            assert(report.fu21Volume[0] == fu21 && report.fu21Volume[1] == fu21);
            if (unity)   // the slider's top at the start: no attenuation anywhere
                assert(fu21 == 0x0000 && report.hostGainVerified && report.hostGain[0] == 0x7fffffff &&
                       report.hostGain[1] == 0x7fffffff);
            assert(output.stopPlayback(ipc) && output.report().ampQuiet && !output.outputActive());
            assert(r.m.part.reg(Rt1320::kPde23Actual) == Rt1320::kPs3);
            assert(r.m.part.reg(Rt1320::kFu21Mute1) == 1 && r.m.part.reg(Rt1320::kFu21Mute2) == 1);
            assert(controls.level() == calibratedLevel && controls.volume() == volume);
        }
        if (calibratedLevel) {
            r.dsp.wrongGain = true;
            assert(!start() && output.faulted() && output.report().ampQuiet);
            assert(output.faultReason() == StopReason::StartFailed && !output.outputActive());
            r.dsp.wrongGain = false;
            const size_t requestsAfterFault = r.dsp.requests.size();
            assert(!start() && r.dsp.requests.size() == requestsAfterFault);
        }
    }
    {
        struct Stop final : StopScheduler {
            unsigned calls = 0;
            void scheduleStop() override { ++calls; }
        } stop;
        Rig r;
        PlaybackStream output(r.link, r.codec, r.props, r.m, r.m, r.hda, selectPlaybackDma(r.m, r.hda, 0x80000));
        IpcTransport ipc(r.dsp, r.m, r.session);
        const DmaRegion bdl{Base, r.memory.data(), 4096};
        const DmaRegion ring{Base + 4096, r.memory.data() + 4096, kPcm4BufferBytes};
        assert(output.startPlayback(bdl, ring, topology, ipc, nullptr, stop, 0, 47, true));
        assert(!output.calibrate(ipc, 5, 47) && !output.calibrate(ipc, 4, 48));
        assert(output.calibrate(ipc, 4, 47));
        assert(output.report().capVerified && output.report().capRead[0] == 0x5b7b100 &&
               output.report().capRead[1] == output.report().capRead[0]);
        assert(output.report().fu21Volume[0] == 0xe200 && output.report().fu21Volume[1] == 0xe200);
        assert(r.m.part.reg(Rt1320::kPde23Actual) == Rt1320::kPs3 && !output.outputActive());
        assert(output.calibrate(ipc, 8, 47));
        assert(output.report().capVerified && output.report().capRead[0] == 0x8138500 &&
               output.report().capRead[1] == 0x8138500);
        assert(output.report().fu21Volume[0] == 0xe200 && output.report().fu21Volume[1] == 0xe200);
        assert(output.setOutputMute(ipc, false) && !output.calibrate(ipc, 12, 47));
        assert(output.calibrate(ipc, 0, 47) && output.outputActive());
        assert(output.report().capVerified && output.report().capRead[0] == 0x040c3700);
        assert(output.setOutputMute(ipc, true));
        r.dsp.wrongGain = true;
        assert(!output.calibrate(ipc, 4, 47) && output.faulted() && stop.calls == 1);
        assert(output.stopPlayback(ipc) && output.report().ampQuiet);
    }
    {
        struct Stop final : StopScheduler {
            void scheduleStop() override { assert(false); }
        } stop;
        Rig r;
        PlaybackStream output(r.link, r.codec, r.props, r.m, r.m, r.hda, selectPlaybackDma(r.m, r.hda, 0x80000));
        IpcTransport ipc(r.dsp, r.m, r.session);
        const DmaRegion bdl{Base, r.memory.data(), 4096};
        const DmaRegion ring{Base + 4096, r.memory.data() + 4096, kPcm4BufferBytes};
        assert(output.startPlayback(bdl, ring, topology, ipc, nullptr, stop, 40, 47, true));
        assert(output.calibrate(ipc, 44, 51));
        assert(output.report().fu21Volume[0] == 0xe500 && output.report().fu21Volume[1] == 0xe500);
        assert(output.report().capRead[0] == 0x7fffffff && output.report().capRead[1] == 0x7fffffff);
        assert(output.setOutputMute(ipc, false));
        assert(output.calibrate(ipc, 40, 47) && output.outputActive());
        assert(output.report().fu21Volume[0] == 0xe200 && output.report().fu21Volume[1] == 0xe200);
        assert(!output.setOutputLevel(ipc, 48));
        assert(output.stopPlayback(ipc) && output.report().ampQuiet);
    }
    for (const unsigned scenario : {0u, 1u, 2u}) {
        const bool loseCapture = scenario == 1, provideBins = scenario != 2;
        class Capture final : public CueCapture {
            unsigned windows_ = 0;
            MicStream &mic_;
            const bool lose_, provideBins_;
        public:
            Capture(MicStream &mic, bool lose, bool provideBins)
                : mic_(mic), lose_(lose), provideBins_(provideBins) {}
            bool healthy() override { return !mic_.faulted() && !(lose_ && windows_ > 1); }
            CueSpectrum spectrum() override {
                constexpr uint32_t frames = kPcm4BufferBytes / kCueFrameBytes;
                std::vector<uint8_t> ring(kPcm4BufferBytes);
                if (windows_++) fillCue(ring.data(), frames, 0, frames);
                return cueSpectrum(ring.data(), frames, 256);
            }
            void readBins(CueBins *windows, unsigned count, unsigned frames) override {
                if (!provideBins_) return;
                constexpr uint32_t ringFrames = kPcm4BufferBytes / kCueFrameBytes;
                std::vector<uint8_t> ring(kPcm4BufferBytes);
                if (count == 1) fillCue(ring.data(), ringFrames, 0, ringFrames);
                for (unsigned i = 0; i < count; ++i)
                    windows[i] = cueBins(ring.data(), ringFrames, 256, frames, (count - 1 - i) * frames);
            }
        };
        Rig r;
        const auto offset = uint32_t(r.memory.size());
        r.memory.resize(2 * offset);
        r.m.dmaCpu = r.memory.data();
        r.m.dmaSize = uint32_t(r.memory.size());
        PlaybackStream playback(r.link, r.codec, r.props, r.m, r.m, r.hda, selectPlaybackDma(r.m, r.hda, 0x80000));
        // The check before the cue puts nothing on the bus: the init wrote the PS0 phase.
        const size_t primeStart = r.m.part.writes.size();
        const unsigned primeCommands = r.link.counters().commands;
        assert(playback.primeMuted(Level::kFu21Floor, Continue, Continue));
        assert(r.dsp.requests.empty() && !r.m.out.running && !r.m.dmaRunning);
        assert(r.m.part.writes.size() == primeStart && r.link.counters().commands == primeCommands);
        assert(r.m.part.reg(Rt1320::kPde23Actual) == Rt1320::kPs3);
        r.m.part.regs[Rt1320::kPpu21Posture] = 1;
        const auto endpoints = selectMicDma(r.m, r.hda, 0x80000);
        MicStream mic(r.link, r.codec, r.props, r.m, r.m, r.hda, endpoints);
        assert(mic.prepare({Base + offset, r.memory.data() + offset, 4096},
                           {Base + offset + 4096, r.memory.data() + offset + 4096, kPcm4BufferBytes}) ==
                           MicStreamStatus::Ready);
        assert(mic.startHost() == MicStreamStatus::Ready && mic.startLink() == MicStreamStatus::Ready);
        Capture capture(mic, loseCapture, provideBins);
        const auto report = r.cue(playback, topology, capture);
        const char *expected = loseCapture ? "interrupted" : "tone-detected";
        if (std::strcmp(report.status, expected) != 0)
            std::fprintf(stderr, "cue: %s\n", report.status);
        assert(std::strcmp(report.status, expected) == 0);
        assert(report.toneDetected == !loseCapture && report.tone.amplitude[0] && report.tone.amplitude[1]);
        assert(report.pdeDuring == Rt1320::kPs0 && report.pdeAfter == Rt1320::kPs3);
        assert(report.posturePrepared == Rt1320::kPpu21Stereo && report.postureActive == Rt1320::kPpu21Stereo);
        assert(report.hostGainVerified && r.dsp.hostReadMutedAfterRun);
        // PlaybackStream::probeCue plays at kCueLevel, 60 dB under the level the
        // output controls start at: -30 dB after the DRC, FU21 at -30 dB.
        assert(report.capVerified && report.capRead[0] == 0x040c3700 && report.capRead[1] == 0x040c3700);
        assert(report.fu21Volume[0] == 0xe200 && report.fu21Volume[1] == 0xe200);
        assert(std::strcmp(report.primeStatus, "already-primed") == 0);
        assert(report.ampQuiet && report.graphReleased && report.dmaReleased && report.hostStopped && report.linkStopped);
        assert(r.dsp.capReadBeforeHost && r.dsp.nonzeroHostGain);
        if (!loseCapture) {
            assert(report.bytes >= Spk::kToneFrames * kCueFrameBytes);
            if (provideBins) {
                assert(report.mutedBins[0].frames == kCueBaselineBinFrames &&
                       report.mutedBins[1].frames == kCueBaselineBinFrames);
                assert(report.mutedBins[0].olderFrames == kCueBaselineBinFrames &&
                       report.mutedBins[1].olderFrames == 0);
                for (unsigned i = 0; i < kCueToneWindows; ++i) {
                    const auto &bin = report.toneBins[i];
                    const unsigned due = 250000 + 500000 * i;
                    assert(bin.frames == kCueWindowFrames && bin.elapsedUs >= due && bin.elapsedUs < due + 100000);
                    assert(bin.amplitude[0][1] && bin.amplitude[1][1]);
                }
            } else {
                for (const auto &bin : report.mutedBins) assert(!bin.frames);
                for (const auto &bin : report.toneBins) assert(!bin.frames);
            }
            assert(std::all_of(r.memory.begin() + 4096, r.memory.begin() + offset, [](uint8_t byte) { return byte == 0; }));
        }
        assert(r.m.dmaRunning && mic.counters().completes);
        mic.stopHost();
        mic.stopLink();
        assert(mic.release() && !r.m.dmaRunning);
    }
    {
        Rig r;
        r.captureThenRelease();
        const size_t first = r.m.part.writes.size();
        const auto report = r.probe(topology);
        if (std::strcmp(report.status, "muted-ran") != 0)
            std::fprintf(stderr, "%s xfer=%u dma=%u IPC=%u failed-step=%u cap=%#x read=%#x/%#x volume=%#x/%#x pos=%u\n",
                         report.status, unsigned(report.transfer), unsigned(report.dma), unsigned(report.ipcFailure),
                         unsigned(report.ipcFailedStep), report.cap, report.capRead[0], report.capRead[1],
                         report.fu21Volume[0], report.fu21Volume[1], report.position);
        assert(std::strcmp(report.status, "muted-ran") == 0);
        assert(report.capVerified && report.capRead[0] == report.cap && report.capRead[1] == report.cap);
        assert(report.fu21Volume[0] == 0xe200 && report.fu21Volume[1] == 0xe200);
        assert(report.durationUs == 200000 && report.bytes == 76800 && report.fifo == 0 && report.descriptor == 0);
        assert(report.mapping == 0x110 && report.mappingAfter == 0);
        assert(report.losidv == 2 && report.losidvAfter == 0);
        assert(report.ampQuiet && report.hostStopped && report.linkStopped && report.busReleased &&
               report.dmaReleased && report.graphReleased);
        assert(r.dsp.linkBeforeHost && r.dsp.capReadBeforeHost);
        assert(r.requested(0x13000004) && r.requested(0x12000000) && r.requested(0x12010000));
        assert(std::all_of(r.memory.begin() + 4096, r.memory.end(), [](uint8_t byte) { return byte == 0; }));
        r.checkQuiet(first);
    }
    {
        Rig r;
        const size_t first = r.m.part.writes.size();
        r.dsp.wrongGain = true;
        const auto report = r.probe(topology);
        assert(std::strcmp(report.status, "ceiling-readback") == 0 && !report.capVerified);
        assert(!r.requested(0x13000004) && report.graphReleased && report.dmaReleased && report.ampQuiet);
        r.checkQuiet(first);
    }
    {
        Rig r;
        r.dsp.reject = 0x1101000e;
        const auto report = r.probe(topology);
        assert(std::strcmp(report.status, "graph-setup") == 0 && report.ipcFailure == IpcStatus::FirmwareError);
        assert(r.requested(0x12000000) && !r.requested(0x12010000));
        assert(report.ampQuiet && report.busReleased && report.dmaReleased && report.graphReleased);
    }
    {
        Rig r;
        r.dsp.drop = 0x11000007;
        const auto report = r.probe(topology);
        assert(report.ipcFailure == IpcStatus::Timeout && !report.graphReleased && !r.session.ipcUsable);
        assert(report.ampQuiet && report.busReleased && report.dmaReleased && !r.m.out.running);
    }
    {
        Rig r;
        r.m.nakAddress = Rt1320::kCs21Rate;
        const auto report = r.probe(topology);
        assert(std::strcmp(report.status, "codec-rate") == 0 && report.ampQuiet && report.dmaReleased);
        assert(r.dsp.requests.empty() && !r.m.out.running);
    }
    {
        Rig r;
        r.m.allowDspDrain = false;
        const auto report = r.probe(topology);
        assert(std::strcmp(report.status, "no-host-progress") == 0 && !report.bytes);
        assert(report.graphReleased && report.dmaReleased && report.ampQuiet);
    }
    // an idle SoundWire detach keeps stage 15's output level and volume
    // across RT1320 re-initialisation (with or without FUNCTION_NEEDS_INITIALIZATION),
    // refuses playback when re-initialisation fails, and still faults and resets
    // the level when a detach interrupts an active stream.
    for (const bool keeps : {false, true}) {
        struct Stop final : StopScheduler {
            void scheduleStop() override { assert(false); }
        } stop;
        Rig r;
        PlaybackStream output(r.link, r.codec, r.props, r.m, r.m, r.hda, selectPlaybackDma(r.m, r.hda, 0x80000));
        IpcTransport ipc(r.dsp, r.m, r.session);
        const DmaRegion bdl{Base, r.memory.data(), 4096};
        const DmaRegion ring{Base + 4096, r.memory.data() + 4096, kPcm4BufferBytes};
        OutputControls controls;
        assert(controls.setMute(false, false, false, [&](bool, unsigned) { return true; }));
        assert(output.startPlayback(bdl, ring, topology, ipc, nullptr, stop, controls.level(), controls.volume(),
                                    controls.requestedMute()));
        assert(output.stopPlayback(ipc) && output.report().ampQuiet);

        r.m.reattachKeepsState = keeps;
        r.m.reattachDelayUs = 20 * 1000;
        r.m.detachAtUs = r.m.clock + 5 * 1000;
        Completion never;
        r.x.wait(never, 10 * 1000);
        assert(!r.codec.amplifierReady());
        r.x.wait(never, 100 * 1000);
        r.m.part.regs[Rt1320::kSapuProtectionStatus] = 0x03;
        assert(r.codec.identity().detaches == 1 && r.codec.amplifierReady());
        assert(r.codec.amp().rewritten == !keeps && r.codec.amp().resyncWritten == 85);
        assert(controls.level() == Level::kZeroDb && controls.ceiling() == Level::kFu21Top &&
               controls.volume() == Level::kFu21Top);
        assert(output.startPlayback(bdl, ring, topology, ipc, nullptr, stop, controls.level(), controls.volume(),
                                    controls.requestedMute()));
        assert(output.outputActive() && output.report().fu21Volume[0] == 0x0000 &&
               output.report().fu21Volume[1] == 0x0000 && output.report().capRead[0] == 0x7fffffff);
        assert(output.stopPlayback(ipc) && output.report().ampQuiet);
    }
    // PlaybackStream::stopPlayback of a playing stream at unity, against an
    // amplifier that does not acknowledge one write of the stop: the first FU21
    // mute write, then the PDE23 PS3 request. PDE23's actual state
    // follows a request 3 ms later, so the part is still in PS0 when the PS3
    // request that was lost is sent again. The stop's last step reads the part
    // back, finds it unmuted or still in PS0, sends mute and PS3 once more,
    // waits for PS3 and reads it silent: the stop is clean, the stream is not
    // faulted and the next start unmutes. Linux's rt1320_pde23_event ignores the
    // PS3 write's result. Against a stop with nothing lost, the repeat reads
    // PDE23's actual state at most twice more: its wait ends at the first poll
    // that shows PS3, and its readback follows.
    for (const uint32_t lost : {Rt1320::kFu21Mute1, Rt1320::kPde23Request}) {
        struct Stop final : StopScheduler {
            void scheduleStop() override { assert(false); }
        } stop;
        Rig r;
        r.m.pde23DelayUs = 3000;
        PlaybackStream output(r.link, r.codec, r.props, r.m, r.m, r.hda, selectPlaybackDma(r.m, r.hda, 0x80000));
        IpcTransport ipc(r.dsp, r.m, r.session);
        const DmaRegion bdl{Base, r.memory.data(), 4096};
        const DmaRegion ring{Base + 4096, r.memory.data() + 4096, kPcm4BufferBytes};
        assert(output.startPlayback(bdl, ring, topology, ipc, nullptr, stop, Level::kZeroDb, Level::kFu21Top, false));
        assert(output.outputActive() && !r.m.part.reg(Rt1320::kFu21Mute1) && !r.m.part.reg(Rt1320::kFu21Mute2) &&
               r.m.part.reg(Rt1320::kPde23Actual) == Rt1320::kPs0);
        const auto pde23Reads = [&](size_t from) {
            size_t reads = 0;
            for (size_t i = from; i < r.m.accesses.size(); ++i)
                reads += r.m.accesses[i].read && r.m.accesses[i].addr == Rt1320::kPde23Actual;
            return reads;
        };
        r.m.nakWriteOnce = lost;
        size_t before = r.m.accesses.size();
        assert(output.stopPlayback(ipc) && !output.faulted() && output.report().ampQuiet);
        const size_t repeated = pde23Reads(before);
        assert(r.m.nakWriteOnce == UINT32_MAX && output.report().stopRetries == 1 && !r.m.out.running);
        assert(r.m.part.reg(Rt1320::kFu21Mute1) == 1 && r.m.part.reg(Rt1320::kFu21Mute2) == 1 &&
               r.m.part.reg(Rt1320::kPde23Actual) == Rt1320::kPs3);
        assert(output.startPlayback(bdl, ring, topology, ipc, nullptr, stop, Level::kZeroDb, Level::kFu21Top, false));
        assert(output.outputActive() && !r.m.part.reg(Rt1320::kFu21Mute1) && !r.m.part.reg(Rt1320::kFu21Mute2));
        before = r.m.accesses.size();
        assert(output.stopPlayback(ipc) && output.report().ampQuiet && output.report().stopRetries == 1);
        assert(repeated <= pde23Reads(before) + 2);
    }
    // PDE23 never leaves PS0 although the amplifier acknowledges every request.
    // Both waits for PS3, the stop's and the repeat's, end at their bound of
    // Rt1320::kPdeRetry polls; both mutes are set, but the amplifier is not read
    // in PS3: the stop is not clean, and the stream takes no further start.
    {
        struct Stop final : StopScheduler {
            void scheduleStop() override { assert(false); }
        } stop;
        Rig r;
        PlaybackStream output(r.link, r.codec, r.props, r.m, r.m, r.hda, selectPlaybackDma(r.m, r.hda, 0x80000));
        IpcTransport ipc(r.dsp, r.m, r.session);
        const DmaRegion bdl{Base, r.memory.data(), 4096};
        const DmaRegion ring{Base + 4096, r.memory.data() + 4096, kPcm4BufferBytes};
        assert(output.startPlayback(bdl, ring, topology, ipc, nullptr, stop, Level::kZeroDb, Level::kFu21Top, false));
        assert(output.outputActive());
        const auto pde23Reads = [&](size_t from) {
            size_t reads = 0;
            for (size_t i = from; i < r.m.accesses.size(); ++i)
                reads += r.m.accesses[i].read && r.m.accesses[i].addr == Rt1320::kPde23Actual;
            return reads;
        };
        r.m.pde23DelayUs = UINT64_MAX;
        const size_t before = r.m.accesses.size();
        assert(!output.stopPlayback(ipc) && !output.report().ampQuiet && output.report().stopRetries == 1);
        assert(pde23Reads(before) <= 2 * Rt1320::kPdeRetry + 2);   // two waits, two readbacks
        assert(r.m.part.reg(Rt1320::kFu21Mute1) == 1 && r.m.part.reg(Rt1320::kFu21Mute2) == 1 &&
               r.m.part.reg(Rt1320::kPde23Actual) == Rt1320::kPs0 && !r.m.out.running);
        assert(!output.running() &&
               !output.startPlayback(bdl, ring, topology, ipc, nullptr, stop, Level::kZeroDb, Level::kFu21Top, false));
    }
    // The left FU21 mute answers no access at all. The right mute and PS3 still
    // land, but the stop's readback cannot show the amplifier silent, before or
    // after its repeat: the stop is not clean, and the stream takes no further
    // start. The driver latches its output fault and quarantines on that result.
    {
        struct Stop final : StopScheduler {
            void scheduleStop() override { assert(false); }
        } stop;
        Rig r;
        PlaybackStream output(r.link, r.codec, r.props, r.m, r.m, r.hda, selectPlaybackDma(r.m, r.hda, 0x80000));
        IpcTransport ipc(r.dsp, r.m, r.session);
        const DmaRegion bdl{Base, r.memory.data(), 4096};
        const DmaRegion ring{Base + 4096, r.memory.data() + 4096, kPcm4BufferBytes};
        assert(output.startPlayback(bdl, ring, topology, ipc, nullptr, stop, Level::kZeroDb, Level::kFu21Top, false));
        assert(output.outputActive());
        r.m.nakAddress = Rt1320::kFu21Mute1;
        assert(!output.stopPlayback(ipc) && !output.report().ampQuiet && !r.m.out.running);
        assert(r.m.part.reg(Rt1320::kFu21Mute2) == 1 && r.m.part.reg(Rt1320::kPde23Actual) == Rt1320::kPs3);
        r.m.nakAddress = UINT32_MAX;
        assert(!output.running() &&
               !output.startPlayback(bdl, ring, topology, ipc, nullptr, stop, Level::kZeroDb, Level::kFu21Top, false));
    }
    {
        struct Stop final : StopScheduler {
            void scheduleStop() override { assert(false); }
        } stop;
        Rig r;
        PlaybackStream output(r.link, r.codec, r.props, r.m, r.m, r.hda, selectPlaybackDma(r.m, r.hda, 0x80000));
        IpcTransport ipc(r.dsp, r.m, r.session);
        const DmaRegion bdl{Base, r.memory.data(), 4096};
        const DmaRegion ring{Base + 4096, r.memory.data() + 4096, kPcm4BufferBytes};
        r.m.reattachKeepsState = false;
        r.m.nakAddress = 0x10007001;
        r.m.reattachDelayUs = 20 * 1000;
        r.m.detachAtUs = r.m.clock + 5 * 1000;
        Completion never;
        r.x.wait(never, 100 * 1000);
        assert(!r.codec.amplifierReady());
        r.dsp.requests.clear();
        const size_t writesBefore = r.m.part.writes.size();
        assert(!output.startPlayback(bdl, ring, topology, ipc, nullptr, stop, Level::kZeroDb, Level::kFu21Top, false));
        assert(r.dsp.requests.empty() && r.m.part.writes.size() == writesBefore);
    }
    for (const bool keeps : {false, true}) {
        struct Stop final : StopScheduler {
            unsigned calls = 0;
            void scheduleStop() override { ++calls; }
        } stop;
        Rig r;
        PlaybackStream output(r.link, r.codec, r.props, r.m, r.m, r.hda, selectPlaybackDma(r.m, r.hda, 0x80000));
        IpcTransport ipc(r.dsp, r.m, r.session);
        const DmaRegion bdl{Base, r.memory.data(), 4096};
        const DmaRegion ring{Base + 4096, r.memory.data() + 4096, kPcm4BufferBytes};
        OutputControls controls;
        VolumeControlSync sync;
        sync.reset(controls.ceiling(), 0);
        assert(controls.setMute(false, false, false, [&](bool, unsigned) { return true; }));
        assert(output.startPlayback(bdl, ring, topology, ipc, nullptr, stop, controls.level(), controls.volume(),
                                    controls.requestedMute()));
        r.m.reattachKeepsState = keeps;
        r.m.reattachDelayUs = 20 * 1000;
        r.m.detachAtUs = r.m.clock + 5 * 1000;
        Completion never;
        r.x.wait(never, 100 * 1000);
        assert(output.faulted() && output.faultReason() == StopReason::Detach && stop.calls >= 1);
        assert(r.codec.amplifierReady() && r.m.part.reg(Rt1320::kPde23Actual) == Rt1320::kPs3 &&
               r.m.part.reg(Rt1320::kFu21Mute1) == 1 && r.m.part.reg(Rt1320::kFu21Mute2) == 1);
        assert(output.stopPlayback(ipc) && output.report().ampQuiet);
        controls.setCalibrationLevel(0);
        assert(controls.level() == 0 && controls.ceiling() == 47 && controls.volume() == 47);
        assert(sync.plan(controls.ceiling(), Level::sampleCentiDb(0) * 65536 / 100, 87, true) ==
               VolumeSyncAction::ReplaceControl);
        assert(!controls.setVolume(87, true, false, [&](unsigned) { return true; }));
        assert(controls.setVolume(47, true, false, [&](unsigned) { return true; }));
        const size_t requestsAfterFault = r.dsp.requests.size();
        assert(!output.startPlayback(bdl, ring, topology, ipc, nullptr, stop, controls.level(), controls.volume(),
                                     controls.requestedMute()));
        assert(r.dsp.requests.size() == requestsAfterFault);
    }
}
