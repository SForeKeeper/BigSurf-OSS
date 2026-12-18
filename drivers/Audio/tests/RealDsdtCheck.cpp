// SPDX-License-Identifier: BSD-3-Clause
// Local-only Audio A0 check: runs the production decoder on the static objects
// of a real DSDT (dumped by dsl_objects.py from a device-specific decompile that
// stays outside the tracked tree) and, given the linux-firmware patch blobs,
// compares each class's MCU-patch writes with the blob by content. Then (Audio
// A5) it runs the production A3 bring-up and amplifier init with each class's
// real AF04 table and the decoded link 0 properties against the SoundWire
// double: the writes, the MCU-ready wait position and the table hash the
// Surface run must report. Class 1's writes are Linux's VC preset with the real
// table's patch, compared entry for entry with the tests' copy of Linux's list,
// and after it the writes of Linux's first resume (its regcache_sync), worked
// out from Linux's readable and volatile tables.
//
// Usage: RealDsdtCheck OBJECTS SNDW_PATH [class0-blob class1-blob]
// Expected on this machine: SWRA AF04 3,199 writes, SWRB AF04 2,036 (1,904 of
// them the patch: the class-1 init writes 92 + 1,904), AF02 19 each.
#include "HostAcpi.hpp"
#include "LinuxVcPreset.hpp"
#include "SdwModel.hpp"
#include "../Rt1320.hpp"
#include <cstdio>
#include <fstream>
#include <sstream>

using namespace BigSurfAudio;
using namespace HostAcpi;

static std::string slurp(const char *path) {
    std::ifstream f(path, std::ios::binary);
    std::stringstream s;
    s << f.rdbuf();
    return s.str();
}

static uint64_t fnv(const InitTable &t) {
    uint64_t h = 1469598103934665603ull;
    for (size_t i = 0; i < t.count * 5; ++i) h = (h ^ t.data[i]) * 1099511628211ull;
    return h;
}

// The blob is 8-byte records, __le32 address and __le32 value (rt1320-sdw.c:1834-1851).
static void comparePatch(const InitTable &t, const char *blobPath, int &failures) {
    const std::string blob = slurp(blobPath);
    size_t first = SIZE_MAX, n = 0;
    for (size_t i = 0; i < t.count; ++i)
        if (t.address(i) >= 0x10007000 && t.address(i) <= 0x10007fff) { if (first == SIZE_MAX) first = i; ++n; }
    const size_t records = blob.size() / 8;
    size_t differ = SIZE_MAX;
    for (size_t r = 0; r < records && r < n && differ == SIZE_MAX; ++r) {
        auto le = [&](size_t at) {
            uint32_t v = 0;
            for (int k = 0; k < 4; ++k) v |= uint32_t(uint8_t(blob[at + k])) << (8 * k);
            return v;
        };
        if (le(r * 8) != t.address(first + r) || le(r * 8 + 4) != t.value(first + r)) differ = r;
    }
    const bool equal = blob.size() % 8 == 0 && records == n && differ == SIZE_MAX;
    std::printf("    patch window: %zu writes from entry %zu; blob %s %zu bytes %zu records: %s", n, first, blobPath,
                blob.size(), records, equal ? "equal\n" : "DIFFERENT");
    if (!equal) {
        ++failures;
        if (differ != SIZE_MAX) std::printf(" at record %zu (blob offset %zu)\n", differ, differ * 8);
        else std::printf(" in length\n");
    }
}

// The A5 init of one class against the double, with the DSDT's link properties,
// and the same peripheral's AF02 (SmartMic) table MIC after it, as the driver
// writes the two on the device.
static void runAmplifier(const LinkProperties &link0, uint64_t adr, const ClockStopProps &clockStop,
                         const InitTable &table, const InitTable &mic, int &failures) {
    using namespace SdwModel;
    const PeripheralAddress a = decodePeripheralAddress(adr);
    Model m;
    Exec x{m};
    ControllerReport hda = controller();
    SoundWireLink link{m, m, x, hda, 0, link0};
    x.link = &link;
    Rt1320::Driver codec{link, m};
    link.setDriver(&codec);
    link.addPeripheral(adr, clockStop);
    m.part.classId = a.classId;
    m.part.version = a.version;
    m.part.unique = a.unique;
    m.part.chipVersion = a.classId ? Rt1320::kVersionVC : Rt1320::kVersionVB;
    m.part.reset();
    const InitTable none;
    codec.setInitTables(a.classId == 0 ? &table : &none, a.classId == 1 ? &table : &none);
    codec.setMicTables(a.classId == 0 ? &mic : &none, a.classId == 1 ? &mic : &none);
    link.enableControllerInterrupts();
    const LinkStatus ls = link.startup();
    // The kext's start action: the first attach, then on VC silicon Linux's
    // suspend and resume (the bus reset, the second attach and the sync).
    const bool init = ls == LinkStatus::Ok && link.waitForInitialization(5000 * 1000) && codec.resumeAfterInit(5000 * 1000);
    const Rt1320::AmpReport &r = codec.amp();
    size_t sdca = 0, outside = 0;
    for (const Write &w : m.part.writes) {
        // FUNC_STATUS, and on class 1 the preset's PDE23 requests, whose order and
        // values the comparison with Linux's list below holds.
        if (w.addr & (1u << 30))
            sdca += w.addr != Rt1320::kFunctionStatus && !(a.classId == 1 && w.addr == Rt1320::kPde23Request);
    }
    for (size_t i = 0; i < table.count; ++i) {
        bool in = false;
        for (const AddressRange &w : Rt1320::kInitWindows) in |= table.address(i) >= w.first && table.address(i) <= w.last;
        outside += !in;
    }
    // Class 1: the writes are the whole of Linux's VC preset (the tests' own
    // copy), its PDE23 PS0 and PS3 requests and the PS0 phase between them
    // included, with this table's patch writes ahead of 0x3fc2bf83.
    //
    // The vendor writes after the preset are the AF02 table's. With the MCU
    // running, Linux writes a vendor register again only from the regcache_sync
    // of rt1320_dev_resume (rt1320-sdw.c:3656): a register the preset wrote, not
    // one its regmap holds volatile, with the value the preset wrote last. A
    // table entry that is no such write (0xd487 0x0b and 0x3b, 0xc003 0xc0 in
    // this DSDT) must stay off the bus.
    //
    // Then Linux's first runtime suspend and resume (Rt1320::Driver::
    // resumeAfterInit): a bus reset, after which the part enumerates a second
    // time and reports FUNC_STATUS 0x41, and the second attach's only vendor
    // writes, those of that regcache_sync (resyncAfterResume): the 85 registers
    // Linux v7.4-rc3 holds cached at its first resume, ascending. Everything before them lies before
    // the reset; nothing after it writes the preset, MCU memory or FUNC_STATUS.
    size_t notLinux = 0, afterPreset = 0, notResume = 0, notSync = 0, enumerations = 0, statusAfterReset = 0;
    if (a.classId == 1) {
        std::vector<LinuxVcPreset::Entry> linux;
        for (size_t i = 0; i < LinuxVcPreset::kCount; ++i) {
            if (LinuxVcPreset::kEntries[i].address == LinuxVcPreset::kPatchBefore)
                for (size_t k = 0; k < table.count; ++k)
                    if (table.address(k) >= 0x10007000 && table.address(k) <= 0x10007fff)
                        linux.push_back({table.address(k), table.value(k)});
            linux.push_back(LinuxVcPreset::kEntries[i]);
        }
        const std::vector<LinuxVcPreset::Entry> sync = LinuxVcPreset::resumeSync(linux);
        const Rt1320::MicInitReport &af02 = codec.mic();
        size_t k = 0;
        std::vector<Write> rewrite;
        for (const Write &w : m.part.writes) {
            enumerations += w.addr == Sdw::SCP_DEVNUMBER && w.dev == 0;
            statusAfterReset += enumerations == 2 && w.addr == Rt1320::kFunctionStatus;
            if (w.addr != LinuxVcPreset::kPde23 && (w.addr < 0xc000 || (w.addr & (1u << 30)))) continue;
            // The sync is all of the second attach's writes and nothing of the first's.
            notSync += (enumerations == 2) != (k >= linux.size() + af02.written);
            if (k < linux.size()) {
                notLinux += w.addr != linux[k].address || w.value != linux[k].value;
            } else if (afterPreset < af02.written) {
                bool presetValue = false;
                for (const LinuxVcPreset::Entry &e : linux)
                    if (e.address == w.addr) presetValue = e.value == w.value;
                notResume += !presetValue || !LinuxVcPreset::cached(w.addr);
                ++afterPreset;
            } else {
                rewrite.push_back(w);
            }
            ++k;
        }
        notLinux += k < linux.size();
        notSync += rewrite.size() != sync.size();
        for (size_t i = 0; i < rewrite.size() && i < sync.size(); ++i)
            notSync += rewrite[i].addr != sync[i].address || rewrite[i].value != sync[i].value;
        const Rt1320::ResumeReport &u = codec.resume();
        const bool reset = u.attempted && u.reattached && enumerations == 2 && !statusAfterReset &&
                           codec.identity().functionStatus == 0x41 && r.attempts == 1;
        std::printf("  A4 class 1 after the preset: %s written %zu held back %zu of %zu, not a Linux resume write %zu\n",
                    Rt1320::statusName(af02.status), af02.written, af02.heldBack, mic.count, notResume);
        std::printf("  class 1 bus reset after the preset: reattached %d, enumerations %zu, FUNC_STATUS %#x, FUNC_STATUS "
                    "writes after it %zu; sync written %zu/%zu, Linux regcache_sync %zu, differing %zu, SAPU29 after it read %d\n",
                    u.reattached, enumerations, codec.identity().functionStatus, statusAfterReset, r.resyncWritten,
                    r.resyncEntries, sync.size(), notSync, r.sapuAfterResync.valid);
        if (af02.status != Rt1320::AmpStatus::Ok || af02.written != afterPreset ||
            af02.written + af02.heldBack != mic.count || notResume)
            ++failures;
        // The clock stop before that reset, with the DSDT's property for this
        // peripheral: a simplified part gets the ClockStopNow broadcast and no
        // ClockStopPrepare.
        size_t clockStopNow = 0, prepareWrites = 0;
        for (const Write &w : m.part.writes) {
            clockStopNow += w.dev == Sdw::BROADCAST_DEV_NUM && w.addr == Sdw::SCP_CTRL && w.value == Sdw::SCP_CTRL_CLK_STP_NOW;
            prepareWrites += w.dev != Sdw::BROADCAST_DEV_NUM && w.addr == Sdw::SCP_SYSTEMCTRL;
        }
        std::printf("  class 1 clock stop before the reset: simplified %d, %s, ClockStopPrepare writes %zu, ClockStopNow "
                    "broadcasts %zu, context kept %d\n",
                    clockStop.simple, statusName(u.clockStop.status), prepareWrites, clockStopNow, u.clockStop.contextKept);
        if (!clockStop.simple || u.clockStop.status != LinkStatus::Ok || prepareWrites || clockStopNow != 1 ||
            u.clockStop.contextKept)
            ++failures;
        if (!reset || notSync || sync.size() != 85 || r.resyncWritten != sync.size() ||
            r.resyncEntries != sync.size() || !r.sapuAfterResync.valid)
            ++failures;
    }
    const Rt1320::InitSequence sequence = Rt1320::initSequence(table, a.classId == 1);
    std::printf("  A5 class %u: link %s init %d amp %s written %zu/%zu of table %zu mcu-wait %zu (after %#x) not-linux %zu "
                "kr0 polls %u readback %zu compared %zu excluded mismatches %zu table-hash %016llx "
                "compared-hash %016llx readback-hash %016llx "
                "PDE23 %u/%u/%u mute %u/%u func-status %#x->%#x commands %u sdca-writes %zu outside %zu %.1f ms\n",
                a.classId, statusName(ls), init, Rt1320::statusName(r.status), r.written, r.entries, table.count,
                r.mcuWaitIndex, r.mcuWaitIndex ? sequence.address(r.mcuWaitIndex - 1) : 0, notLinux,
                r.kr0Polls, r.readbackCount, r.readbackExcluded, r.readbackMismatches, (unsigned long long)r.tableHash,
                (unsigned long long)r.comparedHash, (unsigned long long)r.readbackHash, r.pde23Before, r.pde23AtMcu, r.pde23After, r.fu21Mute[0],
                r.fu21Mute[1], r.functionStatusBefore, r.functionStatusAfter, link.counters().commands, sdca, outside,
                r.durationUs / 1000.0);
    if (!init || r.status != Rt1320::AmpStatus::Ok || r.written != sequence.count() || r.readbackHash != r.comparedHash ||
        r.pde23After != 3 || r.fu21Mute[0] != 1 || r.fu21Mute[1] != 1 || sdca || outside || notLinux ||
        (a.classId == 1 && (!r.mcuWaitIndex || !r.ps0Done)))
        ++failures;
}

int main(int argc, char **argv) {
    if (argc != 3 && argc != 5) {
        std::fprintf(stderr, "usage: %s OBJECTS SNDW_PATH [class0-blob class1-blob]\n", argv[0]);
        return 2;
    }
    const std::string data = slurp(argv[1]);
    Stream stream(data);
    auto devices = stream.devices();
    if (!stream.ok) { std::fprintf(stderr, "bad object stream\n"); return 2; }
    const std::string sndw = argv[2];
    int failures = 0;

    Device &controllerDevice = devices.at(sndw);
    ControllerProperties c;
    AcpiStatus s = decodeController(controllerDevice.dsd(), controllerDevice.scope(), c);
    std::printf("SNDW: %s revision %#x manager-list %#x count %u link-mask %#x\n", statusName(s), c.revision,
                c.managerList, c.count, c.linkMask);
    if (s != AcpiStatus::Ok) ++failures;
    for (unsigned i = 0; i < kMaxLinks; ++i) {
        const LinkProperties &l = c.links[i];
        if (!(c.managerList & (1u << i))) continue;
        std::printf("  link %u: enabled %d quirk %#x ip-clock %u mclk %u max %u freqs %u [%u %u] frame %u %ux%u "
                    "dynamic %d err %u clock-stop %#x doais %u dods %u\n",
                    i, l.enabled, l.quirkMask, l.ipClock, l.mclkFreq, l.maxClockFreq, l.clockFreqCount,
                    l.clockFreqs[0], l.clockFreqs[1], l.defaultFrameRate, l.defaultRow, l.defaultCol,
                    l.dynamicFrame, l.errThreshold, l.clockStopModes, l.doais, l.dods);
    }

    struct Expect { const char *peripheral; uint8_t classId; size_t af02, af04; const char *blob; };
    const Expect expect[] = {{"SWRA", 0, 19, 3199, argc == 5 ? argv[3] : nullptr},
                             {"SWRB", 1, 19, 2036, argc == 5 ? argv[4] : nullptr}};
    for (const Expect &e : expect) {
        Device &p = devices.at(sndw + "." + e.peripheral);
        const PeripheralAddress a = decodePeripheralAddress(p.names.at("_ADR").integer);
        uint32_t revision = 0;
        s = decodePeripheralRevision(p.dsd(), revision);
        std::printf("%s: _ADR link %u version %u unique %u mfg %#x part %#x class %u; sdca revision %#x (%s)\n",
                    e.peripheral, a.link, a.version, a.unique, a.mfg, a.part, a.classId, revision, statusName(s));
        if (s != AcpiStatus::Ok || a.mfg != Rt1320::kManufacturer || a.part != Rt1320::kPart || a.classId != e.classId)
            ++failures;
        InitTable af02;   // decoded first; its bytes live in DEVICES
        for (const char *fn : {"AF02", "AF04"}) {
            Device &f = devices.at(sndw + "." + e.peripheral + "." + fn);
            FunctionProperties props;
            s = decodeFunction(f.names.at("_ADR").integer, f.dsd(), f.scope(), revision, Rt1320::kInitWindows,
                               Rt1320::kInitWindowCount, props);
            const size_t want = fn[3] == '2' ? e.af02 : e.af04;
            std::printf("  %s: %s function %u type %u init writes %zu (expected %zu) fnv %016llx\n", fn,
                        statusName(s), props.number, props.type, props.init.count, want,
                        (unsigned long long)fnv(props.init));
            if (s != AcpiStatus::Ok || props.init.count != want) ++failures;
            if (fn[3] == '4' && e.blob) comparePatch(props.init, e.blob, failures);
            if (fn[3] == '2') af02 = props.init;
            if (fn[3] == '4' && s == AcpiStatus::Ok)
                runAmplifier(c.links[0], p.names.at("_ADR").integer,
                             Rt1320::clockStopProps(decodePeripheralSimpleClockStop(p.dsd())), props.init, af02, failures);
        }
    }
    std::printf("%s\n", failures ? "FAIL" : "PASS");
    return failures ? 1 : 0;
}
