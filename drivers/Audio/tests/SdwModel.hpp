// SPDX-License-Identifier: BSD-3-Clause
// Register double for Audio A3/A5: the HDA interrupt registers, the SoundWire
// multi-link registers (LCTL SPA/CPA, LSYNC SYNCPU), the ACE2 shim, the Cadence
// master (control self-clearing bits, config update, interrupt status and masks,
// peripheral status, command FIFO with ACK/NAK responses and the RX watermark) and
// one RT1320 behind it with SCP paging, device-number programming and the SDCA
// registers the stages read. Commands execute when written; each costs one frame
// (1/48000 s) of model time. The Executor runs the interrupt path and the status
// work inside wait(), so production code sees completions as it would on the
// work loop.
#pragma once
#include "../SoundWire.hpp"
#include <cstdint>
#include <cmath>
#include <condition_variable>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <functional>
#include <map>
#include <mutex>
#include <set>
#include <thread>
#include <vector>

namespace SdwModel {
using namespace BigSurfAudio;

constexpr uint32_t kCapML = 0x0c00;
constexpr int kSdwIndex = 3;
constexpr uint32_t kMlBase = kCapML + 0x40 + 0x40 * kSdwIndex;
constexpr uint32_t kSdwLosidv = kMlBase + 0x08;
constexpr unsigned kIss = 11;   // GCAP on the Surface, first playback descriptor index
constexpr uint32_t kCdns = Sdw::ipBase(0), kVs = Sdw::vsBase(0);
constexpr uint64_t kFrameUs = 21;   // ~1/48000 s

inline ControllerReport controller() {
    ControllerReport r;
    r.capML = kCapML;
    r.multiLinkCount = 5;
    r.soundWire = kSdwIndex;
    r.inputStreams = kIss;
    r.outputStreams = 9;
    MultiLink &l = r.links[kSdwIndex];
    l.lcap = Hda::ML_LCAP_ALT | Sdw::LCAP_INTC | Sdw::LCAP_LSS | (3u << 20);
    l.alt = true;
    l.sublinks = 4;
    l.offset = 0x30000;
    return r;
}

inline LinkProperties linkProperties() {
    // The DSDT's static link 0 values: 38.4 MHz IP clock, 9.6 MHz max, 48 kHz, 50 rows.
    LinkProperties p;
    p.enabled = true;
    p.ipClock = 38400000;
    p.mclkFreq = 19200000;
    p.maxClockFreq = 9600000;
    p.clockFreqs[0] = 4800000;
    p.clockFreqs[1] = 9600000;
    p.clockFreqCount = 2;
    p.defaultFrameRate = 48000;
    p.defaultRow = 50;
    p.defaultCol = 4;
    p.dynamicFrame = true;
    p.errThreshold = 16;
    p.clockStopModes = 3;
    return p;
}

// _ADR of SWRA (class 0) and SWRB (class 1): link 0, version 3 (SoundWire 1.2), Realtek 0x1320.
inline uint64_t adr(uint8_t classId, uint8_t unique = 0) {
    return uint64_t(3) << 44 | uint64_t(unique) << 40 | uint64_t(0x025d) << 24 | uint64_t(0x1320) << 8 | classId;
}

struct Write { uint8_t dev; uint32_t addr; uint8_t value; };
// Every register write the production code makes, in order: MMIO ('M', width in
// bits) and peripheral writes ('P', with the device number; broadcast is 15).
struct Event { char kind; unsigned width; uint32_t addr; uint32_t value; };
// The SmartMic registers the A4 stream uses (rt1320-sdw.h).
constexpr uint32_t kPde11Req = Sdw::sdcaCtl(2, 0x2a, 0x01, 0), kPde11Act = Sdw::sdcaCtl(2, 0x2a, 0x10, 0);
constexpr uint32_t kFu113M1 = Sdw::sdcaCtl(2, 0x30, 0x01, 1), kFu14M1 = Sdw::sdcaCtl(2, 0x32, 0x01, 1);

struct Part {
    bool present = true;                  // attaches after the bus reset
    uint8_t classId = 1, version = 3, unique = 0;
    uint8_t chipVersion = 2;              // 0xc404: VC
    bool attached = false;
    uint8_t devNum = 0;
    uint8_t page1 = 0, page2 = 0;
    std::map<uint32_t, uint8_t> regs;     // full 32-bit addresses (SCP below 0x8000)
    std::vector<Write> writes;
    unsigned reads = 0;
    std::vector<size_t> kr0Reads;         // writes.size() at each KR0_INT_READY read

    Part() { reset(); }
    void reset() {
        regs.clear();
        regs[0xc404] = chipVersion;
        regs[0xc405] = 0x81;
        regs[0xc406] = 0x69;
        regs[Sdw::sdcaCtl(4, 0, 0x10, 0)] = 0x20;      // FUNC_STATUS: FUNCTION_NEEDS_INITIALIZATION
        regs[Sdw::sdcaCtl(4, 0x33, 0x01, 0)] = 0x03;   // PDE23 requested PS3
        regs[Sdw::sdcaCtl(4, 0x33, 0x10, 0)] = 0x03;   // PDE23 actual PS3
        regs[Sdw::sdcaCtl(4, 0x03, 0x01, 1)] = 0x01;   // FU21 mute L
        regs[Sdw::sdcaCtl(4, 0x03, 0x01, 2)] = 0x01;   // FU21 mute R
        regs[0x1000f021] = 0x00;                       // KR0_INT_READY
        regs[Sdw::sdcaCtl(2, 0, 0x10, 0)] = 0x20;      // AF02 FUNC_STATUS
        regs[kPde11Req] = 0x03;                        // PDE11 PS3
        regs[kPde11Act] = 0x03;
        for (uint32_t a : {kFu113M1, kFu113M1 + 1, kFu14M1, kFu14M1 + 1}) regs[a] = 0x01;
        bank = 0;
    }
    uint8_t bank = 0;                     // the bank FRAMECTRL last switched to
    // Clock stop. A part without the simplified ClockStopPrepare state machine
    // reports ClockStop_NotFinished in SCP_Stat for this many reads after
    // ClockStopPrepare is set or cleared in SCP_SystemCtrl; -1: it never finishes.
    int clockStopPrepareReads = 0;
    int notFinished = 0;                  // SCP_Stat reads still to answer NotFinished; -1 for ever
    uint8_t reg(uint32_t a) const { auto it = regs.find(a); return it == regs.end() ? 0 : it->second; }
    uint8_t idByte(unsigned i) const {
        switch (i) {
        case 0: return uint8_t(version << 4 | (unique & 0xf));
        case 1: return 0x02;
        case 2: return 0x5d;
        case 3: return 0x13;
        case 4: return 0x20;
        default: return classId;
        }
    }
};

struct Model : Mmio, Delay {
    std::map<uint32_t, uint32_t> regs;
    std::map<uint32_t, uint16_t> regs16;
    uint64_t clock = 0;
    unsigned operations = 0, sleeps = 0;
    Part part;

    // multi-link
    int cpaLatency = 2, syncpuLatency = 2;    // reads until the bit follows; -1 never
    int cpaPending = -1, syncpuPending = -1;
    // Cadence
    int configUpdateLatency = 1, softResetLatency = 1, hwResetLatency = 1;   // -1 never clears
    int configPending = -1, softPending = -1, hwPending = -1;
    uint32_t intstat = 0, slaveIntstat0 = 0, slaveIntstat1 = 0;
    std::vector<uint32_t> responses;
    // Every data command the part answered, reads too, in bus order (full address).
    struct Access { bool read; uint32_t addr; };
    std::vector<Access> accesses;
    // A response reaches the RX FIFO this long after its command was written (the
    // bus needs a frame; 0: with the write). Reading the FIFO's last word empties it.
    uint64_t responseDelayUs = 0;
    std::vector<std::pair<uint64_t, uint32_t>> lateResponses;
    unsigned commandCount = 0;
    uint64_t attachAt = UINT64_MAX;
    uint8_t busResetFunctionStatus = 0x41;   // 0x61: the reset also cost the part its initialisation
    uint64_t attachDelayUs = 3000;
    // faults
    int nakCommand = -1, ignoreCommand = -1, hangCommand = -1;   // 1-based command index
    uint32_t stuckAddress = UINT32_MAX;                          // reads back stuckValue, whatever was written
    uint8_t stuckValue = 0;
    std::map<uint32_t, uint8_t> readsAs;                         // addresses that read back these values, whatever was written
    uint32_t nakAddress = UINT32_MAX;                            // full address of a NAKed access
    uint32_t nakReadAddress = UINT32_MAX;                        // NAK reads while accepting writes to this address
    uint32_t nakWriteOnce = UINT32_MAX;                          // the next write to this full address is NAKed, later ones land
    uint32_t ignoreAddress = UINT32_MAX, hangAddress = UINT32_MAX;
    int detachAtCommand = -1;
    uint32_t detachAtAddress = UINT32_MAX;     // the peripheral drops off as this address is written
    uint64_t reattachDelayUs = UINT64_MAX;
    uint64_t reattachAt = UINT64_MAX;
    bool reattachKeepsState = false;
    uint32_t raiseAtAttach = 0;            // INTSTAT bits raised with the attach (parity, clash)
    // KR0_INT_READY reaches 0x1f this long after 0x3fc2bfc0 is written; UINT64_MAX never.
    uint64_t kr0DelayUs = 4000;
    uint64_t kr0At = UINT64_MAX;
    // --- Audio A4 ---------------------------------------------------------------
    uint64_t seq = 0;
    std::vector<Event> events;
    // PDE11's actual state follows a request after this long; UINT64_MAX never.
    uint64_t pde11DelayUs = 3000, pde11At = UINT64_MAX;
    uint8_t pde11Target = 3;
    // The SSP-tagged (bank switch) command waits for SYNCGO; with bankSwitchHang it never answers.
    bool sspPending = false, bankSwitchHang = false;
    uint32_t sspWord = 0;
    uint8_t masterBank = 0;
    // The master stopped the bus clock after a ClockStopNow broadcast (MCP_STAT
    // CLK_STOP). A link power-down gates the IP, which then comes back with the
    // bit clear; ipKeepsContext is the case Linux describes for a power domain
    // that another master keeps up (intel_start_bus_after_reset).
    bool clockStopped = false, ipKeepsContext = false;
    unsigned busResets = 0;
    unsigned bankSwitches = 0;
    std::vector<uint8_t> frameCtrls;
    uint64_t detachAtUs = UINT64_MAX;      // the peripheral drops off at this time
    // One HDA capture stream (index 0): SD registers, the DMA position from the
    // model clock at 48 kHz, IOC at each BDL entry's end, samples written then.
    static constexpr uint32_t kSd = 0x80;
    uint32_t sdCtl = 0, sdCbl = 0, sdLvi = 0, bdlpl = 0, bdlpu = 0;
    uint8_t sdSts = 0;
    uint16_t sdFmt = 0;
    bool dmaRunning = false;
    int runLatency = 0;                    // reads of SD_CTL before DMA_START shows; -1 never
    int runPending = -1;
    uint64_t runStart = 0, baseFrames = 0, doneFrames = 0;   // frames since the last reset
    uint64_t stallAtUs = UINT64_MAX;       // the position freezes here
    unsigned bdlIndex = 0;
    uint64_t entryEnd = 0;                 // frame count at which the current BDL entry ends
    uint64_t dmaDevice = 0;                // DMA memory: device address -> cpu
    uint8_t *dmaCpu = nullptr;
    uint32_t dmaSize = 0;
    unsigned iocs = 0, samplesWithSignal = 0;
    int32_t amplitude[4] = {100000, 200000, 300000, 400000};   // 24-bit square waves
    int32_t startupAmplitude[4] = {};     // extra capture signal for the initial startup frames
    uint32_t startupFrames = 0;
    uint64_t capAbsStart = 0;              // the absolute frame (clock x 48 kHz) of the capture's run start
    // --- Audio A6: one HDA playback stream (index kIss), the amplifier and the room ---
    static constexpr uint32_t kOutSd = 0x80 + 0x20 * kIss, kOutDpib = 0x1084 + 0x20 * kIss;
    struct Out {
        uint32_t ctl = 0, cbl = 0, lvi = 0, bdlpl = 0, bdlpu = 0;
        uint8_t sts = 0;
        uint16_t fmt = 0;
        bool running = false;
        uint64_t runStart = 0, base = 0, done = 0, entryEnd = 0, absStart = 0;
        unsigned bdlIndex = 0, iocs = 0;
    } out;
    uint64_t outIocLostAtUs = UINT64_MAX;  // from here the stream raises no IOC (its DMA runs on)
    uint64_t outFifoAtUs = UINT64_MAX;     // one FIFO error (an underrun) at this time
    uint64_t pde23DelayUs = 0, pde23At = UINT64_MAX;   // 0: PDE23's actual state follows at once
    uint8_t pde23Target = 3;
    // What reaches the microphones: the left channel times FU21's gain, by
    // absolute frame, heard kRoomLatency frames later, scaled per channel.
    std::vector<double> room;
    static constexpr uint64_t kRoomLatency = 2048;
    double coupling[4] = {0.5, 0.5, 0.25, 0.25};
    double maxPlayedDb = -1000;            // the loudest FU21 setting any non-zero frame reached the speaker at
    unsigned playedFrames = 0, unsafeFrames = 0;   // non-zero frames played; those above the limits below
    // What the test allows at the speaker: FU21 at most allowedDb and no sample
    // above allowedPeak. The defaults are the output ceiling's level 0: -30 dB and
    // -30 dBFS (Level::samplePeak(0)).
    double allowedDb = -30.0;
    int32_t allowedPeak = 265271;
    int32_t maxPlayedPeak = 0;             // the largest sample (S24, either channel) that reached the speaker
    int64_t playedSum = 0;                 // the sum of the left samples that reached it

    Model() {
        regs[kMlBase + 0x04] = 0;
        regs[kCdns + Sdw::MCP_FIFOLEVEL] = 0;
        regs[kCdns + Sdw::MCP_CONTROL] = 0;
        regs[kCdns + Sdw::IP_OFFSET + Sdw::IP_MCP_CONTROL] = Sdw::IP_CONTROL_BLOCK_WAKEUP;
        regs[kCdns + Sdw::IP_OFFSET + Sdw::IP_MCP_CONFIG] = 0x1f << 16 | Sdw::IP_CONFIG_CMD;
        regs[kCdns + Sdw::MCP_CONFIG] = Sdw::MCP_CONFIG_BUS_REL;
        regs[kVs + Sdw::VS_LVSCTL] = 0x2u << 27;
        regs16[kVs + Sdw::VS_ACTMCTL] = 0;
    }

    // --- derived state --------------------------------------------------------
    uint32_t slaveStat() const {
        uint32_t v = 0;
        if (part.attached) v |= 1u << (2 * part.devNum);
        return v;
    }
    uint32_t intMask() const { auto it = regs.find(kCdns + Sdw::MCP_INTMASK); return it == regs.end() ? 0 : it->second; }
    bool cadenceIrq() const {
        const uint32_t m = intMask();
        return (m & Sdw::INT_IRQ) && (intstat & m & ~Sdw::INT_IRQ);
    }
    bool gis() const {
        auto it = regs.find(kMlBase + Sdw::ML_LCTL);
        return it != regs.end() && (it->second & Sdw::LCTL_INTEN) && cadenceIrq();
    }
    bool irqLine() const {
        auto it = regs.find(Sdw::HDA_INTCTL);
        return it != regs.end() && (it->second & Sdw::HDA_INT_GLOBAL_EN) && (gis() || streamIrq() || outIrq());
    }
    std::set<uint32_t> accessed;
    bool touched(uint32_t from, uint32_t to) const {
        auto it = accessed.lower_bound(from);
        return it != accessed.end() && *it < to;
    }

    // --- peripheral events ------------------------------------------------------
    void slaveEvent(unsigned dev, uint32_t bits) {
        if (dev < 8) slaveIntstat0 |= bits << (4 * dev);
        else slaveIntstat1 |= bits << (4 * (dev - 8));
        intstat |= (bits & Sdw::SLAVE_INTSTAT_NPRESENT) ? Sdw::INT_SLAVE_NATTACH : Sdw::INT_SLAVE_ATTACH;
    }
    void attach() {
        part.attached = true;
        part.devNum = 0;
        part.page1 = part.page2 = 0;
        slaveEvent(0, Sdw::SLAVE_INTSTAT_ATTACHED);
        intstat |= raiseAtAttach;
    }
    void detach() {
        if (!part.attached) return;
        const unsigned dev = part.devNum;
        part.attached = false;
        slaveEvent(dev, Sdw::SLAVE_INTSTAT_NPRESENT);
        if (reattachDelayUs != UINT64_MAX) reattachAt = clock + reattachDelayUs;
    }
    uint64_t nextEvent() const {
        uint64_t n = attachAt;
        if (!lateResponses.empty() && lateResponses.front().first < n) n = lateResponses.front().first;
        if (reattachAt < n) n = reattachAt;
        if (kr0At < n) n = kr0At;
        if (detachAtUs < n) n = detachAtUs;
        const uint64_t ioc = iocAt();
        if (ioc < n) n = ioc;
        const uint64_t oioc = outIocAt();
        if (oioc < n) n = oioc;
        if (out.running && outFifoAtUs < n) n = outFifoAtUs;
        return n;
    }
    bool processEvents() {
        bool any = false;
        if (clock >= attachAt) { attachAt = UINT64_MAX; if (part.present) attach(); any = true; }
        while (!lateResponses.empty() && clock >= lateResponses.front().first) {
            const uint32_t r = lateResponses.front().second;
            lateResponses.erase(lateResponses.begin());
            received(r);
            any = true;
        }
        if (clock >= reattachAt) {
            reattachAt = UINT64_MAX;
            // A peripheral that lost power comes back from its reset values; one that
            // only lost sync (reattachKeepsState) keeps its SDCA controls.
            if (!reattachKeepsState) part.reset();
            attach();
            any = true;
        }
        if (clock >= kr0At) { kr0At = UINT64_MAX; part.regs[0x1000f021] = 0x1f; any = true; }
        if (clock >= detachAtUs) { detachAtUs = UINT64_MAX; detach(); any = true; }
        if (dmaRunning && framesAt(clock) >= entryEnd && entryEnd) { completeEntry(); any = true; }
        if (out.running && outFramesAt(clock) >= out.entryEnd && out.entryEnd) { completeOutEntry(); any = true; }
        if (out.running && clock >= outFifoAtUs) { outFifoAtUs = UINT64_MAX; out.sts |= 0x08; any = true; }
        return any;
    }

    // --- command execution ------------------------------------------------------
    uint32_t execute(uint32_t word) {
        ++commandCount;
        clock += kFrameUs;
        const uint8_t dev = uint8_t((word >> 24) & 0xf);
        const uint32_t cmd = (word >> 28) & 0x7;
        const uint16_t addr = uint16_t((word >> 8) & 0xffff);
        const uint8_t data = uint8_t(word & 0xff);
        if (clock >= pde11At) { pde11At = UINT64_MAX; part.regs[kPde11Act] = pde11Target; }
        if (clock >= pde23At) { pde23At = UINT64_MAX; part.regs[Sdw::sdcaCtl(4, 0x33, 0x10, 0)] = pde23Target; }
        if (int(commandCount) == detachAtCommand) detach();
        if (dev == Sdw::BROADCAST_DEV_NUM && cmd == Sdw::CMD_WRITE) {   // a broadcast write: every attached device
            if (!part.attached) return 0;
            part.writes.push_back({dev, addr, data});
            events.push_back({'P', 15, addr, data});
            if (addr == Sdw::SCP_FRAMECTRL_B0 || addr == Sdw::SCP_FRAMECTRL_B1) {
                masterBank = part.bank = addr == Sdw::SCP_FRAMECTRL_B1;
                ++bankSwitches;
                frameCtrls.push_back(data);
            }
            part.regs[addr] = data;
            if (addr == Sdw::SCP_CTRL && (data & Sdw::SCP_CTRL_CLK_STP_NOW)) clockStopped = true;
            return Sdw::RESP_ACK;
        }
        if (dev == Sdw::BROADCAST_DEV_NUM) {   // a broadcast read: the attached devices' answers ORed
            if (!part.attached) return 0;
            ++part.reads;
            accesses.push_back({true, addr});
            uint8_t v = 0;
            if (addr == Sdw::SCP_STAT && part.notFinished) {
                v = Sdw::SCP_STAT_CLK_STP_NF;
                if (part.notFinished > 0) --part.notFinished;
            }
            return Sdw::RESP_ACK | uint32_t(v) << 8;
        }
        if (int(commandCount) == hangCommand) return UINT32_MAX;   // no response at all
        if (int(commandCount) == ignoreCommand) return 0;
        if (int(commandCount) == nakCommand) return Sdw::RESP_NACK;
        if (!part.attached || part.devNum != dev) return 0;          // nobody answers: no ACK
        const uint32_t full = (addr & 0x8000) ? (uint32_t(part.page1) << 23 | uint32_t(part.page2) << 15 | (addr & 0x7fff))
                                              : addr;
        if (full == nakAddress || (cmd != Sdw::CMD_WRITE && full == nakReadAddress)) return Sdw::RESP_NACK;
        if (cmd == Sdw::CMD_WRITE && full == nakWriteOnce) {
            nakWriteOnce = UINT32_MAX;
            return Sdw::RESP_NACK;
        }
        if (full == ignoreAddress) return 0;
        if (full == hangAddress) return UINT32_MAX;
        accesses.push_back({cmd != Sdw::CMD_WRITE, full});
        if (cmd == Sdw::CMD_WRITE && full == detachAtAddress) {
            detachAtAddress = UINT32_MAX;
            detach();
            return 0;
        }
        if (cmd == Sdw::CMD_WRITE) {
            part.writes.push_back({dev, full, data});
            events.push_back({'P', dev, full, data});
            if (full == Sdw::SCP_ADDRPAGE1) part.page1 = data;
            else if (full == Sdw::SCP_ADDRPAGE2) part.page2 = data;
            else if (full == Sdw::SCP_DEVNUMBER && dev == 0) {
                part.devNum = data & 0xf;
                slaveEvent(0, Sdw::SLAVE_INTSTAT_NPRESENT);
                slaveEvent(part.devNum, Sdw::SLAVE_INTSTAT_ATTACHED);
            } else if (full == Sdw::SCP_INT1 || full == Sdw::sdcaCtl(4, 0, 0x10, 0)) {
                part.regs[full] &= uint8_t(~data);   // write 1 to clear
            } else if (full == Sdw::SCP_SYSTEMCTRL) {
                if ((part.regs[full] ^ data) & Sdw::SCP_SYSTEMCTRL_CLK_STP_PREP) part.notFinished = part.clockStopPrepareReads;
                part.regs[full] = data;
            } else if (full == kPde11Req) {
                part.regs[full] = data;
                pde11Target = data;
                pde11At = pde11DelayUs == UINT64_MAX ? UINT64_MAX : clock + pde11DelayUs;
            } else if (full == Sdw::sdcaCtl(4, 0x33, 0x01, 0)) {
                part.regs[full] = data;
                if (!pde23DelayUs) part.regs[Sdw::sdcaCtl(4, 0x33, 0x10, 0)] = data;   // PDE follows the request
                else { pde23Target = data; pde23At = pde23DelayUs == UINT64_MAX ? UINT64_MAX : clock + pde23DelayUs; }
            } else {
                part.regs[full] = data;
                if (full == 0x3fc2bfc0 && kr0DelayUs != UINT64_MAX) kr0At = clock + kr0DelayUs;
            }
            return Sdw::RESP_ACK;
        }
        ++part.reads;
        if (full == 0x1000f021) part.kr0Reads.push_back(part.writes.size());
        uint8_t v = 0;
        if (full >= Sdw::SCP_DEVID_0 && full < Sdw::SCP_DEVID_0 + 6) v = part.idByte(full - Sdw::SCP_DEVID_0);
        else if (full == Sdw::SCP_DEVNUMBER) v = part.devNum;
        else if (full == stuckAddress) v = stuckValue;
        else if (readsAs.count(full)) v = readsAs[full];
        else if (part.regs.count(full)) v = part.regs[full];
        return Sdw::RESP_ACK | uint32_t(v) << 8;
    }

    void respond(uint32_t r) {
        if (r == UINT32_MAX) return;
        if (responseDelayUs) {
            lateResponses.emplace_back(clock + responseDelayUs, r);
            return;
        }
        received(r);
    }
    void received(uint32_t r) {
        responses.push_back(r);
        if (responses.size() >= regs[kCdns + Sdw::MCP_FIFOLEVEL]) intstat |= Sdw::INT_RX_WL;
    }

    // --- Mmio -------------------------------------------------------------------
    void touch(uint32_t o) { accessed.insert(o); }
    uint32_t read32(uint32_t o) override {
        ++operations;
        touch(o);
        const uint32_t c = o - kCdns;
        if (o == Sdw::HDA_INTSTS) {
            const uint32_t sis = (streamIrq() ? 1u : 0u) | (outIrq() ? 1u << kIss : 0u);
            return ((gis() || sis) ? Sdw::HDA_INTSTS_GIS : 0) | sis;
        }
        if (o == kSd) {
            if (runPending > 0 && --runPending == 0) { runPending = -1; startDma(); }
            return sdCtl | (dmaRunning ? 2u : 0u) | uint32_t(sdSts) << 24;
        }
        if (o == kSd + 0x04 || o == 0x1084) return position();
        if (o == kSd + 0x0c) return sdLvi;
        if (o == kOutSd) return out.ctl | (out.running ? 2u : 0u) | uint32_t(out.sts) << 24;
        if (o == kOutSd + 0x04 || o == kOutDpib) return outPosition();
        if (o == kOutSd + 0x0c) return out.lvi;
        if (o == kMlBase + Sdw::ML_LCTL) {
            uint32_t v = regs[o];
            if (cpaPending > 0 && --cpaPending == 0) cpaPending = -2;
            if (cpaPending == -2) v |= (v & (0xfu << 16)) << 7;     // CPA follows SPA
            v &= ~Sdw::LCTL_INTSTS;
            if ((v & Sdw::LCTL_INTEN) && cadenceIrq()) v |= Sdw::LCTL_INTSTS;
            return v;
        }
        if (o == kMlBase + Sdw::ML_LSYNC) {
            if (syncpuPending > 0 && --syncpuPending == 0) regs[o] &= ~Sdw::LSYNC_SYNCPU;
            return regs[o];
        }
        if (o >= kCdns && o < kCdns + 0x8000) {
            switch (c) {
            case Sdw::MCP_CONTROL: {
                uint32_t &v = regs[o];
                if (softPending > 0 && --softPending == 0) v &= ~Sdw::CONTROL_SOFT_RST;
                if (hwPending > 0 && --hwPending == 0) v &= ~Sdw::CONTROL_HW_RST;
                return v;
            }
            case Sdw::MCP_CONFIG_UPDATE: {
                uint32_t &v = regs[o];
                if (configPending > 0 && --configPending == 0) v = 0;
                return v;
            }
            case Sdw::MCP_STAT: return clockStopped ? Sdw::STAT_CLK_STOP : 0;
            case Sdw::MCP_INTSTAT: return intstat | (cadenceIrq() ? Sdw::INT_IRQ : 0);
            case Sdw::MCP_SLAVE_STAT: return slaveStat();
            case Sdw::MCP_SLAVE_INTSTAT0: return slaveIntstat0;
            case Sdw::MCP_SLAVE_INTSTAT1: return slaveIntstat1;
            case Sdw::MCP_FIFOSTAT: return uint32_t(responses.size()) & Sdw::RX_FIFO_AVAIL;
            default: break;
            }
            if (c >= Sdw::IP_OFFSET + Sdw::IP_MCP_CMD_BASE && c < Sdw::IP_OFFSET + Sdw::IP_MCP_CMD_BASE + 0x100) {
                const unsigned i = (c - Sdw::IP_OFFSET - Sdw::IP_MCP_CMD_BASE) / 4;
                const uint32_t r = i < responses.size() ? responses[i] : 0;
                if (i + 1 >= responses.size()) responses.clear();
                return r;
            }
        }
        return regs.count(o) ? regs[o] : 0;
    }
    uint16_t read16(uint32_t o) override {
        ++operations;
        touch(o);
        if (o == kSd + 0x12) return sdFmt;
        if (o == kOutSd + 0x12) return out.fmt;
        return regs16[o];
    }
    uint8_t read8(uint32_t o) override {
        ++operations;
        touch(o);
        if (o == kSd + 0x03) return sdSts;
        if (o == kOutSd + 0x03) return out.sts;
        return 0;
    }
    void write8(uint32_t o, uint8_t v) override {
        ++operations;
        touch(o);
        events.push_back({'M', 8, o, v});
        if (o == kSd + 0x03) sdSts &= uint8_t(~v);   // write 1 to clear
        if (o == kOutSd + 0x03) out.sts &= uint8_t(~v);
    }
    std::vector<std::pair<uint32_t, uint32_t>> wtrace;
    size_t firstWrite(uint32_t o, uint32_t bits = 0) const {
        for (size_t i = 0; i < wtrace.size(); ++i)
            if (wtrace[i].first == o && (!bits || (wtrace[i].second & bits))) return i;
        return SIZE_MAX;
    }
    void write32(uint32_t o, uint32_t v) override {
        ++operations;
        touch(o);
        wtrace.push_back({o, v});
        events.push_back({'M', 32, o, v});
        const uint32_t c = o - kCdns;
        if (o == Sdw::HDA_INTSTS) return;   // write 1 to clear: the stream status clears in SD_STS
        if (o == kSd) { writeCtl(v); return; }
        if (o == kSd + 0x08) { sdCbl = v; return; }
        if (o == kSd + 0x0c) { sdLvi = v; return; }
        if (o == kSd + 0x18) { bdlpl = v; return; }
        if (o == kSd + 0x1c) { bdlpu = v; return; }
        if (o == kOutSd) { writeOutCtl(v); return; }
        if (o == kOutSd + 0x08) { out.cbl = v; return; }
        if (o == kOutSd + 0x0c) { out.lvi = v; return; }
        if (o == kOutSd + 0x18) { out.bdlpl = v; return; }
        if (o == kOutSd + 0x1c) { out.bdlpu = v; return; }
        if (o == kMlBase + Sdw::ML_LCTL) {
            const uint32_t spa = (v ^ regs[o]) & (0xfu << 16);
            if ((spa & ~v) && !ipKeepsContext) clockStopped = false;   // SPA cleared: the IP is gated
            regs[o] = v & ~(Sdw::LCTL_INTSTS | (0xfu << 23));
            if (spa) cpaPending = cpaLatency < 0 ? -1 : cpaLatency;
            return;
        }
        if (o == kMlBase + Sdw::ML_LSYNC) {
            regs[o] = v;
            if (v & Sdw::LSYNC_SYNCPU) syncpuPending = syncpuLatency < 0 ? -1 : syncpuLatency;
            if (v & Sdw::LSYNC_SYNCGO) {   // the SSP goes out: the held command runs
                if (sspPending && !bankSwitchHang) respond(execute(sspWord));
                sspPending = false;
            }
            return;
        }
        if (o >= kCdns && o < kCdns + 0x8000) {
            switch (c) {
            case Sdw::MCP_CONTROL: {
                const uint32_t old = regs[o];
                uint32_t nv = v & ~Sdw::CONTROL_CMD_RST;   // flush is immediate
                if (v & Sdw::CONTROL_CLK_STOP_CLR) {       // self-clearing: the clock runs again
                    nv &= ~Sdw::CONTROL_CLK_STOP_CLR;
                    clockStopped = false;
                }
                if ((v & Sdw::CONTROL_SOFT_RST) && !(old & Sdw::CONTROL_SOFT_RST))
                    softPending = softResetLatency < 0 ? -1 : softResetLatency;
                if (v & Sdw::CONTROL_CMD_RST) responses.clear();
                regs[o] = nv;
                if ((v & Sdw::CONTROL_HW_RST) && !(old & Sdw::CONTROL_HW_RST)) hwArmed = true;
                return;
            }
            case Sdw::MCP_CONFIG_UPDATE:
                if (v & Sdw::CONFIG_UPDATE_BIT) {
                    regs[o] = Sdw::CONFIG_UPDATE_BIT;
                    configPending = configUpdateLatency < 0 ? -1 : configUpdateLatency;
                    if (hwArmed) {   // the committed HW_RST issues the bus reset
                        hwArmed = false;
                        ++busResets;
                        // A part that was on the bus kept its supply: it leaves the
                        // bus until it enumerates again, keeps its vendor registers
                        // and reports DEVICE_NEWLY_ATTACHED and
                        // FUNCTION_HAS_BEEN_RESET without
                        // FUNCTION_NEEDS_INITIALIZATION (FUNC_STATUS 0x41, read on the
                        // Surface under Linux 7.4.0-rc3 after its resume's bus reset).
                        if (part.attached) {
                            part.attached = false;
                            part.regs[Sdw::sdcaCtl(4, 0, 0x10, 0)] |= busResetFunctionStatus;
                        }
                        hwPending = hwResetLatency < 0 ? -1 : hwResetLatency;
                        attachAt = clock + attachDelayUs;
                    }
                }
                return;
            case Sdw::MCP_INTSTAT: intstat &= ~(v & ~Sdw::INT_IRQ); return;
            case Sdw::MCP_SLAVE_INTSTAT0: slaveIntstat0 &= ~v; return;
            case Sdw::MCP_SLAVE_INTSTAT1: slaveIntstat1 &= ~v; return;
            default: break;
            }
            if (c >= Sdw::IP_OFFSET + Sdw::IP_MCP_CMD_BASE && c < Sdw::IP_OFFSET + Sdw::IP_MCP_CMD_BASE + 0x20) {
                if (v >> Sdw::CMD_SSP_TAG_SHIFT) { sspPending = true; sspWord = v; return; }
                respond(execute(v));
                return;
            }
        }
        regs[o] = v;
    }
    void write16(uint32_t o, uint16_t v) override {
        ++operations;
        touch(o);
        events.push_back({'M', 16, o, v});
        if (o == kSd + 0x12) { sdFmt = v; return; }
        if (o == kOutSd + 0x12) { out.fmt = v; return; }
        regs16[o] = v;
    }

    // --- the HDA capture stream ---------------------------------------------------
    bool streamIrq() const {
        auto it = regs.find(Sdw::HDA_INTCTL);
        const uint32_t intctl = it == regs.end() ? 0 : it->second;
        return (intctl & 1u) && (sdSts & sdCtl & 0x1c);
    }
    uint64_t framesAt(uint64_t t) const {
        if (!dmaRunning) return doneFrames;
        if (t > stallAtUs) t = stallAtUs;
        return t <= runStart ? baseFrames : baseFrames + (t - runStart) * 48 / 1000;
    }
    uint32_t position() const { return sdCbl ? uint32_t((framesAt(clock) * 16) % sdCbl) : 0; }
    uint64_t iocAt() const {
        if (!dmaRunning || !entryEnd || stallAtUs <= clock) return UINT64_MAX;
        const uint64_t need = entryEnd - baseFrames;
        const uint64_t t = runStart + (need * 1000 + 47) / 48;
        return t > stallAtUs ? UINT64_MAX : t;
    }
    uint8_t *dma(uint64_t device, uint32_t len) {
        if (!dmaCpu || device < dmaDevice || device + len > dmaDevice + dmaSize) return nullptr;
        return dmaCpu + (device - dmaDevice);
    }
    uint32_t le32(const uint8_t *b) const { return uint32_t(b[0]) | b[1] << 8 | b[2] << 16 | uint32_t(b[3]) << 24; }
    // The BDL entry I: {address, length, IOC}.
    bool entry(unsigned i, uint64_t &addr, uint32_t &len, bool &ioc) {
        uint8_t *e = dma((uint64_t(bdlpu) << 32 | bdlpl) + 16 * i, 16);
        if (!e) return false;
        addr = le32(e) | uint64_t(le32(e + 4)) << 32;
        len = le32(e + 8);
        ioc = le32(e + 12) & 1;
        return true;
    }
    uint64_t entryFramesBefore(unsigned i) {
        uint64_t f = 0, a; uint32_t l; bool ioc;
        for (unsigned k = 0; k < i && entry(k, a, l, ioc); ++k) f += l / 16;
        return f;
    }
    // The whole capture path of the A4 stage is set up (what the codec, the ports,
    // the PDI, PCMSyCM and the HDA stream need for samples to arrive).
    bool pathComplete() const {
        auto r32 = [this](uint32_t o) { auto it = regs.find(o); return it == regs.end() ? 0u : it->second; };
        auto r16 = [this](uint32_t o) { auto it = regs16.find(o); return it == regs16.end() ? uint16_t(0) : it->second; };
        const uint8_t b = masterBank;
        return part.attached && ((sdCtl >> 20) & 0xf) == 1 && sdFmt == 0x0033 &&
               r16(Sdw::shimBase(0) + Sdw::shimPcmsycm(3)) == (0x8000 | 1u << 8 | 3u << 4) &&
               r32(kCdns + Sdw::cdnsDpn(3, Sdw::CDNS_DPN_CH_EN, b)) == 0xf &&
               (r32(kCdns + Sdw::cdnsPdiConfig(3)) & 0xff1f) == (0xf00 | 3) &&
               (r32(kCdns + Sdw::CDNS_PORTCTRL + 3 * Sdw::CDNS_PORT_OFFSET) & Sdw::PORTCTRL_DIRN) &&
               part.reg(Sdw::dpn(8, Sdw::DPN_CHANNELEN, b)) == 3 && part.reg(Sdw::dpn(10, Sdw::DPN_CHANNELEN, b)) == 3 &&
               part.reg(kPde11Act) == 0 && !part.reg(kFu113M1) && !part.reg(kFu113M1 + 1) && !part.reg(kFu14M1) &&
               !part.reg(kFu14M1 + 1);
    }
    void startDma() {
        dmaRunning = true;
        runStart = clock;
        baseFrames = doneFrames;
        capAbsStart = clock * 48 / 1000;
        uint64_t a; uint32_t l; bool ioc;
        if (!entryEnd && entry(bdlIndex, a, l, ioc)) entryEnd = entryFramesBefore(bdlIndex) + l / 16;
    }
    void completeEntry() {
        uint64_t a; uint32_t l; bool ioc;
        if (!entry(bdlIndex, a, l, ioc)) { entryEnd = 0; return; }
        if (uint8_t *buf = dma(a, l)) {
            const bool on = pathComplete();
            const uint64_t first = entryEnd - l / 16;
            for (uint32_t f = 0; f < l / 16; ++f)
                for (unsigned ch = 0; ch < 4; ++ch) {
                    const uint64_t sample = first + f;
                    const int32_t a = amplitude[ch] + (sample < startupFrames ? startupAmplitude[ch] : 0);
                    int32_t s = on ? (sample % 48 < 24 ? a : -a) : 0;
                    const uint64_t abs = capAbsStart + (first + f - baseFrames);
                    if (on && abs >= kRoomLatency && abs - kRoomLatency < room.size())
                        s += int32_t(std::lround(room[abs - kRoomLatency] * coupling[ch]));
                    const uint32_t c = uint32_t(s) << 8;
                    std::memcpy(buf + f * 16 + ch * 4, &c, 4);
                    samplesWithSignal += on;
                }
        }
        if (ioc) { sdSts |= 0x04; ++iocs; }
        bdlIndex = bdlIndex + 1 > sdLvi ? 0 : bdlIndex + 1;
        if (entry(bdlIndex, a, l, ioc)) entryEnd += l / 16;
    }
    void writeCtl(uint32_t v) {
        sdSts &= uint8_t(~(v >> 24));   // the STS byte of a 32-bit write is write-1-to-clear
        const uint32_t ctl = v & 0x00ffffffu;
        if (ctl & 1u) {   // CRST: the stream resets
            dmaRunning = false;
            doneFrames = baseFrames = 0;
            bdlIndex = 0;
            entryEnd = 0;
            sdSts = 0;
        }
        const bool run = ctl & 2u;
        if (run && !dmaRunning && runPending < 0) {
            if (runLatency == 0) startDma();
            else runPending = runLatency;
        } else if (!run && dmaRunning) {
            doneFrames = framesAt(clock);
            dmaRunning = false;
        } else if (!run) {
            runPending = -1;
        }
        sdCtl = ctl & ~2u;
    }
    bool hwArmed = false;

    // --- the HDA playback stream (Audio A6) -------------------------------------------
    bool outIrq() const {
        auto it = regs.find(Sdw::HDA_INTCTL);
        const uint32_t intctl = it == regs.end() ? 0 : it->second;
        return (intctl & (1u << kIss)) && (out.sts & out.ctl & 0x1c);
    }
    uint64_t outFramesAt(uint64_t t) const {
        if (!out.running || !out.entryEnd) return out.done;
        return t <= out.runStart ? out.base : out.base + (t - out.runStart) * 48 / 1000;
    }
    uint32_t outPosition() const { return out.cbl ? uint32_t((outFramesAt(clock) * 8) % out.cbl) : 0; }
    uint64_t outIocAt() const {
        if (!out.running || !out.entryEnd) return UINT64_MAX;
        return out.runStart + ((out.entryEnd - out.base) * 1000 + 47) / 48;
    }
    bool outEntry(unsigned i, uint64_t &addr, uint32_t &len, bool &ioc) {
        uint8_t *e = dma((uint64_t(out.bdlpu) << 32 | out.bdlpl) + 16 * i, 16);
        if (!e) return false;
        addr = le32(e) | uint64_t(le32(e + 4)) << 32;
        len = le32(e + 8);
        ioc = le32(e + 12) & 1;
        return true;
    }
    uint16_t fu21Volume(unsigned ch) const {
        const uint32_t reg = Sdw::sdcaCtl(4, 0x03, 0x02, ch);
        return uint16_t(part.reg(reg | (1u << 13)) << 8 | part.reg(reg));
    }
    double fu21Db(unsigned ch) const { return int16_t(fu21Volume(ch)) / 256.0; }
    bool outRouteValid() const {
        const auto route = regs16.find(kSdwLosidv);
        const uint32_t tag = (out.ctl >> 20) & 0xf;
        return tag && route != regs16.end() && (route->second & (1u << tag));
    }
    // Everything the speaker path needs for a sample to reach SPOL/SPOR.
    bool speakerPath() const {
        auto r32 = [this](uint32_t o) { auto it = regs.find(o); return it == regs.end() ? 0u : it->second; };
        auto r16 = [this](uint32_t o) { auto it = regs16.find(o); return it == regs16.end() ? uint16_t(0) : it->second; };
        const uint8_t b = masterBank;
        return part.attached && outRouteValid() && ((out.ctl >> 20) & 0xf) == 1 && out.fmt == 0x0031 &&
               r16(Sdw::shimBase(0) + Sdw::shimPcmsycm(2)) == (1u << 8 | 1u << 4) &&
               r32(kCdns + Sdw::cdnsDpn(2, Sdw::CDNS_DPN_CH_EN, b)) == 0x3 &&
               !(r32(kCdns + Sdw::CDNS_PORTCTRL + 2 * Sdw::CDNS_PORT_OFFSET) & Sdw::PORTCTRL_DIRN) &&
               part.reg(Sdw::dpn(1, Sdw::DPN_CHANNELEN, b)) == 3 && part.reg(Sdw::sdcaCtl(4, 0x33, 0x10, 0)) == 0 &&
               !part.reg(Sdw::sdcaCtl(4, 0x03, 0x01, 1)) && !part.reg(Sdw::sdcaCtl(4, 0x03, 0x01, 2));
    }
    void startOutDma() {
        out.running = true;
        out.runStart = clock;
        out.base = out.done;
        out.absStart = clock * 48 / 1000;
        // RUN can read back while the coupled output has no link to drain its FIFO.
        if (!outRouteValid()) return;
        uint64_t a; uint32_t l; bool ioc;
        if (!out.entryEnd && outEntry(out.bdlIndex, a, l, ioc)) {
            uint64_t f = 0, a2; uint32_t l2; bool i2;
            for (unsigned k = 0; k < out.bdlIndex && outEntry(k, a2, l2, i2); ++k) f += l2 / 8;
            out.entryEnd = f + l / 8;
        }
    }
    // The entry just read by the DMA is played.
    void completeOutEntry() {
        uint64_t a; uint32_t l; bool ioc;
        if (!outEntry(out.bdlIndex, a, l, ioc)) { out.entryEnd = 0; return; }
        if (uint8_t *buf = dma(a, l)) {
            const bool on = speakerPath();
            const double db = fu21Db(1) > fu21Db(2) ? fu21Db(1) : fu21Db(2);
            const uint64_t first = out.entryEnd - l / 8;
            for (uint32_t f = 0; f < l / 8; ++f) {
                const int32_t s = int32_t(le32(buf + f * 8)) >> 8, s2 = int32_t(le32(buf + f * 8 + 4)) >> 8;
                if (!on) continue;
                playedSum += s;
                for (int32_t v : {s, s2})
                    if (std::abs(v) > maxPlayedPeak) maxPlayedPeak = std::abs(v);
                if (s) {
                    ++playedFrames;
                    if (db > maxPlayedDb) maxPlayedDb = db;
                }
                if ((s || s2) && (db > allowedDb || std::abs(s) > allowedPeak || std::abs(s2) > allowedPeak)) ++unsafeFrames;
                const uint64_t abs = out.absStart + (first + f - out.base);
                if (room.size() <= abs) room.resize(abs + 1, 0.0);
                room[abs] = s * std::pow(10.0, fu21Db(1) / 20.0);
            }
        }
        if (ioc && clock < outIocLostAtUs) { out.sts |= 0x04; ++out.iocs; }
        out.bdlIndex = out.bdlIndex + 1 > out.lvi ? 0 : out.bdlIndex + 1;
        if (outEntry(out.bdlIndex, a, l, ioc)) out.entryEnd += l / 8;
    }
    void writeOutCtl(uint32_t v) {
        out.sts &= uint8_t(~(v >> 24));
        const uint32_t ctl = v & 0x00ffffffu;
        if (ctl & 1u) {
            out.running = false;
            out.done = out.base = 0;
            out.bdlIndex = 0;
            out.entryEnd = 0;
            out.sts = 0;
        }
        const bool run = ctl & 2u;
        if (run && !out.running) startOutDma();
        else if (!run && out.running) { out.done = outFramesAt(clock); out.running = false; }
        out.ctl = ctl & ~2u;
    }

    // --- Delay ------------------------------------------------------------------
    void sleep(uint32_t minUs, uint32_t) override { ++sleeps; clock += minUs; }
    uint64_t nowUs() override { return clock; }
};

// Runs the interrupt path and the status work inside wait(), as the work loop
// and the thread call would while the caller sleeps on the command gate.
struct Exec : Executor {
    Model &m;
    SoundWireLink *link = nullptr;
    bool workPending = false;
    bool deferredPending = false;           // a StopScheduler's thread call
    std::function<void()> deferred;
    unsigned waits = 0, interrupts = 0;
    // The work loop cannot run the interrupt action before this time: another
    // thread holds the gate (an IOSleep under it), so a response is served late.
    uint64_t irqHeldUntil = 0;
    // The status work's thread call, entered by the interrupt, has not run before this time.
    uint64_t workHeldUntil = 0;
    explicit Exec(Model &model) : m(model) {}
    ~Exec() {
        if (!two.thread.joinable()) return;
        if (!two.finished) join();
        two.thread.join();
    }

    // One hardware event, interrupt or piece of another thread's work; false when
    // nothing is due.
    bool step() {
        if (m.processEvents()) return true;
        if (link && m.irqLine() && m.clock >= irqHeldUntil) {
            ++interrupts;
            if (link->primary()) link->thread();
            return true;
        }
        // The other threads (the status work, a stop's thread call) run under
        // the gate a wait releases; one that needs the bus while a message is
        // on it blocks on the message lock, so it runs when that message is
        // done (complete, below), not inside its wait.
        if (link && link->messageBusy()) return false;
        if (link && workPending && m.clock >= workHeldUntil) {
            workPending = false;
            link->statusWork();
            return true;
        }
        if (deferredPending && deferred) {
            deferredPending = false;
            deferred();
            return true;
        }
        return false;
    }
    void pump() {
        while (step()) {}
    }
    uint64_t nextEvent() const {
        uint64_t next = m.nextEvent();
        if (m.clock < irqHeldUntil && irqHeldUntil < next) next = irqHeldUntil;
        if (workPending && m.clock < workHeldUntil && workHeldUntil < next) next = workHeldUntil;
        return next;
    }
    // A thread that needs neither the gate nor the work loop (a test sets it):
    // it runs whenever a wait is about to serve the clock's new time.
    std::function<void()> independent;
    bool wait(Completion &c, uint32_t timeoutUs) override {
        ++waits;
        const uint64_t deadline = m.clock + timeoutUs;
        if (two.body && !two.finished) return waitTwo(c, deadline);
        if (c.done) return true;   // GateExecutor::wait: no sleep, the gate stays held
        for (;;) {
            if (independent) independent();
            pump();
            if (c.done) return true;
            if (m.clock >= deadline) return false;
            const uint64_t next = nextEvent();
            m.clock = next < deadline ? next : deadline;
        }
    }
    // Another thread that takes the gate between two messages (a test sets it).
    std::function<void()> betweenMessages;
    void complete(Completion &c) override {
        c.done = true;
        if (two.body && !two.finished) return;      // the completing thread keeps the gate
        if (link && &c == &link->messageFree()) {   // the message lock is free: a blocked thread's turn
            if (betweenMessages) betweenMessages();
            pump();
        }
    }
    void scheduleStatusWork() override { workPending = true; }

    // --- a second thread on the gate ---------------------------------------------
    // `deferred` and `betweenMessages` run another thread's work as a nested call,
    // so that thread can never sleep until the one below it on the stack lets go
    // of a lock. second() is a real thread: it enters the gate at the first wait
    // of the first thread where WHEN holds. From then on one of the two runs and
    // the other sleeps in wait (commandSleep), as under the command gate: a wait
    // with its completion already done returns at once, a thread that can run
    // takes the gate before the next hardware event, and complete() only marks
    // the completion.
    void second(std::function<void()> body, std::function<bool()> when = nullptr) {
        two.body = std::move(body);
        two.when = std::move(when);
    }
    // The first thread leaves the gate until the second has finished.
    void join() {
        two.first = Sleeper();
        while (!two.finished) runOther();
    }
    bool secondFinished() const { return two.finished; }

private:
    struct Sleeper {
        Completion *c = nullptr;   // null: not in a wait
        uint64_t deadline = 0;
    };
    struct Two {
        std::function<void()> body;
        std::function<bool()> when;
        std::thread thread;
        std::mutex mu;
        std::condition_variable cv;
        bool secondRuns = false;   // which of the two has the gate
        bool started = false, finished = false;
        Sleeper first, own;
    } two;
    static bool &onSecond() {
        thread_local bool second = false;
        return second;
    }
    bool ready(const Sleeper &s) const { return s.c && (s.c->done || m.clock >= s.deadline); }
    bool otherReady() {
        if (onSecond()) return ready(two.first);
        if (two.finished) return false;
        return two.started ? ready(two.own) : (!two.when || two.when());
    }
    void runOther() {
        std::unique_lock<std::mutex> lock(two.mu);
        const bool toSecond = !onSecond();
        two.secondRuns = toSecond;
        if (toSecond && !two.started) {
            two.started = true;
            two.thread = std::thread([this] {
                onSecond() = true;
                { std::lock_guard<std::mutex> entered(two.mu); }
                two.body();
                std::lock_guard<std::mutex> done(two.mu);
                two.finished = true;
                two.secondRuns = false;
                two.cv.notify_all();
            });
        } else {
            two.cv.notify_all();
        }
        two.cv.wait(lock, [&] { return two.secondRuns != toSecond; });
    }
    bool waitTwo(Completion &c, uint64_t deadline) {
        if (c.done) return true;   // as GateExecutor::wait
        Sleeper &me = onSecond() ? two.own : two.first;
        for (;;) {
            me.c = &c;
            me.deadline = deadline;
            if (c.done || m.clock >= deadline) break;
            if (otherReady()) {
                runOther();
                continue;
            }
            if (step()) continue;
            uint64_t next = nextEvent();
            if (deadline < next) next = deadline;
            const Sleeper &other = onSecond() ? two.first : two.own;
            if (other.c && other.deadline < next) next = other.deadline;
            if (next > 3600ull * 1000 * 1000) {   // two threads waiting for each other for an hour
                std::fprintf(stderr, "SdwModel::Exec: both threads sleep and nothing is due\n");
                std::abort();
            }
            m.clock = next;
        }
        me.c = nullptr;
        return c.done;
    }
};

struct Rig {
    Model m;
    Exec x{m};
    ControllerReport hda = controller();
    LinkProperties props = linkProperties();
    SoundWireLink link{m, m, x, hda, 0, props};
    Rig() { x.link = &link; }
    // What the kext passes for both RT1320 entries on the Surface: its DSDT gives
    // SWRA and SWRB "mipi-sdw-simplified-clockstopprepare-sm-supported" = 1, and
    // rt1320_read_prop sets wake_capable 0 and clk_stop_timeout 64. A test of the
    // full ClockStopPrepare sequence clears simple before acpi().
    ClockStopProps clockStop{true, false, 64};
    void acpi() { link.addPeripheral(adr(0), clockStop); link.addPeripheral(adr(1), clockStop); }
};

}  // namespace SdwModel
