// SPDX-License-Identifier: BSD-3-Clause
// The Audio A6-A8 host-test fixture: the A3 bring-up with A5's and A4's short
// tables, the capture and the speaker on one DMA region, against the SoundWire
// double (SdwModel.hpp) with its HDA playback stream and room.
#pragma once
#include "SdwModel.hpp"
#include "../Speaker.hpp"
#include <vector>

namespace SpeakerRig {
using namespace BigSurfAudio;
using namespace SdwModel;


inline constexpr uint32_t kProbeTimeoutUs = 5000 * 1000;
constexpr uint64_t kDma = 0x80000000;
constexpr uint32_t kOutSd = Model::kOutSd;
inline const uint32_t kPcmsycm2 = Sdw::shimBase(0) + Sdw::shimPcmsycm(Spk::kPdi);

struct Table {
    std::vector<uint8_t> bytes;
    InitTable t;
    void add(uint32_t a, uint8_t v) {
        for (int i = 0; i < 4; ++i) bytes.push_back(uint8_t(a >> (8 * i)));
        bytes.push_back(v);
    }
    const InitTable &done() {
        t.data = bytes.data();
        t.count = bytes.size() / 5;
        return t;
    }
};
// The class's SmartAmp ACPI table in A5's shape (AmpTests fixture) and A4's
// SmartMic table, both short. On VC silicon the driver takes the eight patch
// writes from the first and writes Linux's preset around them.
inline Table ampTable() {
    Table t;
    t.add(0xcd00, 0xf5);
    t.add(0xc003, 0xe0);
    t.add(0xc604, 0x40);   // compared by the readback: readable and not volatile for Linux
    t.add(0xd486, 0xc3);
    for (unsigned i = 0; i < 8; ++i) t.add(0x10007000 + i, uint8_t(0x40 + i));
    t.add(0x3fc2bfc0, 0x03);
    t.add(0xd486, 0x43);
    // What the ACPI table has of the entries rt1320_vc_blind_write writes at PS0
    // (the head of the 0x1000db00 block, and 0xd540 with the table's 0x01).
    t.add(0x1000db00, 0x05);
    t.add(0x1000db01, 0x00);
    t.add(0xd540, 0x01);
    return t;
}
inline Table micTable() {
    Table t;
    t.add(0xd172, 0x2a);
    t.add(0xc003, 0xc0);
    t.add(0xc5d6, 0x01);
    return t;
}

struct Stopper final : StopScheduler {
    Exec &x;
    explicit Stopper(Exec &e) : x(e) {}
    void scheduleStop() override { x.deferredPending = true; }
};

struct A6 : Rig {
    Rt1320::Driver codec{link, m};
    Table amp = ampTable(), mic = micTable();
    std::vector<uint8_t> mem;
    Stopper stopper{x};
    Capture cap{link, codec, props, m, m, x, hda, stopper};
    Speaker spk{link, codec, props, m, m, x, hda, stopper, &cap};
    ToneCommand tone{link, codec, cap, spk};
    bool initialized = false;
    explicit A6(uint8_t classId = 1) {
        hda.capSPIB = 0x700;
        acpi();
        link.setDriver(&codec);
        link.setClient(&spk);
        codec.setDetachListener(&spk);
        m.part.classId = classId;
        m.part.chipVersion = classId ? Rt1320::kVersionVC : Rt1320::kVersionVB;
        m.part.reset();
        for (int32_t &a : m.amplitude) a = 0;   // the microphones hear only the room
        codec.setInitTables(&amp.done(), &amp.done());
        codec.setMicTables(&mic.done(), &mic.done());
        const uint32_t capBytes = Cap::kBdlBytes + Cap::kBufferBytes;
        mem.assign(capBytes + Spk::kBdlBytes + Spk::kBufferBytes, 0);
        m.dmaDevice = kDma;
        m.dmaCpu = mem.data();
        m.dmaSize = uint32_t(mem.size());
        cap.setBuffers({kDma, mem.data(), Cap::kBdlBytes},
                       {kDma + Cap::kBdlBytes, mem.data() + Cap::kBdlBytes, Cap::kBufferBytes});
        spk.setBuffers({kDma + capBytes, mem.data() + capBytes, Spk::kBdlBytes},
                       {kDma + capBytes + Spk::kBdlBytes, mem.data() + capBytes + Spk::kBdlBytes, Spk::kBufferBytes});
        x.deferred = [this] {
            spk.deferredStop();
            cap.deferredStop();
        };
    }
    uint8_t *outBuffer() { return mem.data() + Cap::kBdlBytes + Cap::kBufferBytes + Spk::kBdlBytes; }
    int32_t outSample(uint32_t frame, unsigned ch) {   // what the DMA buffer holds, S24
        const uint8_t *b = outBuffer() + frame * Spk::kFrameBytes + ch * 4;
        return int32_t(uint32_t(b[1]) << 8 | uint32_t(b[2]) << 16 | uint32_t(b[3]) << 24) >> 8;
    }
    // What the IOAudioEngine's clipOutputSamples hands the driver (Speaker::writeOutput,
    // the only way into the DMA buffer): one buffer of a 750 Hz sine at -18 dBFS,
    // 64 frames a cycle, so the looping buffer carries a continuous tone.
    void fillOutput() {
        std::vector<int32_t> in(Spk::kBufferFrames * Spk::kChannels);
        for (uint32_t f = 0; f < Spk::kBufferFrames; ++f)
            in[2 * f] = in[2 * f + 1] = int32_t(std::lround(1048576.0 * std::sin(2 * M_PI * double(f) / 64.0))) * 256;
        spk.writeOutput(in.data(), 0, Spk::kBufferFrames);
    }
    // Audio A7a. What the test allows at the speaker (the model's limits): the
    // two limits of ceiling level LEVEL.
    void allow(unsigned level) {
        m.allowedDb = -30.0 + 0.75 * (Level::fu21Ceiling(level) - Level::kFu21Floor);
        m.allowedPeak = Level::samplePeak(level);
    }
    // The administrator's raises to LEVEL with no stream running: 3 dB a request,
    // 10 s apart. Returns the requests sent; the model then allows LEVEL.
    unsigned raiseTo(unsigned level) {
        unsigned requests = 0;
        Completion never;
        while (spk.level() < level) {
            const unsigned units = level - spk.level() < Level::kMaxRaise ? level - spk.level() : Level::kMaxRaise;
            if (spk.report().raises) x.wait(never, uint32_t(Level::kRaiseIntervalUs));
            ++requests;
            if (spk.raiseCeiling(units) != CeilingResult::Raised) break;
        }
        allow(level);
        return requests;
    }
    void bringUp() {
        link.enableControllerInterrupts();
        if (link.startup() == LinkStatus::Ok) initialized = link.waitForInitialization(kProbeTimeoutUs);
    }
    size_t find(char kind, uint32_t addr, int64_t value = -1, size_t from = 0, uint32_t mask = 0xffffffffu) const {
        for (size_t i = from; i < m.events.size(); ++i) {
            const Event &e = m.events[i];
            if (e.kind == kind && e.addr == addr && (value < 0 || (e.value & mask) == (uint32_t(value) & mask))) return i;
        }
        return SIZE_MAX;
    }
    // The first peripheral write at or after FROM, past the SCP page registers.
    size_t nextPeripheralWrite(size_t from) const {
        for (size_t i = from; i < m.events.size(); ++i)
            if (m.events[i].kind == 'P' && m.events[i].addr != Sdw::SCP_ADDRPAGE1 && m.events[i].addr != Sdw::SCP_ADDRPAGE2)
                return i;
        return SIZE_MAX;
    }
    size_t af04Writes() const {   // writes to the amplifier function's SDCA controls
        size_t n = 0;
        for (const Event &e : m.events)
            n += e.kind == 'P' && (e.addr & (1u << 30)) && ((e.addr >> 22) & 0x7) == 4;
        return n;
    }
    bool speakerOff() const {
        const auto route = m.regs16.find(kSdwLosidv);
        return m.part.reg(Rt1320::kFu21Mute1) == 1 && m.part.reg(Rt1320::kFu21Mute2) == 1 &&
               m.part.reg(Rt1320::kPde23Actual) == 3 && !m.out.running &&
               (route == m.regs16.end() || !(route->second & (1u << Spk::kStreamTag)));
    }
};

inline const uint32_t kVolL = Rt1320::kFu21Volume1, kVolR = Rt1320::kFu21Volume2;

}  // namespace SpeakerRig
