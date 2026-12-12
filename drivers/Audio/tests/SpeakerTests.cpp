// SPDX-License-Identifier: BSD-3-Clause
// Audio A6 host tests: the production speaker path (CS21, PDI 2 and PCMSyCM, the
// HDA playback stream, FU21 at the ceiling (-30 dB at level 0) and its MBQ readback, prepare,
// KR0, PDE23 PS0, the OT23 switches, trigger, the 2 s tone and its stop path)
// after the A3 bring-up, A5's table and A4's capture, against the SoundWire
// double with an HDA playback stream and a room that carries the speaker's
// output to the microphones. The model counts every non-zero frame that reaches
// the speaker and the FU21 gain it played at. Faults: an underrun, the stream
// interrupt lost, a detach mid-stream, a NAK at the PDE23 PS0 request, A5's
// readback hash not matching, a volume above the ceiling, a shutdown mid-tone.
// Audio A6b: the stage's start plays nothing; the tone is one command's, and a
// second command while it runs is refused.
#include "Check.hpp"
#include "LinuxVcPreset.hpp"
#include "SpeakerRig.hpp"
#include "../Stages.hpp"
#include <string>

using namespace BigSurfAudio;
using namespace SdwModel;
using namespace SpeakerRig;

TEST(stage_6_runs_every_step) {
    const StageEntry *a6 = stageFor(6);
    CHECK(a6 && std::string(a6->name) == "A6");
    CHECK(a6->steps == (kStepDiscovery | kStepEnumeration | kStepAmplifier | kStepCapture | kStepSpeaker));
    CHECK(!(stageFor(4)->steps & kStepSpeaker) && !(stageFor(3)->steps & kStepSpeaker));
}

TEST(fu21_ceiling_is_minus_30_db) {
    // rt1320_set_gain_put: 0 - (0x57 - step) * 0xc0 in Q7.8 dB.
    CHECK(Rt1320::fu21Value(kFu21CeilingStep) == 0xe200 && int16_t(0xe200) == -30 * 256);
    CHECK(Rt1320::fu21Value(0) == uint16_t(-0x57 * 0xc0));   // -65.25 dB
}

TEST(a6_tone_in_linux_order_with_the_volume_first) {
    A6 t;
    t.bringUp();
    CHECK(t.initialized && t.codec.amp().status == Rt1320::AmpStatus::Ok);
    CHECK(t.codec.amp().readbackHash == t.codec.amp().comparedHash && t.codec.mic().status == Rt1320::AmpStatus::Ok);
    const uint16_t otherTag = 1u << 6;
    t.m.regs16[kSdwLosidv] = otherTag;
    t.m.events.clear();
    CHECK(t.tone.run() == ToneResult::Played && t.tone.report().played == 1 && t.tone.report().refused == 0);
    const SpeakerReport &r = t.spk.report();
    const CaptureReport &c = t.cap.report();
    CHECK(r.status == SpeakerStatus::Stopped && r.stopReason == StopReason::Request && r.stopResult == Xfer::Ok);
    CHECK(c.status == CaptureStatus::Stopped && c.stopReason == StopReason::Request);
    CHECK(r.toneUs >= Spk::kToneUs + Spk::kToneTailUs && r.toneUs < Spk::kToneUs + Spk::kToneTailUs + Spk::kPollUs + 1000);
    CHECK(r.underruns == 0 && r.irqLost == 0 && r.periods > 80 && r.maxIrqGapUs < 30 * 1000);
    CHECK(r.volumeValue == 0xe200 && r.volumeRead[0] == 0xe200 && r.volumeRead[1] == 0xe200);
    CHECK(r.muteBefore[0] == 1 && r.muteBefore[1] == 1 && r.pde23Actual == 0 && r.kr0 == Rt1320::kKr0Ready);
    CHECK(r.pcmsycm == (1u << 8 | 1u << 4) && r.pcmsycmAfterStop == 0);
    // Linux order: CS21 (codec hw_params), LOSIDV and PCMSyCM (CPU DAI), the HDA stream (FE),
    // then the volume (MBQ high byte first, L then R) while PDE23 is PS3 and muted,
    // prepare, PDE23 PS0, the switches, the BE enable and the FE start.
    const size_t cs21 = t.find('P', Rt1320::kCs21Rate, Rt1320::kRate48000);
    const size_t route = t.find('M', kSdwLosidv, otherTag | (1u << Spk::kStreamTag));
    const size_t map = t.find('M', kPcmsycm2, 1u << 8 | 1u << 4);
    const size_t bdl = t.find('M', kOutSd + 0x18);
    // (The preset's PS0 phase is the amplifier init's; the start has one PS0 request, the stream's.)
    const size_t volLh = t.find('P', Rt1320::mbq(kVolL), 0xe2, bdl), volLl = t.find('P', kVolL, 0x00, bdl);
    const size_t volRh = t.find('P', Rt1320::mbq(kVolR), 0xe2, bdl), volRl = t.find('P', kVolR, 0x00, bdl);
    // This is the start's PS0.
    const size_t ps0 = t.find('P', Rt1320::kPde23Request, Rt1320::kPs0, volRl);
    const size_t unL = t.find('P', Rt1320::kFu21Mute1, 0), unR = t.find('P', Rt1320::kFu21Mute2, 0);
    const size_t run = t.find('M', kOutSd, 2, 0, 2);
    CHECK(t.codec.ps0Done() && r.ps0.runs == 0);
    CHECK(cs21 < route && route < map && map < bdl && bdl < volLh && volLh < volLl && volLl < volRh && volRh < volRl);
    CHECK(volRl < ps0 && ps0 < unL && unL < unR && unR < run && run != SIZE_MAX);
    // Nothing above the ceiling's level 0 ever played: FU21 never went above -30 dB
    // and no sample above -30 dBFS.
    CHECK(t.m.unsafeFrames == 0 && t.m.maxPlayedDb == -30.0 && r.level == 0 && r.ceilingStep == kFu21CeilingStep);
    CHECK(t.m.playedFrames > 90000 && t.m.playedFrames <= Spk::kToneFrames + 2 * Spk::kPeriodFrames);
    CHECK(r.toneFramesWritten == Spk::kToneFrames);
    // Audio A6a: every tone sample went through the high-pass (two biquads a frame,
    // from silence, no restart): 1 kHz passes at 0 dB, nothing reaches full scale,
    // and the mean of what was written and of what the speaker got is zero.
    const OutputStageReport &o = t.spk.output();
    CHECK(o.frames >= Spk::kToneFrames && o.samples == 2 * o.frames && o.restarts == 0 && o.saturated == 0);
    CHECK(o.inputMean(0) == 0 && std::abs(o.outputMean(0)) <= 1 && std::abs(o.outputMean(1)) <= 1);
    // The whole tone played, rise and fall included, 30 dB under its -20 dBFS: never
    // above -50 dBFS (26,527), mean zero.
    const int32_t peak = int32_t(std::lround(Spk::kToneAmplitude * 0.0316227766));
    CHECK(o.sampleLevel == 0 && t.m.maxPlayedPeak <= Spk::kToneCeiling / 31 && t.m.maxPlayedPeak >= peak - 1);
    CHECK(r.toneDmaPeak[0] >= unsigned(peak - 1) && r.toneDmaPeak[0] <= unsigned(peak + 1));
    CHECK(r.toneDmaPeak[0] == r.toneDmaPeak[1]);
    CHECK(r.toneBank < 2 && r.toneManagerChannels == 3 && r.toneDp1Channels == 3);
    CHECK(r.toneMutes[0] == 0 && r.toneMutes[1] == 0);
    CHECK(std::abs(t.m.playedSum) <= 2 * int64_t(t.m.playedFrames));
    // The stop: mute first, PDE23 PS3, the FE stopped, the ports off.
    const size_t muteL = t.find('P', Rt1320::kFu21Mute1, 1, run), ps3 = t.find('P', Rt1320::kPde23Request, Rt1320::kPs3, run);
    const size_t halt = t.find('M', kOutSd, 0, run, 2);
    CHECK(t.nextPeripheralWrite(run) == muteL && muteL < ps3 && ps3 < halt && halt != SIZE_MAX);
    const size_t unroute = t.find('M', kSdwLosidv, otherTag, halt);
    CHECK(halt < unroute && unroute < t.find('M', kPcmsycm2, 0, halt));
    CHECK(t.m.regs16[kSdwLosidv] == otherTag);
    CHECK(t.speakerOff() && r.pde23AfterStop == 3 && r.muteAfterStop[0] == 1 && r.muteAfterStop[1] == 1);
    CHECK(!r.forcedRelease && t.link.streamCount() == 0);
    // The 1 kHz level the capture heard: the room's left channel at -30 dB of
    // samples at -30 dB, x0.5 on the first two microphones, over a window a little
    // longer than the tone.
    const double expected = peak * 0.0316227766 * 0.5;
    CHECK(c.preToneFrames >= 47000 && c.toneFrames > Spk::kToneFrames);
    for (unsigned ch = 0; ch < 2; ++ch) {
        CHECK(c.preTone[ch] < 50);
        CHECK(c.tone[ch] > expected * 0.85 && c.tone[ch] < expected * 1.05 + 1);
        CHECK(c.tone[ch] >= 4 * c.preTone[ch] + 1);
    }
    CHECK(c.tone[2] > expected * 0.4 - 1 && c.tone[2] < expected * 0.55 + 1);
}

TEST(a6_startup_signal_is_separate_from_the_capture_only_baseline_and_tone) {
    A6 t;
    t.bringUp();
    t.m.startupFrames = 16000;
    t.m.startupAmplitude[2] = t.m.startupAmplitude[3] = 200000;
    CHECK(t.tone.run() == ToneResult::Played);
    const CaptureReport &c = t.cap.report();
    CHECK(c.startupToneFrames >= 47000 && c.preToneFrames >= 47000 && c.toneFrames > Spk::kToneFrames);
    CHECK(c.startupTone[2] > 80000 && c.startupTone[2] == c.startupTone[3]);
    CHECK(c.startupRms[2] > 110000 && c.startupRms[2] == c.startupRms[3]);
    CHECK(c.preTone[2] == 0 && c.preTone[3] == 0 && c.preToneRms[2] == 0 && c.preToneRms[3] == 0);
    CHECK(c.tone[2] > 150 && c.tone[2] < 230 && c.toneRms[2] > 100 && c.toneRms[2] < 170);
}

TEST(a6_duplex_keeps_both_capture_ports_and_separates_playback_slots) {
    A6 t;
    t.bringUp();
    CHECK(t.cap.start() == CaptureStatus::Running);
    const uint8_t bank = t.link.busParams().currBank;
    const auto manager = [&](unsigned port, uint32_t reg) { return t.m.regs[kCdns + Sdw::cdnsDpn(port, reg, bank)]; };
    const auto codec = [&](unsigned port, uint32_t reg) { return t.m.part.reg(Sdw::dpn(port, reg, bank)); };
    CHECK(manager(Cap::kPdi, Sdw::CDNS_DPN_HCTRL) == 0x23 && codec(10, Sdw::DPN_HCTRL) == 0x23);
    CHECK(t.spk.start() == SpeakerStatus::Running && t.link.busParams().currBank == bank);
    CHECK(manager(Cap::kPdi, Sdw::CDNS_DPN_CH_EN) == 0xf && manager(Spk::kPdi, Sdw::CDNS_DPN_CH_EN) == 3);
    CHECK(manager(Cap::kPdi, Sdw::CDNS_DPN_OFFSET_CTRL) == 1 && manager(Spk::kPdi, Sdw::CDNS_DPN_OFFSET_CTRL) == 97);
    CHECK(manager(Cap::kPdi, Sdw::CDNS_DPN_HCTRL) == 0x13 && manager(Spk::kPdi, Sdw::CDNS_DPN_HCTRL) == 0x13);
    CHECK(manager(Cap::kPdi, Sdw::CDNS_DPN_SAMPLE_CTRL) == 199 && manager(Spk::kPdi, Sdw::CDNS_DPN_SAMPLE_CTRL) == 199);
    for (const unsigned port : {8u, 10u, 1u}) {
        CHECK(codec(port, Sdw::DPN_OFFSETCTRL1) == (port == 8 ? 1 : port == 10 ? 49 : 97));
        CHECK(codec(port, Sdw::DPN_CHANNELEN) == 3 && codec(port, Sdw::DPN_HCTRL) == 0x13);
        CHECK(codec(port, Sdw::DPN_SAMPLECTRL1) == 199 && codec(port, Sdw::DPN_BLOCKCTRL1) == 23);
    }
    t.spk.stop(StopReason::Request);
    CHECK(t.link.busParams().currBank == bank);
    CHECK(manager(Cap::kPdi, Sdw::CDNS_DPN_HCTRL) == 0x23 && codec(10, Sdw::DPN_HCTRL) == 0x23);
    t.cap.stop(StopReason::Request);
}

// Audio A7a: the tone follows the ceiling. At level 40 the samples are at their
// own -20 dBFS and FU21 still at -30 dB; at the cap, level 74, FU21 is -4.5 dB.
TEST(the_tone_plays_at_the_ceiling_in_force) {
    A6 t;
    t.bringUp();
    CHECK(t.raiseTo(40) == 10 && t.spk.level() == 40 && t.spk.ceiling() == kFu21CeilingStep);
    CHECK(t.tone.run() == ToneResult::Played);
    CHECK(t.m.unsafeFrames == 0 && t.m.maxPlayedDb == -30.0 && t.spk.report().volumeValue == 0xe200);
    CHECK(t.m.maxPlayedPeak <= Spk::kToneCeiling && t.m.maxPlayedPeak >= Spk::kToneAmplitude);
    CHECK(t.spk.level() == 40);   // the tone's own end is a plain stop: the level stays
    CHECK(t.raiseTo(Level::kMax) == 9 && t.spk.level() == 74 && t.spk.ceiling() == 0x51);
    CHECK(t.tone.run() == ToneResult::Played);
    CHECK(t.m.unsafeFrames == 0 && t.m.maxPlayedDb == -4.5 && t.spk.report().volumeValue == 0xfb80);
    CHECK(t.m.maxPlayedPeak <= Spk::kToneCeiling && t.speakerOff());
}

TEST(speaker_operation_budget) {
    A6 t;
    t.bringUp();
    // One start-only read of manager channel enable and three paged codec reads
    // for DP1 channel enable and FU21 L/R mutes.
    constexpr unsigned routeCommands = 3 * 3;
    constexpr unsigned routeOps = 1 + 10 * routeCommands;
    // The first start after the init is a start like every other: the preset's PS0
    // phase was the init's.
    const unsigned f0 = t.m.commandCount, g0 = t.m.operations;
    CHECK(t.spk.start() == SpeakerStatus::Running);
    const unsigned first = t.m.commandCount - f0, firstOps = t.m.operations - g0;
    t.spk.stop(StopReason::Request);
    CHECK(t.spk.report().ps0.runs == 0 && t.codec.ps0Done());
    CHECK(first <= 99 + routeCommands && firstOps <= 1218 + routeOps);
    const unsigned c0 = t.m.commandCount, o0 = t.m.operations;
    CHECK(t.spk.start() == SpeakerStatus::Running);
    const unsigned c1 = t.m.commandCount, o1 = t.m.operations;
    Completion never;
    t.x.wait(never, 1000 * 1000);
    const unsigned periods = t.spk.report().periods, o2 = t.m.operations, c2 = t.m.commandCount;
    t.spk.stop(StopReason::Request);
    const unsigned c3 = t.m.commandCount, o3 = t.m.operations;
    // Start: 99 commands (CS21, 4 volume bytes and 4 read back, prepare, KR0, PDE23,
    // 2 switches, enable, with their page writes and bank switches); the tone sends
    // none; one refill costs 12 register operations; the stop 73 commands (with
    // the PDE23 readback that counts the stops reaching PS3) and the 6 of the two
    // SAPU 29 reads (Audio A5a). Start and stop each read, write and read back LOSIDV.
    CHECK(c1 - c0 <= 99 + routeCommands && o1 - o0 <= 1218 + routeOps);
    CHECK(periods >= 46 && c2 == c1 && o2 - o1 <= 12 * periods);
    CHECK(c3 - c2 <= 79 && o3 - o2 <= 957);
}

// Audio A5a: SAPU 29 is read once a second while the tone's stream runs and once
// after its stop: the 2.04 s tone has two readings and the one after the stop.
TEST(a5a_sapu29_is_read_during_the_tone_and_after_its_stop) {
    A6 t;
    t.bringUp();
    t.m.part.regs[Rt1320::kSapuProtectionMode] = 0x02;
    t.m.part.regs[Rt1320::kSapuProtectionStatus] = 0x01;
    CHECK(t.tone.run() == ToneResult::Played);
    const SpeakerReport &r = t.spk.report();
    CHECK(r.sapuStreaming.valid && r.sapuStreaming.mode == 0x02 && r.sapuStreaming.status == 0x01);
    CHECK(r.sapuAfterStop.valid && r.sapuAfterStop.mode == 0x02 && r.sapuAfterStop.status == 0x01);
    CHECK(r.sapuReads == 3 && r.sapuFailures == 0 && r.sapuModeSeen == 0x02 && r.sapuStatusSeen == 0x01);
    CHECK(r.stopReason == StopReason::Request && r.underruns == 0 && r.irqLost == 0 && t.speakerOff());
    // Reads only: neither control is ever written.
    CHECK(t.find('P', Rt1320::kSapuProtectionMode) == SIZE_MAX && t.find('P', Rt1320::kSapuProtectionStatus) == SIZE_MAX);
}

// A failed SAPU 29 read is counted and nothing else changes: the tone plays to its
// end, stops by request, and the ceiling and the fault state are untouched.
TEST(fault_sapu29_read_nak_leaves_the_stream_alone) {
    A6 good, t;
    good.bringUp();
    CHECK(good.tone.run() == ToneResult::Played);
    t.bringUp();
    t.m.nakAddress = Rt1320::kSapuProtectionStatus;
    CHECK(t.tone.run() == ToneResult::Played && t.tone.report().played == 1);
    const SpeakerReport &r = t.spk.report(), &g = good.spk.report();
    CHECK(r.sapuReads == 3 && r.sapuFailures == 3 && !r.sapuStreaming.valid && !r.sapuAfterStop.valid);
    CHECK(r.sapuAfterStop.result == Xfer::Nak && r.sapuAfterStop.failedAddress == Rt1320::kSapuProtectionStatus);
    CHECK(r.status == SpeakerStatus::Stopped && r.stopReason == StopReason::Request && r.stopResult == Xfer::Ok);
    CHECK(r.faults == 0 && !r.verifyPending && r.resets == g.resets && r.stopRetries == 0 && r.stopsNotSilent == 0);
    CHECK(r.periods == g.periods && r.underruns == 0 && r.irqLost == 0 && t.m.playedFrames == good.m.playedFrames);
    CHECK(t.speakerOff() && t.m.unsafeFrames == 0);
}

// bus->msg_lock: a second thread's access that becomes runnable while a message
// waits for its response goes out after that message, so a paged write reaches
// its own page and each caller reads its own response.
TEST(a_second_threads_access_waits_for_the_message_on_the_bus) {
    A6 t;
    t.bringUp();
    Peripheral *p = t.link.attached();
    CHECK(p != nullptr);
    if (!p) return;
    const uint32_t mine = Rt1320::kFu21Volume1, other = 0x1000db00;   // two pages
    t.m.part.regs[other] = 0x5a;
    const uint8_t before = t.m.part.reg(mine);
    uint8_t seen = 0;
    Xfer result = Xfer::Timeout;
    bool busyThen = false;
    t.x.deferred = [&] {
        busyThen = t.link.messageBusy();
        result = t.link.read(*p, other, seen);
    };
    t.x.deferredPending = true;   // runnable as soon as the first wait releases the gate
    const unsigned c0 = t.m.commandCount;
    CHECK(t.link.write(*p, mine, uint8_t(before ^ 0x12)) == Xfer::Ok);
    CHECK(t.m.part.reg(mine) == uint8_t(before ^ 0x12));   // on its own page
    CHECK(result == Xfer::Ok && seen == 0x5a && !busyThen && !t.link.messageBusy());
    CHECK(t.m.part.reg(other) == 0x5a && t.m.commandCount - c0 == 6);   // budget: 3 commands a paged access
}

TEST(fault_underrun_mutes_first_and_stops) {
    A6 t;
    t.bringUp();
    t.m.events.clear();
    CHECK(t.cap.start() == CaptureStatus::Running);
    CHECK(t.spk.start() == SpeakerStatus::Running);
    const size_t run = t.find('M', kOutSd, 2, 0, 2);
    t.m.outFifoAtUs = t.m.clock + 500 * 1000;
    const uint64_t fault = t.m.outFifoAtUs;
    t.spk.runTone();
    const SpeakerReport &r = t.spk.report();
    CHECK(r.stopReason == StopReason::Underrun && r.underruns == 1 && r.status == SpeakerStatus::Stopped);
    CHECK(r.toneUs >= 500 * 1000 && r.toneUs < 500 * 1000 + 1000);
    CHECK(t.nextPeripheralWrite(run) == t.find('P', Rt1320::kFu21Mute1, 1, run));
    CHECK(t.speakerOff() && t.m.unsafeFrames == 0 && t.m.playedFrames < (fault / 1000 + 30) * 48);
    t.cap.stop(StopReason::Request);
}

// The fault's stop runs on the stop thread call and waits on its transfers; the
// tone's loop wakes meanwhile and asks for its own plain stop. That stop joins
// the fault's: one stop path, the fault's reason, the fault counted, and the
// command reports a fault, not a played tone.
TEST(the_tones_own_stop_inside_a_faults_stop_keeps_the_fault) {
    A6 t;
    t.bringUp();
    bool fired = false;
    t.x.betweenMessages = [&] {
        if (fired || t.spk.streaming() || !t.spk.active() || t.spk.report().underruns == 0) return;
        fired = true;
        t.spk.stop(StopReason::Request);
    };
    t.m.outFifoAtUs = t.m.clock + Spk::kCaptureStartupUs + Spk::kPreToneUs + 500 * 1000;
    CHECK(t.tone.run() == ToneResult::Fault);
    t.x.betweenMessages = nullptr;
    const SpeakerReport &r = t.spk.report();
    CHECK(fired && r.stopReason == StopReason::Underrun && r.stops == 1 && r.stopsJoined == 1);
    CHECK(r.faults == 1 && r.verifyPending && t.speakerOff() && t.m.unsafeFrames == 0);
    CHECK(t.tone.report().played == 0 && t.tone.report().last == ToneResult::Fault);
}

TEST(fault_stream_interrupt_lost_stops_within_the_bound) {
    A6 t;
    t.bringUp();
    CHECK(t.cap.start() == CaptureStatus::Running);
    CHECK(t.spk.start() == SpeakerStatus::Running);
    const uint64_t t0 = t.m.clock;
    t.m.outIocLostAtUs = t0 + 300 * 1000;
    t.spk.runTone();
    const SpeakerReport &r = t.spk.report();
    CHECK(r.stopReason == StopReason::IrqLost && r.irqLost == 1);
    CHECK(r.toneUs > 300 * 1000 + Spk::kIrqLostUs - 25 * 1000 &&
          r.toneUs <= 300 * 1000 + Spk::kIrqLostUs + Spk::kPollUs + 1000);
    CHECK(t.speakerOff() && t.m.unsafeFrames == 0);
    t.cap.stop(StopReason::Request);
}

TEST(fault_detach_mid_stream_stops_both_streams) {
    A6 t;
    t.bringUp();
    CHECK(t.cap.start() == CaptureStatus::Running);
    CHECK(t.spk.start() == SpeakerStatus::Running);
    t.m.detachAtUs = t.m.clock + 400 * 1000;
    t.spk.runTone();
    const SpeakerReport &r = t.spk.report();
    CHECK(r.stopReason == StopReason::Detach && r.toneUs < 400 * 1000 + 1000);
    CHECK(!t.m.out.running && t.m.unsafeFrames == 0 && t.link.streamCount() <= 1);
    t.x.pump();
    CHECK(!t.cap.streaming() && t.cap.report().stopReason == StopReason::Detach);
    CHECK(t.link.streamCount() == 0);
}

TEST(fault_bus_error_mid_stream_stops) {
    A6 t;
    t.bringUp();
    CHECK(t.cap.start() == CaptureStatus::Running);
    CHECK(t.spk.start() == SpeakerStatus::Running);
    Completion never;
    t.x.wait(never, 200 * 1000);
    t.m.intstat |= Sdw::INT_PARITY;
    t.spk.runTone();
    const SpeakerReport &r = t.spk.report();
    CHECK(r.stopReason == StopReason::BusError && r.parity == 1 && r.toneUs < 200 * 1000 + Spk::kPollUs + 1000);
    CHECK(t.speakerOff() && t.m.unsafeFrames == 0);
}

// The part of Linux's preset that follows its PS0 request, the MCU parameter
// block and 0xd540, then the nine analog registers, is the amplifier
// init's (Rt1320::Driver::initAmplifier), also after a restore that found the
// part reset. A speaker start writes none of it and requests PDE23 PS0 once,
// for the stream.
TEST(a6c_ps0_phase_is_the_inits_and_no_start_writes_it) {
    A6 t;
    t.bringUp();
    const Rt1320::AmpReport &a = t.codec.amp();
    // The init: Linux's 92 entries ahead of the PS0 request, the rig's 8 patch
    // writes, and then the 46 of the PS0 phase.
    CHECK(t.codec.ps0PhaseNeeded() && t.codec.ps0Done() && a.mcuWaitIndex == 100 && a.entries == 100);
    const Rt1320::Ps0Block &b = a.ps0;
    CHECK(b.complete && b.entries == 46 && b.written == 46 && b.tableEntries == 37 && b.analogWritten == 9 &&
          b.analogMismatches == 0 && b.excluded == 37 && b.mismatchList.count == 0 && b.excludedList.count == 0);
    // Back at PS3 the readout finds all nine and 0xe801 as Linux leaves them; the
    // two differences are 0x1000cc46, which holds the 0x00 written, and SAPU 29's
    // status, which reads 0, where Linux read 0x5a and 0x03 while playing.
    CHECK(a.analogAfterPs0.attempted && a.analogAfterPs0.tailAnswered() && a.analogAfterPs0.differences == 2 &&
          a.analogAfterPs0.value[9] == 0x01 && a.analogAfterPs0.value[1] == 0x89);
    CHECK(a.analogAfterInit.attempted && a.analogAfterInit.failures == 0 && a.analogAfterInit.differences == 2);
    CHECK(t.speakerOff());
    t.m.events.clear();
    CHECK(t.spk.start() == SpeakerStatus::Running);
    const Ps0Report &s = t.spk.report().ps0;
    const size_t up = t.find('P', Rt1320::kPde23Request, Rt1320::kPs0);
    CHECK(s.runs == 0 && up != SIZE_MAX && t.find('P', Rt1320::kPde23Request, Rt1320::kPs0, up + 1) == SIZE_MAX);
    CHECK(t.find('P', Rt1320::kCs21Rate, Rt1320::kRate48000) < up && up < t.find('P', Rt1320::kFu21Mute1, 0));
    for (const Rt1320::RegValue &e : Rt1320::kVcPs0Parameters) CHECK(t.find('P', e.address) == SIZE_MAX);
    for (const Rt1320::RegValue &e : Rt1320::kVcAnalogTail) CHECK(t.find('P', e.address) == SIZE_MAX);
    t.spk.stop(StopReason::Request);
    // Any detach that finds the part reset writes the preset again (Audio
    // A8), its PS0 phase included, and the next start again writes none of it.
    t.m.events.clear();
    t.m.reattachDelayUs = 500 * 1000;
    t.m.detachAtUs = t.m.clock + 50 * 1000;
    Completion never;
    t.x.wait(never, 3000 * 1000);
    CHECK(t.link.attached() && t.codec.amplifierReady() && t.codec.amp().rewritten && t.codec.ps0Done());
    const size_t again = t.find('P', Rt1320::kPde23Request, Rt1320::kPs0);
    CHECK(again < t.find('P', 0x1000db00, 0x07) && t.find('P', 0xc5d6, 0x01) < t.find('P', Rt1320::kPde23Request, Rt1320::kPs3) &&
          t.find('P', Rt1320::kPde23Request, Rt1320::kPs3) != SIZE_MAX && t.find('P', Rt1320::kFu21Mute1) == SIZE_MAX);
    CHECK(t.speakerOff());
    t.m.events.clear();
    CHECK(t.spk.start() == SpeakerStatus::Running && s.runs == 0);
    for (const Rt1320::RegValue &e : Rt1320::kVcPs0Parameters) CHECK(t.find('P', e.address) == SIZE_MAX);
    for (const Rt1320::RegValue &e : Rt1320::kVcAnalogTail) CHECK(t.find('P', e.address) == SIZE_MAX);
    t.spk.stop(StopReason::Request);
    CHECK(t.speakerOff());
    // VA/VB silicon has no PS0 phase.
    A6 vb(0);
    vb.bringUp();
    vb.m.events.clear();
    CHECK(!vb.codec.ps0PhaseNeeded());
    vb.spk.start();
    CHECK(vb.spk.report().ps0.status == Ps0Status::NotNeeded && vb.codec.ps0Done());
    vb.spk.stop(StopReason::Request);
}

// when the part drops off the bus with no stream running and comes back,
// updateStatus rewrites the preset if FUNCTION_NEEDS_INITIALIZATION is set and
// verifies if kept; either way a healthy re-attach starts without a second PS0
// phase, while a failed re-init leaves amplifierReady() false and refuses start
// before any PS0 request.
TEST(an_idle_detach_is_verified_before_the_next_start) {
    for (const int mode : {0, 1, 2}) {
        const bool keeps = mode == 1;
        const bool failReinit = mode == 2;
        A6 t;
        t.bringUp();
        CHECK(t.tone.run() == ToneResult::Played && t.codec.ps0Done());
        t.m.reattachDelayUs = 500 * 1000;
        t.m.reattachKeepsState = keeps;
        if (failReinit) t.m.nakAddress = 0x10007003;
        t.m.detachAtUs = t.m.clock + 50 * 1000;
        Completion never;
        t.x.wait(never, 3000 * 1000);
        CHECK(t.link.attached() && t.spk.report().verifyPending && t.spk.level() == 0);
        t.m.events.clear();
        const unsigned played = t.m.playedFrames;
        if (!failReinit) {
            CHECK(t.codec.amplifierReady() && t.codec.amp().rewritten == !keeps);
            CHECK(t.tone.run() == ToneResult::Played && t.spk.report().ps0.runs == 0 && !t.spk.report().verifyPending);
        } else {
            CHECK(!t.codec.amplifierReady());
            CHECK(t.tone.run() == ToneResult::AmpNotReady && t.m.playedFrames == played);
            CHECK(t.find('P', Rt1320::kPde23Request) == SIZE_MAX && t.find('P', Rt1320::kFu21Mute1, 0) == SIZE_MAX &&
                  t.af04Writes() == 0);
        }
        CHECK(t.speakerOff());
    }
}

// The kext makes the speaker, and with it the detach listener, after the
// amplifier's init has ended. A detach in between is told to nobody; the speaker
// finds it in the codec's detach count at its first start and verifies the
// table before anything is written (a reset part is rewritten by
// updateStatus and starts; a failed FUNC_STATUS read withdraws the amplifier and
// stays refused).
TEST(a_detach_before_the_speaker_listens_is_verified_at_its_first_start) {
    for (const int mode : {0, 1, 2}) {
        const bool keeps = mode != 0;
        const bool failStatus = mode == 2;
        A6 t;
        t.codec.setDetachListener(&t.cap);   // as after makeCapture: the speaker does not listen yet
        t.bringUp();
        t.m.reattachDelayUs = 500 * 1000;
        t.m.reattachKeepsState = keeps;
        if (failStatus) t.m.ignoreAddress = Rt1320::kFunctionStatus;
        t.m.detachAtUs = t.m.clock + 50 * 1000;
        Completion never;
        t.x.wait(never, 3000 * 1000);
        CHECK(t.link.attached() && t.codec.identity().detaches == 1 && !t.spk.report().verifyPending);
        t.codec.setDetachListener(&t.spk);   // makeSpeaker's last line
        t.m.events.clear();
        const unsigned verifies = t.codec.amp().verifies;
        const SpeakerStatus s = t.spk.start();
        const SpeakerReport &r = t.spk.report();
        if (!failStatus) {
            CHECK(t.codec.amp().verifies == verifies + 1);
            CHECK(s == SpeakerStatus::Running && !r.verifyPending && r.verifyRefusals == 0);
            t.spk.stop(StopReason::Request);
        } else {
            CHECK(s == SpeakerStatus::AmpNotReady && t.af04Writes() == 0);
            CHECK(t.find('P', Rt1320::kPde23Request) == SIZE_MAX && t.find('P', Rt1320::kFu21Mute1, 0) == SIZE_MAX);
            CHECK(t.spk.start() == SpeakerStatus::AmpNotReady && t.af04Writes() == 0);   // and stays refused
        }
        CHECK(t.speakerOff() && t.m.playedFrames == 0);
    }
}

TEST(fault_nak_at_pde23_ps0_mutes_and_stops) {
    A6 t;
    t.bringUp();
    CHECK(t.tone.run() == ToneResult::Played);   // the PS0 phase is behind: this is the start's own PS0 request
    Completion settle;
    t.x.wait(settle, 100 * 1000);
    t.m.events.clear();
    const unsigned played = t.m.playedFrames;
    t.m.nakAddress = Rt1320::kPde23Request;
    CHECK(t.tone.run() == ToneResult::SpeakerFailed);
    const SpeakerReport &r = t.spk.report();
    CHECK(r.status == SpeakerStatus::PowerUp && r.failedResult == Xfer::Nak && r.stopReason == StopReason::StartFailed);
    CHECK(t.find('M', kOutSd, 2, 0, 2) == SIZE_MAX && t.m.playedFrames == played);
    CHECK(t.m.part.reg(Rt1320::kFu21Mute1) == 1 && t.m.part.reg(Rt1320::kFu21Mute2) == 1);
    CHECK(t.find('P', Rt1320::kFu21Mute1, 0) == SIZE_MAX);   // never unmuted
    CHECK(r.stopStep == std::string("PDE23 PS3") && r.stopResult == Xfer::Nak);   // the PS3 request is NAKed too
    CHECK(t.link.streamCount() == 0 && r.pcmsycmAfterStop == 0 && t.cap.report().stopReason == StopReason::Request);
}

TEST(fault_nak_reading_the_enabled_tone_port_stops_before_dma) {
    A6 t;
    t.bringUp();
    // The next two switches are prepare and enable. Enable returns to the bank
    // active now, where the snapshot reads the codec channel-enable register.
    t.m.nakReadAddress = Sdw::dpn(Rt1320::kSpkPort, Sdw::DPN_CHANNELEN, t.link.busParams().currBank);
    t.m.events.clear();
    CHECK(t.spk.start() == SpeakerStatus::ToneRoute);
    const SpeakerReport &r = t.spk.report();
    CHECK(r.failedResult == Xfer::Nak && r.failedAddress == t.m.nakReadAddress);
    CHECK(r.toneManagerChannels == 3 && r.toneMutes[0] == 0xff && r.toneMutes[1] == 0xff);
    CHECK(t.find('M', kOutSd, 2, 0, 2) == SIZE_MAX && t.m.playedFrames == 0);
    CHECK(r.stopReason == StopReason::StartFailed && r.stopResult == Xfer::Ok && r.faultLatched);
    CHECK(t.speakerOff() && r.pde23AfterStop == Rt1320::kPs3 && t.link.streamCount() == 0);
}

// After a fault the verification also reads the nine analog registers once the
// PS0 phase wrote them. One that holds another value than Linux's is a reading
// and the start goes on; one that does not answer is a bus error and refuses the
// start before any PS0 request.
TEST(a_fault_verification_reads_the_analog_registers) {
    for (const bool nak : {false, true}) {
        A6 t;
        t.bringUp();
        CHECK(t.tone.run() == ToneResult::Played && t.codec.ps0Done());
        t.m.reattachDelayUs = 500 * 1000;
        t.m.reattachKeepsState = true;
        t.m.detachAtUs = t.m.clock + 50 * 1000;
        Completion never;
        t.x.wait(never, 3000 * 1000);
        CHECK(t.link.attached() && t.spk.report().verifyPending);
        t.m.part.regs[0xd172] = 0x2b;   // as the Surface's part reads it; Linux's value is 0x2a
        if (nak) t.m.nakAddress = 0xc5d1;
        t.m.events.clear();
        const unsigned played = t.m.playedFrames;
        const Rt1320::AmpReport &a = t.codec.amp();
        if (!nak) {
            CHECK(t.tone.run() == ToneResult::Played && a.verifyAnalog.attempted && a.verifyAnalog.tailAnswered());
            // 0xd172, and as in every readout of this rig 0x1000cc46 and SAPU 29's status.
            CHECK(a.verifyAnalog.value[7] == 0x2b && a.verifyAnalog.differences == 3 && a.verifyFailures == 0);
            CHECK(t.spk.report().verifyRefusals == 0 && !t.spk.report().verifyPending && t.codec.amplifierReady());
            CHECK(a.verifyCount == a.readbackCount && a.verifyExcluded == a.readbackExcluded && a.verifyList.count == 0);
        } else {
            CHECK(t.tone.run() != ToneResult::Played && t.spk.report().status == SpeakerStatus::AmpNotReady);
            CHECK(a.verifyAnalog.attempted && !a.verifyAnalog.tailAnswered() && a.verifyAnalog.result[1] == Xfer::Nak);
            CHECK(a.verifyMismatches == 0 && a.verifyFailures == 1 && !t.codec.amplifierReady());
            CHECK(t.spk.report().verifyRefusals == 1 && t.m.playedFrames == played);
            CHECK(t.find('P', Rt1320::kPde23Request) == SIZE_MAX && t.find('P', Rt1320::kFu21Mute1, 0) == SIZE_MAX &&
                  t.af04Writes() == 0);
        }
    }
}

// the Surface's part reads six registers of the table back with another
// value than the table wrote. Linux writes the same preset and reads none of it
// back (rt1320-sdw.c:2340-2374; its cache answers for them, :1052): the
// differences are listed, the amplifier starts, and the verification after a
// detach that kept the part's state lists them again and starts as well.
TEST(a5_readback_differences_are_listed_and_do_not_refuse_a_start) {
    // Six registers of Linux's preset with the value it writes; index is the entry's
    // place in rt1320_vc_blind_write (the line in rt1320-sdw.c less 115; 0xd500's
    // second write).
    static const struct { uint32_t address; uint8_t written, read; size_t index; } six[] = {
        {0xc604, 0x40, 0x70, 10}, {0xc046, 0xff, 0xfc, 12}, {0xc045, 0xff, 0x1f, 13},
        {0xc043, 0xff, 0x1f, 15}, {0xc598, 0x04, 0x00, 55}, {0xd500, 0x17, 0x37, 63}};
    A6 t;
    for (const auto &e : six) t.m.readsAs[e.address] = e.read;
    t.bringUp();
    const Rt1320::AmpReport &a = t.codec.amp();
    CHECK(t.initialized && a.status == Rt1320::AmpStatus::Ok && a.written == a.entries);
    CHECK(a.readbackComplete && a.readbackCount >= 6 && a.readbackMismatches == 6 && a.readbackHash != a.comparedHash);
    CHECK(a.readbackList.count == 6 && a.readbackExcludedList.count == 0);
    for (size_t i = 0; i < 6; ++i) {
        const Rt1320::Mismatch &x = a.readbackList.item[i];
        CHECK(x.address == six[i].address && x.index == six[i].index && x.written == six[i].written && x.read == six[i].read);
    }
    CHECK(a.firstMismatchAddress == 0xc604 && a.firstMismatchIndex == 10 && a.firstMismatchValue == 0x70);
    CHECK(t.codec.amplifierReady());
    CHECK(t.tone.run() == ToneResult::Played && t.codec.ps0Done() && t.spk.report().status != SpeakerStatus::AmpNotReady);
    CHECK(t.m.playedFrames > 0 && t.m.unsafeFrames == 0 && t.speakerOff());
    // The part drops off and comes back holding its state: FUNC_STATUS does not
    // ask for the init again, so the verification lists the six and the start runs.
    t.m.reattachDelayUs = 500 * 1000;
    t.m.reattachKeepsState = true;
    t.m.detachAtUs = t.m.clock + 50 * 1000;
    Completion never;
    t.x.wait(never, 3000 * 1000);
    CHECK(t.link.attached() && t.spk.report().verifyPending);
    const unsigned verifiesAtAttach = a.verifies;
    const unsigned played = t.m.playedFrames;
    CHECK(t.tone.run() == ToneResult::Played && t.m.playedFrames > played);
    CHECK(verifiesAtAttach >= 1 && a.verifies == verifiesAtAttach + 1 && a.verifyFailures == 0 &&
          a.verifyMismatches == 6 && a.verifyList.count == 6);
    CHECK(a.verifyList.item[5].address == 0xd500 && a.verifyList.item[5].read == 0x37);
    CHECK(t.spk.report().verifyRefusals == 0 && !t.spk.report().verifyPending && t.codec.amplifierReady());
}

// What does refuse a start: an init that did not go in whole. A NAK at entry N
// ends the write there, the MCU that never reports ready ends it at the wait;
// either way the command is refused before the capture starts, with no transfer
// at all, and a start of the speaker itself is refused as well.
TEST(fault_a5_incomplete_table_write_refuses_a_start) {
    for (const bool nak : {true, false}) {
        A6 t;
        const size_t n = 78 + 3;                              // the fourth patch write, after Linux's 78 vendor entries
        if (nak) t.m.nakAddress = 0x10007003;
        else t.m.kr0DelayUs = UINT64_MAX;
        t.bringUp();
        const Rt1320::AmpReport &a = t.codec.amp();
        CHECK(t.initialized && t.link.attached() && t.codec.ready());
        if (nak) {
            CHECK(a.status == Rt1320::AmpStatus::WriteFailed && a.failedResult == Xfer::Nak && a.failedIndex == n);
            CHECK(a.failedAddress == 0x10007003 && a.written == n);
        } else {
            CHECK(a.status == Rt1320::AmpStatus::McuNotReady && a.written == a.mcuWaitIndex);
        }
        // The wait follows the last write: an MCU that never reports ready leaves a whole sequence.
        CHECK((nak ? a.written < a.entries : a.written == a.entries) && !a.readbackComplete && a.readbackMismatches == 0 &&
              !t.codec.amplifierReady());
        t.m.events.clear();
        const unsigned c0 = t.m.commandCount;
        CHECK(t.tone.run() == ToneResult::AmpNotReady && t.tone.report().refused == 1 && t.tone.report().played == 0);
        CHECK(t.m.events.empty() && t.m.commandCount == c0 && t.af04Writes() == 0);
        CHECK(t.spk.report().status == SpeakerStatus::NotRun && t.cap.report().status == CaptureStatus::NotRun);
        CHECK(t.spk.start() == SpeakerStatus::AmpNotReady && t.af04Writes() == 0 && t.m.playedFrames == 0);
        CHECK(t.link.streamCount() == 0 && t.speakerOff());
    }
}

// Audio A6b: what a bigsurfaudio=6 start runs is the A3 bring-up with A5's and
// A4's tables, exactly the commands of a rig that has no speaker at all: no AF04
// write beyond A5's FUNC_STATUS write-back, no playback stream, no tone frame.
TEST(a_stage_6_start_plays_nothing) {
    A6 t;
    t.bringUp();
    struct Baseline : Rig {
        Rt1320::Driver codec{link, m};
        Table amp = ampTable(), mic = micTable();
        Baseline() {
            acpi();
            link.setDriver(&codec);
            m.part.reset();
            codec.setInitTables(&amp.done(), &amp.done());
            codec.setMicTables(&mic.done(), &mic.done());
        }
    } base;
    base.link.enableControllerInterrupts();
    CHECK(base.link.startup() == LinkStatus::Ok && base.link.waitForInitialization(kProbeTimeoutUs));
    CHECK(t.initialized && t.m.commandCount == base.m.commandCount);
    CHECK(t.af04Writes() == 3 && t.find('P', Rt1320::kFunctionStatus, Rt1320::kFunctionNeedsInitialization) != SIZE_MAX);
    // PDE23 is requested by the init's preset alone, PS0 and back to PS3 ahead of
    // FUNC_STATUS; FU21's mutes are never written.
    const size_t presetUp = t.find('P', Rt1320::kPde23Request, Rt1320::kPs0);
    const size_t presetDown = t.find('P', Rt1320::kPde23Request, Rt1320::kPs3);
    CHECK(presetUp < presetDown && presetDown < t.find('P', Rt1320::kFunctionStatus) &&
          t.find('P', Rt1320::kPde23Request, -1, presetDown + 1) == SIZE_MAX);
    CHECK(t.find('P', Rt1320::kFu21Mute1) == SIZE_MAX && t.find('P', Rt1320::kFu21Mute2) == SIZE_MAX && t.speakerOff());
    CHECK(t.find('P', kVolL) == SIZE_MAX && t.find('M', kOutSd, 2, 0, 2) == SIZE_MAX);
    const SpeakerReport &r = t.spk.report();
    CHECK(r.status == SpeakerStatus::NotRun && r.starts == 0 && r.toneFramesWritten == 0);
    CHECK(t.tone.report().commands == 0 && t.speakerOff() && t.m.playedFrames == 0);
    CHECK(t.codec.amp().pde23After == 3 && t.codec.amp().fu21Mute[0] == 1 && t.codec.amp().fu21Mute[1] == 1);
}

TEST(a_tone_command_while_one_runs_is_refused) {
    A6 t;
    t.bringUp();
    // The second command arrives while the first waits on the gate (its first transfer).
    ToneResult second = ToneResult::NotRun;
    bool tried = false;
    t.x.deferred = [&] {
        if (!tried) {
            tried = true;
            second = t.tone.run();
        }
        t.spk.deferredStop();
        t.cap.deferredStop();
    };
    t.x.deferredPending = true;
    CHECK(t.tone.run() == ToneResult::Played);
    CHECK(tried && second == ToneResult::Busy);
    const ToneReport &n = t.tone.report();
    CHECK(n.commands == 2 && n.played == 1 && n.refused == 1 && n.last == ToneResult::Played);
    CHECK(t.spk.report().starts == 1 && t.cap.report().starts == 1 && t.speakerOff() && t.m.unsafeFrames == 0);
    // Also refused while a stream runs outside a command, and with nothing attached.
    CHECK(t.cap.start() == CaptureStatus::Running && t.tone.run() == ToneResult::Busy);
    t.cap.stop(StopReason::Request);
    A6 off;   // not brought up
    CHECK(off.tone.run() == ToneResult::NoPeripheral && off.m.events.empty());
}

TEST(a_volume_above_the_ceiling_is_refused) {
    A6 t;
    t.bringUp();
    t.m.events.clear();
    for (unsigned step : {kFu21CeilingStep + 1, Rt1320::kFu21MaxStep, 0xffu}) {
        CHECK(t.spk.start(step) == SpeakerStatus::VolumeRefused);
        CHECK(!t.spk.active());
    }
    CHECK(t.m.events.empty() && t.af04Writes() == 0);
    // One level above the sample-path range moves the FU21 ceiling one step, no more.
    CHECK(t.raiseTo(41) == 11 && t.spk.ceiling() == kFu21CeilingStep + 1);
    t.m.events.clear();
    CHECK(t.spk.start(kFu21CeilingStep + 2) == SpeakerStatus::VolumeRefused && t.m.events.empty());
}

TEST(shutdown_mid_tone_runs_the_stop_path) {
    A6 t;
    t.bringUp();
    CHECK(t.cap.start() == CaptureStatus::Running);
    CHECK(t.spk.start() == SpeakerStatus::Running);
    Completion never;
    t.x.wait(never, 300 * 1000);
    const size_t from = t.m.events.size();
    t.spk.stop(StopReason::Shutdown);
    CHECK(t.spk.report().stopReason == StopReason::Shutdown && t.nextPeripheralWrite(from) == t.find('P', Rt1320::kFu21Mute1, 1, from));
    CHECK(t.speakerOff() && t.link.streamCount() == 1);
    t.spk.stop(StopReason::Shutdown);   // a second stop changes nothing
    CHECK(t.spk.report().stopReason == StopReason::Shutdown);
    t.cap.stop(StopReason::Request);
    CHECK(t.link.streamCount() == 0);
}

// Audio A8a: a power-down or a shutdown that finds the IOAudioEngine running stops
// the stream by the one stop path and queues no engine stop (its thread call
// would run in the middle of the sleep); after a power-down the engine is told
// once the restore has ended.
TEST(a_power_down_or_shutdown_stop_queues_no_engine_stop) {
    struct Listener final : EngineListener {
        std::vector<StopReason> stops;
        void engineStopped(StopReason why) override { stops.push_back(why); }
    };
    for (StopReason why : {StopReason::PowerDown, StopReason::Shutdown, StopReason::DriverStop}) {
        A6 t;
        Listener listener;
        t.spk.setEngine(nullptr, &listener);
        t.bringUp();
        CHECK(t.spk.startEngine() == SpeakerStatus::Running);
        t.fillOutput();
        Completion never;
        t.x.wait(never, 100 * 1000);
        const size_t from = t.m.events.size();
        t.spk.powerOff(why);
        const SpeakerReport &r = t.spk.report();
        CHECK(listener.stops.empty() && r.stopReason == why && !r.verifyPending);
        CHECK(t.nextPeripheralWrite(from) == t.find('P', Rt1320::kFu21Mute1, 1, from));
        CHECK(t.find('P', Rt1320::kFu21Mute1, 1, from) < t.find('P', Rt1320::kPde23Request, Rt1320::kPs3, from));
        CHECK(t.speakerOff() && r.muteAfterStop[0] == 1 && r.muteAfterStop[1] == 1 && r.pde23AfterStop == 3);
        t.x.pump();
        CHECK(listener.stops.empty());
        // The restore's end: only the power-down left an engine to tell, and only once.
        t.spk.restored();
        t.spk.restored();
        if (why == StopReason::PowerDown) CHECK(listener.stops.size() == 1 && listener.stops[0] == StopReason::PowerDown);
        else CHECK(listener.stops.empty());
    }
    // An engine IOAudioFamily paused first (a plain stop) has nothing to be told.
    A6 t;
    Listener listener;
    t.spk.setEngine(nullptr, &listener);
    t.bringUp();
    CHECK(t.spk.startEngine() == SpeakerStatus::Running);
    t.spk.stop(StopReason::Request);
    t.spk.powerOff(StopReason::PowerDown);
    t.spk.restored();
    CHECK(listener.stops.empty());
}

// --- Audio A6: the PS0-only command ---

namespace {
// No stream on either side and nothing that could sound: every peripheral write
// of the command is one of ALLOWED, both mutes were only ever written on, and no
// stream register, PCMSyCM or CS21 was written.
bool ps0OnlyWritesOnly(const A6 &t, const std::vector<uint32_t> &allowed) {
    for (size_t i = t.nextPeripheralWrite(0); i != SIZE_MAX; i = t.nextPeripheralWrite(i + 1)) {
        const Event &e = t.m.events[i];
        bool ok = false;
        for (uint32_t a : allowed) ok = ok || e.addr == a;
        if ((e.addr == Rt1320::kFu21Mute1 || e.addr == Rt1320::kFu21Mute2) && e.value != 1) ok = false;
        if (!ok) return false;
    }
    for (const Event &e : t.m.events)
        if (e.kind == 'M' && (e.addr == kPcmsycm2 || (e.addr >= kOutSd && e.addr < kOutSd + 0x20))) return false;
    return !t.m.out.running && t.m.playedFrames == 0 && t.link.streamCount() == 0 && t.spk.report().starts == 0 &&
           t.cap.report().starts == 0 && !t.spk.streaming() && !t.spk.active();
}
std::vector<uint32_t> ps0OnlyAddresses(const A6 &) {
    std::vector<uint32_t> a = {kVolL, kVolR, Rt1320::mbq(kVolL), Rt1320::mbq(kVolR), Rt1320::kPde23Request,
                               Rt1320::kFu21Mute1, Rt1320::kFu21Mute2,
                               0xc01b, 0xc5d1, 0xc5d8, 0xc5f7, 0xc5f6, 0xc065, 0xc06b, 0xd172, 0xc5d6, 0xd540};
    for (uint32_t i = 0; i <= 0x23; ++i) a.push_back(0x1000db00 + i);   // the MCU parameter block
    return a;
}
}  // namespace

TEST(the_ps0_only_command_powers_up_muted_and_returns_to_ps3_with_no_stream) {
    A6 t;
    t.bringUp();
    t.m.events.clear();
    CHECK(t.tone.runPs0() == Ps0OnlyResult::Ok);
    const SpeakerReport &r = t.spk.report();
    const Ps0Report &s = r.ps0;
    // The phase as the tone's first start runs it.
    CHECK(s.status == Ps0Status::Ok && s.runs == 1 && s.entries == 46 && s.written == 46 && s.readCount == 9 && s.mismatches == 0);
    CHECK(s.muteBefore[0] == 1 && s.muteBefore[1] == 1 && s.muteAfter[0] == 1 && s.muteAfter[1] == 1);
    CHECK(s.kr0 == Rt1320::kKr0Ready && s.pde23During == Rt1320::kPs0 && s.pde23After == Rt1320::kPs3 && t.codec.ps0Done());
    CHECK(t.codec.amp().ps0.analogWritten == 9 && t.codec.amp().analogAfterPs0.tailAnswered() &&
          t.codec.amp().analogAfterPs0.differences == 2);
    // After the return to PS3: PDE23 3, both mutes 1, in the report and in the part.
    const Ps0OnlyReport &o = r.ps0Only;
    CHECK(o.last == Ps0OnlyResult::Ok && o.commands == 1 && o.refused == 0);
    CHECK(o.pde23After == Rt1320::kPs3 && o.muteAfter[0] == 1 && o.muteAfter[1] == 1 && t.speakerOff());
    CHECK(!r.faultLatched && r.stopReason == StopReason::Request && r.stopResult == Xfer::Ok && r.faults == 0);
    // FU21's volume at the ceiling first (4 bytes), read back; then PDE23 PS0; PDE23
    // PS3 after the nine; the only writes after that are the stop path's two mutes.
    const size_t up = t.find('P', Rt1320::kPde23Request, Rt1320::kPs0), down = t.find('P', Rt1320::kPde23Request, Rt1320::kPs3);
    size_t before = 0;
    for (size_t i = t.nextPeripheralWrite(0); i < up; i = t.nextPeripheralWrite(i + 1)) ++before;
    CHECK(up != SIZE_MAX && before == 4 && r.volumeStep == Level::kFu21Floor && r.volumeRead[0] == r.volumeValue &&
          r.volumeRead[1] == r.volumeValue && r.volumeValue == Rt1320::fu21Value(Level::kFu21Floor));
    CHECK(down != SIZE_MAX && up < t.find('P', 0xc01b, 0xfc) && t.find('P', 0xc5d6, 0x01, up) < down);
    CHECK(t.find('P', Rt1320::kPde23Request, Rt1320::kPs0, up + 1) == SIZE_MAX);   // one PS0 request
    size_t after = 0;
    for (size_t i = t.nextPeripheralWrite(down + 1); i != SIZE_MAX; i = t.nextPeripheralWrite(i + 1)) {
        CHECK(t.m.events[i].addr == (after ? Rt1320::kFu21Mute2 : Rt1320::kFu21Mute1) && t.m.events[i].value == 1);
        ++after;
    }
    CHECK(after == 2);
    CHECK(ps0OnlyWritesOnly(t, ps0OnlyAddresses(t)));
    CHECK(t.find('P', Rt1320::kCs21Rate) == SIZE_MAX && t.find('P', Rt1320::kFu21Mute1, 0) == SIZE_MAX &&
          t.find('P', Rt1320::kFu21Mute2, 0) == SIZE_MAX);
    // The tone that follows does not run the phase again, and plays.
    CHECK(t.tone.run() == ToneResult::Played && s.runs == 1 && t.speakerOff() && t.m.unsafeFrames == 0);
    // The command again, after the tone: the same phase, the same end.
    t.m.events.clear();
    CHECK(t.tone.runPs0() == Ps0OnlyResult::Ok && s.runs == 2 && s.status == Ps0Status::Ok && t.speakerOff());
    CHECK(t.find('P', Rt1320::kFu21Mute1, 0) == SIZE_MAX && t.find('P', Rt1320::kCs21Rate) == SIZE_MAX && !t.m.out.running);
}

TEST(fault_a_nak_inside_the_ps0_only_phase_ends_at_ps3_muted_and_latched) {
    for (const uint32_t nak : {uint32_t(0xd540), uint32_t(0xc5f7), Rt1320::kPde23Request}) {
        A6 t;
        t.bringUp();
        t.m.events.clear();
        t.m.nakAddress = nak;
        CHECK(t.tone.runPs0() == Ps0OnlyResult::Failed);
        const SpeakerReport &r = t.spk.report();
        CHECK(r.status == SpeakerStatus::Ps0Phase && r.ps0.failedResult == Xfer::Nak && r.ps0.failedAddress == nak);
        CHECK(r.ps0.status == (nak == Rt1320::kPde23Request ? Ps0Status::RequestFailed : Ps0Status::WriteFailed));
        CHECK(r.stopReason == StopReason::StartFailed);
        CHECK(r.faultLatched && t.spk.faultLatched() && r.latchReason == StopReason::StartFailed && r.latches == 1);
        CHECK(r.ps0Only.pde23After == Rt1320::kPs3 && r.ps0Only.muteAfter[0] == 1 && r.ps0Only.muteAfter[1] == 1);
        CHECK(t.speakerOff() && ps0OnlyWritesOnly(t, ps0OnlyAddresses(t)));
        if (nak != Rt1320::kPde23Request) CHECK(t.find('P', Rt1320::kPde23Request, Rt1320::kPs3) != SIZE_MAX);
    }
}

TEST(the_ps0_only_command_is_refused_while_the_fault_is_latched) {
    A6 t;
    t.bringUp();
    t.m.nakAddress = 0xc5f7;
    CHECK(t.tone.runPs0() == Ps0OnlyResult::Failed && t.spk.faultLatched());
    t.m.nakAddress = UINT32_MAX;
    t.m.events.clear();
    const unsigned commands = t.m.commandCount;
    CHECK(t.tone.runPs0() == Ps0OnlyResult::FaultLatched && t.tone.runPs0() == Ps0OnlyResult::FaultLatched);
    const SpeakerReport &r = t.spk.report();
    CHECK(t.m.events.empty() && t.m.commandCount == commands && r.ps0.runs == 1 && r.ps0Only.refused == 2);   // no bus access
    CHECK(t.tone.run() == ToneResult::FaultLatched && t.speakerOff());
    // The administrator's clear: the amplifier is verified (reads only), then the phase runs.
    const unsigned verifies = t.codec.amp().verifies;
    CHECK(t.spk.clearFault() && t.tone.runPs0() == Ps0OnlyResult::Ok && t.codec.amp().verifies == verifies + 1);
    CHECK(r.ps0.runs == 2 && t.codec.ps0Done() && !r.faultLatched && t.speakerOff());
    CHECK(t.find('P', Rt1320::kFu21Mute1, 0) == SIZE_MAX && t.find('P', Rt1320::kCs21Rate) == SIZE_MAX);
}

// A mute that reads 0 before the phase, a PDE23 that never reports PS0, and one
// that never reports PS3 again: each ends on the stop path with the fault latched.
TEST(fault_a_wrong_mute_or_pde23_reading_fails_the_ps0_only_command_and_latches) {
    {
        A6 t;
        t.bringUp();
        t.m.part.regs[Rt1320::kFu21Mute2] = 0;
        t.m.events.clear();
        CHECK(t.tone.runPs0() == Ps0OnlyResult::Failed && t.spk.report().ps0.status == Ps0Status::NotMuted);
        CHECK(t.find('P', Rt1320::kPde23Request, Rt1320::kPs0) == SIZE_MAX && t.spk.faultLatched());
        CHECK(t.speakerOff() && ps0OnlyWritesOnly(t, ps0OnlyAddresses(t)));   // the stop path wrote the mute back on
    }
    {
        A6 t;
        t.bringUp();
        t.m.events.clear();
        t.m.pde23DelayUs = UINT64_MAX;   // the actual state never follows the request
        CHECK(t.tone.runPs0() == Ps0OnlyResult::Failed && t.spk.report().ps0.status == Ps0Status::NeverPs0);
        CHECK(t.find('P', 0x1000db00) == SIZE_MAX && t.find('P', Rt1320::kPde23Request, Rt1320::kPs3) != SIZE_MAX);
        CHECK(t.spk.faultLatched() && t.speakerOff() && ps0OnlyWritesOnly(t, ps0OnlyAddresses(t)));
    }
    {
        A6 t;
        t.bringUp();
        t.m.events.clear();
        t.m.stuckAddress = Rt1320::kPde23Actual;   // reads PS0 whatever is requested
        t.m.stuckValue = Rt1320::kPs0;
        CHECK(t.tone.runPs0() == Ps0OnlyResult::Failed && t.spk.report().ps0.status == Ps0Status::NeverPs3);
        const SpeakerReport &r = t.spk.report();
        CHECK(r.faultLatched && r.ps0Only.pde23After == Rt1320::kPs0 && r.stopsNotSilent == 1);
        CHECK(t.m.part.reg(Rt1320::kFu21Mute1) == 1 && t.m.part.reg(Rt1320::kFu21Mute2) == 1);
        CHECK(ps0OnlyWritesOnly(t, ps0OnlyAddresses(t)));
    }
}

// One mute write of the command's own stop path is NAKed and the readback then
// shows the amplifier silent: still a fault for this command.
TEST(fault_a_nak_at_the_ps0_only_commands_last_mute_write_latches) {
    int command = -1;
    {
        A6 a;   // the same run, to find that write's command
        a.bringUp();
        a.m.events.clear();
        a.x.betweenMessages = [&] {
            if (command < 0 && a.find('P', Rt1320::kFu21Mute1, 1) != SIZE_MAX) command = int(a.m.commandCount);
        };
        CHECK(a.tone.runPs0() == Ps0OnlyResult::Ok && command > 0);
    }
    A6 t;
    t.bringUp();
    t.m.events.clear();
    t.m.nakCommand = command;
    CHECK(t.tone.runPs0() == Ps0OnlyResult::Failed);
    const SpeakerReport &r = t.spk.report();
    CHECK(r.ps0.status == Ps0Status::Ok && r.stopResult == Xfer::Nak && std::string(r.stopStep) == "FU21 mute");
    CHECK(r.ps0Only.pde23After == Rt1320::kPs3 && r.ps0Only.muteAfter[0] == 1 && r.ps0Only.muteAfter[1] == 1 && t.speakerOff());
    CHECK(r.faultLatched && r.latchReason == StopReason::BusError && r.verifyPending && r.latches == 1);
    CHECK(t.tone.run() == ToneResult::FaultLatched && t.find('P', Rt1320::kFu21Mute1, 0) == SIZE_MAX);
}

// the Surface's part reads 0xd172 back as 0x2b after 0x2a is written at PS0.
// Linux writes the nine analog registers and reads none back (rt1320-sdw.c:245-253),
// so the difference is a reading: listed in the block and counted in the phase,
// the PS0-only command ends ok with the phase done and nothing latched, and the
// tone that follows starts. A difference on the table's own PS0 entries (Linux:
// volatile, :999) is in the excluded list.
TEST(a_readback_difference_at_ps0_is_listed_and_refuses_nothing) {
    A6 t;
    t.bringUp();
    t.m.events.clear();
    t.m.readsAs[0xd172] = 0x2b;
    t.m.readsAs[0x1000db01] = 0x77;
    CHECK(t.tone.runPs0() == Ps0OnlyResult::Ok);
    const SpeakerReport &r = t.spk.report();
    const Rt1320::AmpReport &a = t.codec.amp();
    const Rt1320::Ps0Block &b = a.ps0;
    CHECK(r.ps0.status == Ps0Status::Ok && r.ps0.written == 46 && r.ps0.mismatches == 1 && r.ps0.failedAddress == 0xd172 &&
          r.ps0.mismatchValue == 0x2b && r.ps0.failedResult == Xfer::Ok);
    CHECK(b.analogMismatches == 1 && b.mismatchList.count == 1 && b.mismatchList.item[0].address == 0xd172 &&
          b.mismatchList.item[0].written == 0x2a && b.mismatchList.item[0].read == 0x2b &&
          b.mismatchList.item[0].index == a.entries + 37 + 7);
    CHECK(b.excludedList.count == 1 && b.excludedList.item[0].address == 0x1000db01 && b.excludedList.item[0].read == 0x77);
    CHECK(r.ps0.pde23During == Rt1320::kPs0 && r.ps0.pde23After == Rt1320::kPs3 && r.ps0.muteAfter[0] == 1 && r.ps0.muteAfter[1] == 1);
    CHECK(!r.faultLatched && r.faults == 0 && t.codec.ps0Done() && t.speakerOff() && r.ps0Only.pde23After == Rt1320::kPs3);
    CHECK(a.analogAfterPs0.tailAnswered() && a.analogAfterPs0.value[7] == 0x2b && a.analogAfterPs0.differences == 3);   // and the rig's two
    CHECK(ps0OnlyWritesOnly(t, ps0OnlyAddresses(t)));
    // The tone's start is not refused, and the phase, done, is not run again.
    CHECK(t.tone.run() == ToneResult::Played && r.ps0.runs == 1 && !r.faultLatched && r.verifyRefusals == 0);
    CHECK(t.find('P', Rt1320::kFu21Mute1, 0) != SIZE_MAX && t.speakerOff());
    // The same part with no PS0-only command: the init's PS0 phase lists the
    // difference and the amplifier is ready; the tone's start writes no phase and plays.
    A6 d;
    d.m.readsAs[0xd172] = 0x2b;
    d.bringUp();
    CHECK(d.codec.amplifierReady() && d.codec.ps0Done() && d.codec.amp().ps0.mismatches == 1 &&
          d.codec.amp().ps0.mismatchList.item[0].address == 0xd172);
    CHECK(d.tone.run() == ToneResult::Played && d.spk.report().ps0.runs == 0 && !d.spk.faultLatched());
}

// A write or a read of the PS0 block that is NAKed is a bus error, not a
// difference: the command ends on the stop path, muted, at PS3, the fault latched.
TEST(fault_a_nak_in_the_ps0_block_still_ends_muted_at_ps3_with_the_fault_latched) {
    A6 n;
    n.bringUp();
    n.m.events.clear();
    n.m.nakAddress = 0xc5d1;   // written by nobody before the phase; NAKed at its write
    n.m.readsAs[0xd172] = 0x2b;
    CHECK(n.tone.runPs0() == Ps0OnlyResult::Failed && n.spk.report().ps0.status == Ps0Status::WriteFailed);
    CHECK(n.spk.faultLatched() && n.speakerOff());
    CHECK(n.spk.report().ps0Only.pde23After == Rt1320::kPs3 && n.spk.report().ps0Only.muteAfter[0] == 1 &&
          n.spk.report().ps0Only.muteAfter[1] == 1);
    CHECK(n.tone.run() == ToneResult::FaultLatched && n.find('P', Rt1320::kFu21Mute1, 0) == SIZE_MAX);
    // The readback's first read NAKed (at the page write that opens it), every
    // write of the block acknowledged.
    int command = -1;
    {
        A6 a;   // the same run, to find that read's command: the one after the block's last write
        a.bringUp();
        a.m.events.clear();
        a.x.betweenMessages = [&] {
            if (command < 0 && a.find('P', 0xc5d6, 0x01) != SIZE_MAX) command = int(a.m.commandCount) + 1;
        };
        CHECK(a.tone.runPs0() == Ps0OnlyResult::Ok && command > 0);
    }
    A6 t;
    t.bringUp();
    t.m.events.clear();
    t.m.nakCommand = command;
    CHECK(t.tone.runPs0() == Ps0OnlyResult::Failed);
    const SpeakerReport &r = t.spk.report();
    CHECK(r.status == SpeakerStatus::Ps0Phase && r.ps0.status == Ps0Status::ReadbackFailed && r.ps0.written == 46 &&
          r.ps0.failedResult == Xfer::PageFail && r.ps0.mismatches == 0);
    CHECK(r.faultLatched && t.speakerOff() && r.pde23AfterStop == Rt1320::kPs3 && r.muteAfterStop[0] == 1 && r.muteAfterStop[1] == 1);
    CHECK(t.find('P', Rt1320::kFu21Mute1, 0) == SIZE_MAX && t.m.playedFrames == 0);
}

TEST(the_ps0_only_command_is_refused_while_a_command_or_a_stream_runs_and_without_a_phase) {
    A6 t;
    t.bringUp();
    // A tone command arrives while the PS0-only command waits on its first transfer, and the other way round.
    ToneResult tone = ToneResult::NotRun;
    Ps0OnlyResult ps0 = Ps0OnlyResult::NotRun;
    bool tried = false;
    t.x.deferred = [&] {
        if (!tried) {
            tried = true;
            tone = t.tone.run();
            ps0 = t.tone.runPs0();
        }
        t.spk.deferredStop();
        t.cap.deferredStop();
    };
    t.x.deferredPending = true;
    CHECK(t.tone.runPs0() == Ps0OnlyResult::Ok);
    CHECK(tried && tone == ToneResult::Busy && ps0 == Ps0OnlyResult::Busy && t.spk.report().ps0.runs == 1);
    tried = false;
    t.x.deferredPending = true;
    CHECK(t.tone.run() == ToneResult::Played && tried && tone == ToneResult::Busy && ps0 == Ps0OnlyResult::Busy);
    CHECK(t.spk.report().ps0.runs == 1 && t.speakerOff() && t.m.unsafeFrames == 0);
    // While the capture streams outside a command; with nothing attached; on silicon without the phase.
    CHECK(t.cap.start() == CaptureStatus::Running && t.tone.runPs0() == Ps0OnlyResult::Busy);
    t.cap.stop(StopReason::Request);
    A6 off;   // not brought up
    CHECK(off.tone.runPs0() == Ps0OnlyResult::NoPeripheral && off.m.events.empty());
    A6 vb(0);
    vb.bringUp();
    vb.m.events.clear();
    CHECK(vb.tone.runPs0() == Ps0OnlyResult::NotNeeded && vb.af04Writes() == 0 && !vb.codec.ps0Done() && vb.speakerOff());
}

int main() { return Check::run(); }
