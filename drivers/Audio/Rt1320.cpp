// SPDX-License-Identifier: BSD-3-Clause
// RT1320 codec driver part of the Audio stages; line references are to Linux v7.3
// sound/soc/codecs/rt1320-sdw.c.
#include "Rt1320.hpp"
#include "AudioBuild.hpp"

namespace BigSurfAudio {
namespace Rt1320 {

const char *statusName(AmpStatus s) {
    switch (s) {
    case AmpStatus::NotRun: return "not-run";
    case AmpStatus::Ok: return "ok";
    case AmpStatus::IdentityFailed: return "identity-failed";
    case AmpStatus::UnknownDevice: return "unknown-device";
    case AmpStatus::NoTable: return "no-table";
    case AmpStatus::SiliconMismatch: return "silicon-mismatch";
    case AmpStatus::NotPs3: return "pde23-not-ps3";
    case AmpStatus::NoMcuPatch: return "no-mcu-patch";
    case AmpStatus::McuNotReady: return "mcu-not-ready";
    case AmpStatus::NotMuted: return "fu21-not-muted";
    case AmpStatus::Ps0Failed: return "pde23-never-ps0";
    case AmpStatus::Ps3Failed: return "pde23-never-ps3";
    case AmpStatus::WriteFailed: return "write-failed";
    case AmpStatus::StatusWriteFailed: return "status-write-failed";
    case AmpStatus::AmpNotInitialized: return "amplifier-not-initialized";
    }
    return "unknown";
}

namespace {
bool lastWrite(const InitSequence &s, size_t i) {
    const uint32_t a = s.address(i);
    for (size_t j = i + 1, n = s.count(); j < n; ++j)
        if (s.address(j) == a) return false;
    return true;
}
bool inPatchWindow(uint32_t a) { return a >= kMcuPatchFirst && a <= kMcuPatchLast; }
uint64_t fnv(uint64_t h, uint32_t addr, uint8_t value) {
    const uint8_t bytes[5] = {uint8_t(addr), uint8_t(addr >> 8), uint8_t(addr >> 16), uint8_t(addr >> 24), value};
    for (uint8_t b : bytes) h = (h ^ b) * 1099511628211ull;
    return h;
}
constexpr uint64_t kFnvBasis = 1469598103934665603ull;
}  // namespace

InitSequence initSequence(const InitTable &acpi, bool vc) {
    InitSequence s;
    if (!vc) {
        s.patch = acpi;
        return s;
    }
    size_t first = 0, n = 0;
    while (first < acpi.count && !inPatchWindow(acpi.address(first))) ++first;
    while (first + n < acpi.count && inPatchWindow(acpi.address(first + n))) ++n;
    if (!n) return s;
    s.before = kVcPresetVendor;
    s.beforeCount = kVcPresetVendorCount;
    s.patch.data = acpi.data + first * 5;   // InitTable entries are 5 bytes: __le32 address, value
    s.patch.count = n;
    s.after = kVcPresetMailbox;
    s.afterCount = kVcPresetMailboxCount;
    return s;
}

uint64_t tableHash(const InitSequence &s) {
    uint64_t h = kFnvBasis;
    for (size_t i = 0, n = s.count(); i < n; ++i)
        if (lastWrite(s, i)) h = fnv(h, s.address(i), s.value(i));
    return h;
}

uint64_t comparedHash(const InitSequence &s) {
    uint64_t h = kFnvBasis;
    for (size_t i = 0, n = s.count(); i < n; ++i)
        if (lastWrite(s, i) && readbackExcluded(s.address(i)) == Excluded::No) h = fnv(h, s.address(i), s.value(i));
    return h;
}

bool Driver::sequenceFor(const Peripheral &p, InitSequence &s) const {
    const InitTable *t = p.id.classId < 2 ? tables_[p.id.classId] : nullptr;
    if (!t || !t->count) return false;
    s = initSequence(*t, p.id.classId == 1);
    return true;
}

// rt1320_update_status (:2535-2552)
void Driver::updateStatus(Peripheral &p, SlaveStatus status) {
    if (status == SlaveStatus::Unattached) {
        const bool was = hwInit_;
        if (hwInit_) ++id_.detaches;
        hwInit_ = false;
        if (was && listener_) listener_->detached();
        if (was && captureListener_) captureListener_->detached();
        if (was) amp_.withdrawn = true;
    }
    if (hwInit_ || status != SlaveStatus::Attached) return;
    ++id_.attaches;
    // Finish any deferred mid-stream mute and PS3 before identify or kVcResync
    // touches a part that lost sync without losing power.
    if (listener_) listener_->reattached(p);
    if (captureListener_) captureListener_->reattached(p);
    identify(p);
    // rt1320_io_init reads FUNC_STATUS on every attach (:2468-2469) and goes by
    // FUNCTION_NEEDS_INITIALIZATION (:2473). An amplifier init below clears this
    // when its write-back is acknowledged.
    needsInit_ = id_.status != Xfer::Ok || (id_.functionStatus & kFunctionNeedsInitialization);
    const bool ampTables = tables_[0] || tables_[1];
    bool inited = false;
    const unsigned ampAttempts = amp_.attempts;
    // rt1320_dev_resume returns before its regcache_sync while first_hw_init is
    // clear (:3648-3649): an attach before the first completed init is initial
    // bring-up, and every attach after it is a resume.
    const bool resumed = firstHwInit_;
    // Linux reruns the whole preset on every attach that finds
    // FUNCTION_NEEDS_INITIALIZATION (:2473), whether after runtime clock-stop,
    // an idle SoundWire detach or S4 restore. Until re-initialisation or
    // verification and kVcResync succeed, amp_.withdrawn refuses stream start.
    const bool lost = resumed && id_.status == Xfer::Ok && (id_.functionStatus & kFunctionNeedsInitialization);
    if (ampTables && !resumed) {
        initAmplifier(p);
        amp_.withdrawn = amp_.status != AmpStatus::Ok;
        inited = true;
    } else if (ampTables) {
        amp_.withdrawn = true;
        const unsigned reinits = amp_.reinits;
        if (lost) {
            initAmplifier(p);
            amp_.rewritten = true;
            amp_.withdrawn = amp_.status != AmpStatus::Ok;
            inited = true;
        } else {
            // Not lost: the sequence is not written again; verify FUNC_STATUS and the analog tail.
            amp_.rewritten = false;
            if (amp_.status == AmpStatus::Ok) verifyAmplifier(p);
        }
        amp_.reinits = reinits + 1;
    }
    // Audio A4: the SmartMic table, written at initial bring-up and on
    // every re-attach that lost initialization. It follows the amplifier's init:
    // eight of its writes are the analog registers Linux's one preset writes after
    // everything of the amplifier (rt1320-sdw.c:245-253), and capture then runs on
    // a part whose amplifier function is initialised, the preset's PS0 phase
    // (:207-254) included. When the amplifier is not ready or identity failed,
    // the SmartMic table is not written and capture stays refused.
    if ((micTables_[0] || micTables_[1]) && (!mic_.attempts || !resumed || lost || needsInit_)) {
        initMic(p, ampTables && !amplifierReady());
        inited = true;
        // The SmartMic table's writes reach a VC part whose MCU runs: the MCU's
        // ready flag after them, for the report.
        uint8_t v = 0;
        if (BIGSURF_AUDIO_DIAGNOSTICS && ampTables && amp_.vc && mic_.status == AmpStatus::Ok &&
            link_.read(p, kKr0IntReady, v) == Xfer::Ok) {
            amp_.kr0AfterMicRead = true;
            amp_.kr0AfterMic = v;
        }
    }
    // The regcache_sync of rt1320_dev_resume (:3656) on a VC part: every attach
    // after the first completed init (resumeAfterInit, an idle detach, Audio A8's
    // restore) ends with the rewrite of Linux's cached registers (kVcResync),
    // whether or not rt1320_io_init wrote the preset again above. It is
    // this attach's last write to the part, as Linux's sync is the last before
    // hw_params. PDE23 and the FU21 mutes are as this attach last read them: the
    // init's closing reads when it ran one, and otherwise identify's, both taken
    // after the reset.
    bool resynced = false;
    if (resumed && amp_.vc && amplifierReady() && id_.status == Xfer::Ok) {
        const bool initRan = amp_.attempts != ampAttempts;
        resyncAfterResume(p, initRan ? amp_.pde23After : id_.pde23Actual, initRan ? amp_.fu21Mute : id_.fu21Mute);
        resynced = true;
    }
    // Audio A5: what the analog registers hold once this attach's writes
    // are through, PDE23 at PS3.
    const bool wrote = inited || resynced;
    if (BIGSURF_AUDIO_DIAGNOSTICS && wrote && id_.status == Xfer::Ok && id_.devId == kDevId)
        amp_.analogAfterInit = readAnalog(p);
    // The register dump in the same state. It is the attach's last bus
    // traffic, so it shows what every write above left. A first init that Linux's
    // suspend and resume follow (resumeAfterInit) leaves it to the attach after
    // them, whose sync is the last write.
    const bool resumeFollows = !resumed && resumeWanted();
    if (BIGSURF_AUDIO_DIAGNOSTICS && dumpEnabled_ && wrote && !resumeFollows && id_.status == Xfer::Ok &&
        id_.devId == kDevId) {
        dumpAfterInit_.restart(true);
        dumpStep(p, dumpAfterInit_, kDumpCount);
    }
    if (!firstHwInit_ && (ampTables ? amplifierReady() : id_.status == Xfer::Ok)) firstHwInit_ = true;
    hwInit_ = true;
}

// The reads of rt1320_io_init (:2441-2470). The HV device-ID reads of :2449-2453
// go through rt1320_pr_read (:1244-1266), which writes 0xc480-0xc487 to run an
// indirect read; their result only selects an RT1321 variant (:2455-2464), so
// this read-only stage does not issue them. The PDE23 and FU21 mute reads are
// this driver's: they are the state the later stages must find unchanged.
void Driver::identify(Peripheral &p) {
    Xfer first = Xfer::Ok;
    auto note = [&first](Xfer r) { if (first == Xfer::Ok && r != Xfer::Ok) first = r; return r == Xfer::Ok; };
    uint8_t v = 0;
    if (!versionRead_) {   // version_id < 0 (:2441)
        if (note(link_.read(p, kDevVersionId1, v))) id_.version = v;
        uint8_t hi = 0, lo = 0;
        const bool okHi = note(link_.read(p, kDevId0, hi));
        const bool okLo = note(link_.read(p, kDevId1, lo));
        if (okHi && okLo) id_.devId = uint16_t(hi << 8 | lo);
        versionRead_ = first == Xfer::Ok;
    }
    if (note(link_.read(p, kFunctionStatus, v))) id_.functionStatus = v;   // :2468-2470
    if (note(link_.read(p, kPde23Actual, v))) id_.pde23Actual = v;
    if (note(link_.read(p, kFu21Mute1, v))) id_.fu21Mute[0] = v;
    if (note(link_.read(p, kFu21Mute2, v))) id_.fu21Mute[1] = v;
    id_.status = first;
    id_.done = true;
}

// Audio A4: the SmartMic function's ACPI init table (SDCA "initialization table",
// sdca_functions.c:208-252) for the enumerated class, in table order. Linux's
// RT1320 driver writes the same vendor registers as part of its built-in preset
// (rt1320_blind_write, rt1320-sdw.c); FUNC_STATUS of AF02 is read without being
// written back.
//
// On VC silicon the amplifier's preset ran first and its MCU is running
// (updateStatus calls this after initAmplifier and passes ampFailed otherwise).
// The table's entries for 0xc003 and 0xd487 are then left out, as
// vcWrittenBeforeMcuOnly describes: Linux writes those two only ahead of the MCU
// start, and the preset already left in them the values the table carries last
// (0xc0, 0x3b). Written after the start, the 0xd487 0x0b, 0x3b pair and 0xc003
// are writes no Linux boot or resume makes. With them this machine's SAPU 29
// answered ProtectionStatus 2 at the stream's PS0 read where Linux reads 3;
// that the three writes are the cause is not established. The table's
// other entries are registers Linux's resume also writes again
// (regcache_sync, :3656), with the values the preset gave them.
void Driver::initMic(Peripheral &p, bool ampFailed) {
    const unsigned attempts = mic_.attempts;
    mic_ = MicInitReport();
    mic_.attempts = attempts + 1;
    mic_.classId = p.id.classId;
    if (ampFailed) { mic_.status = AmpStatus::AmpNotInitialized; return; }
    if (id_.status != Xfer::Ok) { mic_.status = AmpStatus::IdentityFailed; return; }
    if (id_.devId != kDevId) { mic_.status = AmpStatus::UnknownDevice; return; }
    const InitTable *t = p.id.classId < 2 ? micTables_[p.id.classId] : nullptr;
    if (!t || !t->count) { mic_.status = AmpStatus::NoTable; return; }
    mic_.entries = t->count;
    mic_.tableHash = tableHash(initSequence(*t, false));
    for (size_t i = 0; i < t->count; ++i) {
        if (amp_.vc && vcWrittenBeforeMcuOnly(t->address(i))) {
            ++mic_.heldBack;
            continue;
        }
        const Xfer r = link_.write(p, t->address(i), t->value(i));
        if (r != Xfer::Ok) {
            mic_.status = AmpStatus::WriteFailed;
            mic_.failedIndex = i;
            mic_.failedAddress = t->address(i);
            mic_.failedResult = r;
            return;
        }
        ++mic_.written;
    }
    uint8_t v = 0;
    if (link_.read(p, kMicFunctionStatus, v) == Xfer::Ok) mic_.functionStatus = v;
    mic_.status = AmpStatus::Ok;
}

// The initialisation write of rt1320_io_init (:2472-2494): on VC silicon Linux's
// own preset with the MCU patch out of the ACPI table, its PS0 phase included
// (writeSequence, ps0Phase), on VA/VB the ACPI table (InitSequence). Linux picks
// the preset and the MCU patch by version_id (:2476-2479, :1797-1801); the ACPI
// table is picked by the class that enumerated, so the class must agree with the
// silicon: class 1 carries the VC patch, class 0 the VA/VB patch (Audio A0).
//
// Runs once per attach that needs it, from updateStatus, before the driver
// reports ready(): no stream, tone or control reaches the part while it runs.
//
// Speaker protection: PDE23 is read at PS3 before the first write. On VA/VB no
// write addresses PDE23 or FU21. On VC the preset itself takes PDE23 to PS0 and
// back to PS3, as Linux's does, with both FU21 mutes read as set first and never
// written, and with no SoundWire stream prepared; every outcome but Ok leaves
// the amplifier refused (amplifierReady).
void Driver::initAmplifier(Peripheral &p) {
    const unsigned attempts = amp_.attempts, verifies = amp_.verifies, verifyFailures = amp_.verifyFailures;
    amp_ = AmpReport();
    amp_.attempts = attempts + 1;
    amp_.verifies = verifies;
    amp_.verifyFailures = verifyFailures;
    const uint64_t start = delay_.nowUs();
    amp_.classId = p.id.classId;
    if (id_.status != Xfer::Ok) { amp_.status = AmpStatus::IdentityFailed; return; }
    if (id_.devId != kDevId) { amp_.status = AmpStatus::UnknownDevice; return; }
    InitSequence s;
    if (!sequenceFor(p, s)) { amp_.status = AmpStatus::NoTable; return; }
    amp_.vc = id_.version >= kVersionVC;
    if (amp_.vc != (p.id.classId == 1)) { amp_.status = AmpStatus::SiliconMismatch; return; }
    if (!s.count()) { amp_.status = AmpStatus::NoMcuPatch; return; }
    amp_.entries = s.count();
    if (BIGSURF_AUDIO_DIAGNOSTICS) {
        amp_.tableHash = tableHash(s);
        amp_.comparedHash = comparedHash(s);
    }
    amp_.functionStatusBefore = id_.functionStatus;
    // PDE23 is in PS3 before the first write. Linux does not read it here; it
    // relies on the PS3 default (:821-824).
    uint8_t v = 0;
    Xfer r = link_.read(p, kPde23Actual, v);
    if (r != Xfer::Ok) { amp_.status = AmpStatus::WriteFailed; amp_.failedResult = r; amp_.failedAddress = kPde23Actual; return; }
    amp_.pde23Before = v;
    if (v != 3) { amp_.status = AmpStatus::NotPs3; return; }
    amp_.status = writeSequence(p, s);
    if (amp_.status == AmpStatus::Ok) {
        // :2488-2490: FUNCTION_NEEDS_INITIALIZATION is write-1-to-clear.
        r = link_.write(p, kFunctionStatus, kFunctionNeedsInitialization);
        if (r != Xfer::Ok) {
            amp_.status = AmpStatus::StatusWriteFailed;
            amp_.failedResult = r;
            amp_.failedAddress = kFunctionStatus;
        } else {
            needsInit_ = false;
            if (BIGSURF_AUDIO_DIAGNOSTICS) readBack(p, s);
            // The preset's PS0 phase went in with the rest of it; PDE23 is back at PS3.
            if (amp_.vc) finishPs0(p);
        }
    }
    // Final state for the report; a peripheral that dropped off answers nothing
    // and comes back from its power-on defaults (PS3, muted).
    if (link_.read(p, kFunctionStatus, v) == Xfer::Ok) amp_.functionStatusAfter = v;
    if (link_.read(p, kKr0IntReady, v) == Xfer::Ok) amp_.kr0 = v;
    if (link_.read(p, kPde23Actual, v) == Xfer::Ok) amp_.pde23After = v;
    if (link_.read(p, kFu21Mute1, v) == Xfer::Ok) amp_.fu21Mute[0] = v;
    if (link_.read(p, kFu21Mute2, v) == Xfer::Ok) amp_.fu21Mute[1] = v;
    // Audio A5a: the amplifier's own protection readout once the sequence is in.
    if (amp_.status == AmpStatus::Ok) amp_.sapu = readProtection(link_, p);
    amp_.durationUs = delay_.nowUs() - start;
}

SapuReading readProtection(SoundWireLink &link, Peripheral &p) {
    SapuReading s;
    s.attempted = true;
    uint8_t mode = 0, status = 0;
    s.failedAddress = kSapuProtectionMode;
    s.result = link.read(p, kSapuProtectionMode, mode);
    if (s.result != Xfer::Ok) return s;
    s.failedAddress = kSapuProtectionStatus;
    s.result = link.read(p, kSapuProtectionStatus, status);
    if (s.result != Xfer::Ok) return s;
    s.failedAddress = 0;
    s.valid = true;
    s.mode = mode;
    s.status = status;
    return s;
}

// rt1320_vc_preset (:2340-2374) and rt1320_vab_preset (:1855-1870): plain writes
// in sequence order, the MCU patch inline where the presets call
// rt1320_load_mcu_patch. On VC the MCU-ready wait follows the sequence's last
// write, where rt1320_vc_preset has it (before the PS0 request, :2353-2365), and
// the preset's PS0 phase follows the wait (ps0Phase), so an init that ends Ok
// has a running MCU and the whole preset; a stream waits on KR0_INT_READY again
// before its own PS0 request. Linux ignores regmap_write errors and only warns
// when the MCU is not ready; here either ends the init, because PDE23 must not
// leave PS3 for a part whose preset is incomplete and no stream may start from
// a partly written amplifier.
AmpStatus Driver::writeSequence(Peripheral &p, const InitSequence &s) {
    const size_t count = s.count();
    if (amp_.vc) amp_.mcuWaitIndex = count;
    for (size_t i = 0; i < count; ++i) {
        const RegValue e = s.entry(i);
        const Xfer r = link_.write(p, e.address, e.value);
        if (r != Xfer::Ok) {
            amp_.failedIndex = i;
            amp_.failedAddress = e.address;
            amp_.failedResult = r;
            return AmpStatus::WriteFailed;
        }
        ++amp_.written;
    }
    if (!amp_.vc) return AmpStatus::Ok;
    bool ready = false;
    for (unsigned retry = kKr0Retry; retry; --retry) {
        uint8_t v = 0;
        ++amp_.kr0Polls;
        const Xfer r = link_.read(p, kKr0IntReady, v);
        if (r != Xfer::Ok) {
            amp_.failedIndex = count;
            amp_.failedAddress = kKr0IntReady;
            amp_.failedResult = r;
            return AmpStatus::WriteFailed;
        }
        amp_.kr0 = v;
        if (v == kKr0Ready) { ready = true; break; }
        delay_.sleep(kKr0SleepMinUs, kKr0SleepMaxUs);
    }
    if (!ready) return AmpStatus::McuNotReady;
    uint8_t ps = 0;
    if (link_.read(p, kPde23Actual, ps) == Xfer::Ok) amp_.pde23AtMcu = ps;
    return ps0Phase(p);
}

// rt1320_pde_transition_delay (:1145-1167): reads PDE23's actual power state
// until it is the requested one, at most kPdeRetry times with Linux's sleep
// between reads. A read that is not answered counts as a poll.
bool Driver::pdeTransition(Peripheral &p, uint8_t state) {
    for (unsigned poll = 0; poll < kPdeRetry; ++poll) {
        uint8_t actual = 0xff;
        if (link_.read(p, kPde23Actual, actual) == Xfer::Ok && actual == state) return true;
        delay_.sleep(kPdeSleepMinUs, kPdeSleepMaxUs);
    }
    return false;
}

// The rest of rt1320_vc_preset once the MCU is ready (rt1320_vc_blind_write,
// :207-254), in Linux's order: PDE23 PS0 request and the wait for its actual
// state (:2367-2372), the MCU parameter block with 0xd540 and the nine analog
// registers (ps0Block), PDE23 PS3 request and its wait. The caller is
// writeSequence, in the attach's init; nothing else addresses the part.
//
// The block belongs here and not at a stream start. On this machine (RT1320 VC,
// class 1) the same block written by a stream start, which follows the
// FUNC_STATUS write-back and the SmartMic table, left SAPU 29 Protection_Status
// at 2; under Linux, which writes it here, the control reads 3. With the
// block here and the SmartMic table written whole after it, the stream's read
// still answered 2 on this machine; the playback gate accepts 2 and 3
// (Rt1320::protectionPlayable).
//
// Speaker protection. Linux's preset does not touch FU21 and relies on its reset
// state (muted, :818-819); here both mutes are read first and PDE23 leaves PS3
// only when both read 1, because this init has not written them and a powered
// output stage with a mute cleared is the state this phase must not create.
// They are not written. Once the PS0
// request went out, every path requests PS3 again and waits for it. Linux warns
// and writes on when PDE23 does not reach the requested state; here that ends
// the init, because the block is only Linux's sequence when it is written at
// PS0, and an amplifier that does not return to PS3 must not be reported ready.
AmpStatus Driver::ps0Phase(Peripheral &p) {
    const auto failed = [this](AmpStatus s, uint32_t address, Xfer r) {
        amp_.failedIndex = amp_.mcuWaitIndex;
        amp_.failedAddress = address;
        amp_.failedResult = r;
        return s;
    };
    for (unsigned c = 0; c < 2; ++c) {
        const uint32_t mute = c ? kFu21Mute2 : kFu21Mute1;
        uint8_t v = 0;
        const Xfer r = link_.read(p, mute, v);
        if (r != Xfer::Ok || v != 1) return failed(AmpStatus::NotMuted, mute, r);
    }
    AmpStatus status = AmpStatus::Ok;
    Xfer r = link_.write(p, kPde23Request, kPs0);
    if (r != Xfer::Ok) {
        status = failed(AmpStatus::Ps0Failed, kPde23Request, r);
    } else if (!pdeTransition(p, kPs0)) {
        status = failed(AmpStatus::Ps0Failed, kPde23Actual, Xfer::Ok);
    } else {
        amp_.ps0 = ps0Block(p);
        if (amp_.ps0.result != Xfer::Ok) status = failed(AmpStatus::WriteFailed, amp_.ps0.failedAddress, amp_.ps0.result);
    }
    r = link_.write(p, kPde23Request, kPs3);
    if (r != Xfer::Ok) {
        if (status == AmpStatus::Ok) status = failed(AmpStatus::Ps3Failed, kPde23Request, r);
    } else if (!pdeTransition(p, kPs3) && status == AmpStatus::Ok) {
        status = failed(AmpStatus::Ps3Failed, kPde23Actual, Xfer::Ok);
    }
    return status;
}

// Linux's first runtime suspend and resume of the part, which every Linux
// playback on this machine has behind it (kVcResync's header in Rt1320.hpp gives
// the Linux path). The bus goes into clock stop mode 0 (SoundWireLink::stopBus(true),
// Linux's sdw_intel_stop_bus(sdw, true)), the link is powered down and started
// again (resumeBusRuntime); the start ends in
// the bus reset of sdw_cdns_exit_reset, the part attaches again, and updateStatus
// runs for that attach as rt1320_io_init and rt1320_dev_resume do: FUNC_STATUS
// read, the preset and the SmartMic table again only when it shows
// FUNCTION_NEEDS_INITIALIZATION, FUNC_STATUS otherwise not written, then the
// rewrite (resyncAfterResume).
//
// The clock stop sends this part one message, the ClockStopNow broadcast to
// SCP_Ctrl: its _DSD marks it simplified on the Surface, so it gets no
// ClockStopPrepare. A clock stop that fails is followed by the same power-down
// and start, as in Linux (intel_stop_bus, intel_bus_common.c:214-220).
//
// A start that finds the controller's context kept (MCP_STAT still showing clock
// stop, which Linux expects only while another master of the power domain is
// active; this driver runs one link) leaves clock stop without a bus reset. The
// part then never detaches: no second attach runs, and kVcResync is not written.
//
// Speaker protection: the cycle starts only when the init's closing reads
// answered PDE23 PS3 and both FU21 mutes 1, no stream exists, and it writes no
// SDCA control: the clock stop's only writes are to SCP registers (SCP_Ctrl, and
// SCP_SystemCtrl for a part that is not simplified), and a part in clock stop
// mode 0 keeps its state. A bus reset returns PDE23 and FU21 to their reset state, PS3 and
// muted. A part that does not attach again leaves ready() false: nothing can
// power the amplifier.
bool Driver::resumeAfterInit(uint32_t timeoutUs) {
    if (!hwInit_ || !resumeWanted()) return hwInit_;
    resume_.attempted = true;
    if (amp_.pde23After != kPs3) {
        amp_.status = AmpStatus::NotPs3;
        return hwInit_;
    }
    for (unsigned c = 0; c < 2; ++c) {
        if (amp_.fu21Mute[c] == 1) continue;
        amp_.status = AmpStatus::NotMuted;
        amp_.failedAddress = c ? kFu21Mute2 : kFu21Mute1;
        return hwInit_;
    }
    const uint64_t start = delay_.nowUs();
    resume_.linkDown = link_.stopBus(true);
    // A link that did not report its power down is started all the same: the
    // start's own power-up and reset are what bring the bus back.
    resume_.linkUp = link_.resumeBusRuntime();
    resume_.clockStop = link_.clockStop();
    resume_.reattached = resume_.linkUp == LinkStatus::Ok && link_.waitForInitialization(timeoutUs);
    resume_.durationUs = delay_.nowUs() - start;
    return hwInit_;
}

// The regcache_sync of rt1320_dev_resume (:3656): kVcResync, one write each in
// ascending address order (the list's header in Rt1320.hpp derives it). The
// caller is updateStatus, at the end of an attach that followed a bus reset,
// before the driver reports ready(): the MCU runs, no stream is prepared and
// nothing else addresses the part. PDE23 and MUTE are that attach's readings of
// PDE23's actual state and the two FU21 mutes.
//
// Speaker protection: Linux syncs with PDE23 at PS3 and FU21 at its muted reset
// state and checks neither. Here the rewrite starts only when the attach read
// PS3 and both mutes 1; between those reads and this call the driver writes
// vendor registers only. It writes no SDCA control and no MCU memory: PDE23 stays
// at PS3 and FU21 muted throughout, and the list has neither the parameter block
// nor 0xd540, its load trigger. Linux ends its resume on a failed sync write and
// the stream does not open; here a failed write leaves the amplifier refused
// (amplifierReady) the same way.
void Driver::resyncAfterResume(Peripheral &p, uint8_t pde23, const uint8_t mute[2]) {
    amp_.resyncEntries = amp_.resyncWritten = 0;
    amp_.sapuAfterResync = SapuReading();
    if (pde23 != kPs3) {
        amp_.status = AmpStatus::NotPs3;
        amp_.withdrawn = true;
        return;
    }
    for (unsigned c = 0; c < 2; ++c) {
        if (mute[c] == 1) continue;
        amp_.status = AmpStatus::NotMuted;
        amp_.failedAddress = c ? kFu21Mute2 : kFu21Mute1;
        amp_.withdrawn = true;
        return;
    }
    amp_.resyncEntries = kVcResyncCount;
    for (size_t i = 0; i < kVcResyncCount; ++i) {
        const Xfer r = link_.write(p, kVcResync[i].address, kVcResync[i].value);
        if (r != Xfer::Ok) {
            amp_.status = AmpStatus::WriteFailed;
            amp_.failedIndex = amp_.entries + i;
            amp_.failedAddress = kVcResync[i].address;
            amp_.failedResult = r;
            amp_.withdrawn = true;
            return;
        }
        ++amp_.resyncWritten;
    }
    amp_.sapuAfterResync = readProtection(link_, p);
}

// Reads back each address's last written value. The addresses Linux's regmap
// would not compare (Rt1320Readback.hpp) are read and their differences listed,
// but they are neither counted as mismatches nor hashed; every other address is
// compared and hashed the way comparedHash hashes the sequence. Linux does not read
// the preset back (rt1320_vc_preset, :2340-2374: regmap_write at :2368 and no
// read but KR0_INT_READY's); this is a recorded reading and decides nothing.
Driver::Readback Driver::readSequence(Peripheral &p, const InitSequence &s) {
    Readback b;
    uint64_t h = kFnvBasis;
    for (size_t i = 0, n = s.count(); i < n; ++i) {
        if (!lastWrite(s, i)) continue;
        const RegValue e = s.entry(i);
        uint8_t v = 0;
        if (link_.read(p, e.address, v) != Xfer::Ok) return b;
        if (readbackExcluded(e.address) != Excluded::No) {
            ++b.excluded;
            if (v != e.value) b.excludedMismatches.add(i, e.address, e.value, v);
            continue;
        }
        ++b.compared;
        if (v != e.value) b.mismatches.add(i, e.address, e.value, v);
        h = fnv(h, e.address, v);
    }
    b.hash = h;
    b.complete = true;
    return b;
}

// Reads only, in analogReadoutEntry's order. A read that is not answered is
// recorded and the next address is still read; a timeout (500 ms: the bus is
// dead) ends the readout, the remaining addresses counted as failures.
AnalogReadout Driver::readAnalog(Peripheral &p) {
    AnalogReadout r;
    r.attempted = true;
    for (size_t i = 0; i < kAnalogReadoutCount; ++i) {
        const RegValue e = analogReadoutEntry(i);
        r.result[i] = link_.read(p, e.address, r.value[i]);
        if (r.result[i] == Xfer::Timeout) {
            for (size_t k = i; k < kAnalogReadoutCount; ++k) r.result[k] = Xfer::Timeout;
            r.failures += unsigned(kAnalogReadoutCount - i);
            break;
        }
        if (r.result[i] != Xfer::Ok) ++r.failures;
        else if (r.value[i] != e.value) ++r.differences;
    }
    return r;
}

void Driver::finishPs0(Peripheral &p) {
    amp_.ps0Done = true;
    if (BIGSURF_AUDIO_DIAGNOSTICS) amp_.analogAfterPs0 = readAnalog(p);
}

void Driver::readoutWhilePlaying(Peripheral &p) {
    if (!BIGSURF_AUDIO_DIAGNOSTICS) return;
    amp_.analogWhilePlaying = readAnalog(p);
    dumpWhilePlaying_.restart(dumpEnabled_);
}

void Driver::dumpWhilePlaying(Peripheral &p) {
    if (BIGSURF_AUDIO_DIAGNOSTICS && dumpWhilePlaying_.pending()) dumpStep(p, dumpWhilePlaying_, kDumpChunk);
}

// Reads the next budget addresses of d, in kDumpRanges' order, and writes
// nothing. A read that is not answered is counted and the dump goes on, as
// Linux's regmap dump prints XX and goes on; a timeout (500 ms: the bus is dead)
// ends the dump.
void Driver::dumpStep(Peripheral &p, RegisterDump &d, size_t budget) {
    for (; budget && d.next < kDumpCount; --budget, ++d.next) {
        const Xfer r = link_.read(p, dumpAddress(d.next), d.value[d.next]);
        if (r == Xfer::Timeout) {
            d.ended = true;
            return;
        }
        d.answered[d.next] = r == Xfer::Ok;
        if (r != Xfer::Ok) ++d.failures;
    }
}

Ps0Block Driver::writePs0Block(Peripheral &p) {
    if (!ps0PhaseNeeded()) {
        amp_.ps0 = Ps0Block();
        amp_.ps0.result = Xfer::Invalid;
    } else {
        amp_.ps0 = ps0Block(p);
    }
    return amp_.ps0;
}

// The tail of rt1320_vc_blind_write between its two PDE23 requests (:208-253):
// the MCU parameter block and 0xd540 (kVcPs0Parameters), then the nine analog
// registers (kVcAnalogTail). The caller holds PDE23 at PS0 with both FU21 mutes
// set. Linux ignores the result of each write; here a write that is not
// acknowledged ends the block and the caller requests PS3 (the init's ps0Phase;
// the speaker's PS0-only command through its stop path, which also mutes).
// Linux reads none of them back: the readback's differences
// are listed for the report, and only a read that is not answered (result) ends
// the block.
Ps0Block Driver::ps0Block(Peripheral &p) {
    Ps0Block b;
    const size_t base = amp_.mcuWaitIndex;   // Mismatch::index goes on from the init's sequence
    b.tableEntries = kVcPs0ParametersCount;
    b.entries = b.tableEntries + kVcAnalogTailCount;
    for (const RegValue &e : kVcPs0Parameters) {
        b.result = link_.write(p, e.address, e.value);
        if (b.result != Xfer::Ok) { b.failedAddress = e.address; return b; }
        ++b.written;
    }
    for (const RegValue &e : kVcAnalogTail) {
        b.result = link_.write(p, e.address, e.value);
        if (b.result != Xfer::Ok) { b.failedAddress = e.address; return b; }
        ++b.written;
        ++b.analogWritten;
    }
    for (size_t i = 0; i < kVcPs0ParametersCount; ++i) {
        const RegValue e = kVcPs0Parameters[i];
        uint8_t v = 0;
        b.result = link_.read(p, e.address, v);
        if (b.result != Xfer::Ok) { b.failedAddress = e.address; return b; }
        if (readbackExcluded(e.address) != Excluded::No) {
            ++b.excluded;
            if (v != e.value) b.excludedList.add(base + i, e.address, e.value, v);
            continue;
        }
        ++b.readCount;
        if (v != e.value) b.mismatchList.add(base + i, e.address, e.value, v);
    }
    for (size_t k = 0; k < kVcAnalogTailCount; ++k) {
        const RegValue e = kVcAnalogTail[k];
        uint8_t v = 0;
        b.result = link_.read(p, e.address, v);
        if (b.result != Xfer::Ok) { b.failedAddress = e.address; return b; }
        ++b.readCount;
        if (v != e.value) {
            b.mismatchList.add(base + kVcPs0ParametersCount + k, e.address, e.value, v);
            ++b.analogMismatches;
        }
    }
    b.mismatches = b.mismatchList.count;
    if (b.mismatches) {
        b.failedAddress = b.mismatchList.item[0].address;
        b.mismatchValue = b.mismatchList.item[0].read;
    }
    b.complete = !b.mismatches;
    return b;
}

void Driver::readBack(Peripheral &p, const InitSequence &s) {
    const Readback b = readSequence(p, s);
    amp_.readbackCount = b.compared;
    amp_.readbackExcluded = b.excluded;
    amp_.readbackMismatches = b.mismatches.count;
    amp_.readbackList = b.mismatches;
    amp_.readbackExcludedList = b.excludedMismatches;
    if (b.mismatches.count) {
        amp_.firstMismatchIndex = b.mismatches.item[0].index;
        amp_.firstMismatchAddress = b.mismatches.item[0].address;
        amp_.firstMismatchValue = b.mismatches.item[0].read;
    }
    if (!b.complete) return;
    amp_.readbackHash = b.hash;
    amp_.readbackComplete = true;
}

// Audio A7: checks an attach that did not rewrite the preset, and runs
// before a legacy Speaker stopped by a fault or detach powers again. In
// diagnostics builds the init sequence's addresses are read back and the
// differences listed, for the report: the part does not read back every register
// as written, and Linux compares none (its preset is regmap_write only, :2368).
// The part holds the preset when the last attach read FUNC_STATUS cleanly without
// FUNCTION_NEEDS_INITIALIZATION, Linux's one condition for writing it again
// (:2468-2473). Once the preset's PS0 phase is done its nine analog registers are
// read as well and their differences from Linux's values counted, for the report
// (Linux's regmap_write, :245-253, is never followed by a read). A read of them
// that is not answered is a bus error and withdraws the amplifier.
bool Driver::verifyAmplifier(Peripheral &p) {
    InitSequence s;
    ++amp_.verifies;
    bool ok = false;
    if (sequenceFor(p, s) && amp_.status == AmpStatus::Ok) {
        if (BIGSURF_AUDIO_DIAGNOSTICS) {
            const Readback b = readSequence(p, s);
            amp_.verifyHash = b.hash;
            amp_.verifyCount = b.compared;
            amp_.verifyExcluded = b.excluded;
            amp_.verifyMismatches = b.mismatches.count;
            amp_.verifyList = b.mismatches;
            amp_.verifyExcludedList = b.excludedMismatches;
            amp_.verifyFirstMismatchAddress = b.mismatches.count ? b.mismatches.item[0].address : 0;
            amp_.verifyFirstMismatchValue = b.mismatches.count ? b.mismatches.item[0].read : 0;
        }
        ok = !needsInit_;
        amp_.verifyAnalog = AnalogReadout();
        if (ok && amp_.ps0Done && ps0PhaseNeeded()) {
            amp_.verifyAnalog = readAnalog(p);
            ok = amp_.verifyAnalog.tailAnswered();
        }
    }
    amp_.withdrawn = !ok;
    if (!ok) ++amp_.verifyFailures;
    return ok;
}

}  // namespace Rt1320
}  // namespace BigSurfAudio
