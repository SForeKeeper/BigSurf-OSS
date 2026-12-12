// SPDX-License-Identifier: BSD-3-Clause
// Linux-derived VC preset and resume register data follow GPL-2.0-only. See RT1320-NOTICE.md in drivers/Audio.
// Copyright(c) 2024 Realtek Semiconductor Corp.
// Realtek RT1320 facts the decoder and later stages use, from Linux v7.3
// sound/soc/codecs/rt1320-sdw.c (cited as rt1320-sdw.c).
#pragma once
#include "SoundWire.hpp"
#include "Rt1320Readback.hpp"

namespace BigSurfAudio {
namespace Rt1320 {

constexpr uint16_t kManufacturer = 0x025d;   // Realtek
constexpr uint16_t kPart = 0x1320;           // rt1320-sdw.c:3620-3623 (both classes)
constexpr uint32_t kDevId = 0x6981;          // RT1320_DEV_ID (rt1320-sdw.h:18)

// The clock-stop properties Linux's bus core sees for the part: rt1320_read_prop
// (rt1320-sdw.c:1070-1143) calls sdw_slave_read_prop for the _DSD's values and
// then sets clk_stop_timeout 64 (:1137) and wake_capable 0 (:1140, "BIOS may set
// wake_capable ... wake events are disabled"). SIMPLIFIED is the _DSD's
// "mipi-sdw-simplified-clockstopprepare-sm-supported" (decodePeripheralSimpleClockStop),
// which the driver leaves as read.
inline ClockStopProps clockStopProps(bool simplified) {
    ClockStopProps p;
    p.simple = simplified;
    p.wakeCapable = false;
    p.timeout = 64;
    return p;
}

// rt1320-sdw.h:24-77
constexpr uint32_t kDevVersionId1 = 0xc404, kDevId1 = 0xc405, kDevId0 = 0xc406;
constexpr uint32_t kFuncAmp = 0x04, kEnt0 = 0x00, kEntPde23 = 0x33, kEntFu21 = 0x03;
constexpr uint32_t kCtlReqPowerState = 0x01, kCtlActualPowerState = 0x10, kCtlFuMute = 0x01, kCtlFuVolume = 0x02,
                   kCtlFuncStatus = 0x10;
constexpr uint8_t kFunctionNeedsInitialization = 1u << 5;
// Audio A5a: SAPU 29's Protection_Mode and Protection_Status (rt1320-sdw.h:44, 58,
// 67-68), class controls the ACPI lists read-only. Linux marks both readable and
// volatile (rt1320-sdw.c:937-938, 1020-1021) and reads them nowhere; here they
// are read for the report and decide nothing.
constexpr uint32_t kEntSapu = 0x29, kCtlSapuProtectionMode = 0x10, kCtlSapuProtectionStatus = 0x11;
constexpr uint8_t kVersionVA = 0, kVersionVB = 1, kVersionVC = 2;   // enum rt1320_version_id (rt1320-sdw.h:95-99)
constexpr uint32_t kFunctionStatus = Sdw::sdcaCtl(kFuncAmp, kEnt0, kCtlFuncStatus, 0);
constexpr uint32_t kPde23Request = Sdw::sdcaCtl(kFuncAmp, kEntPde23, kCtlReqPowerState, 0);
constexpr uint32_t kPde23Actual = Sdw::sdcaCtl(kFuncAmp, kEntPde23, kCtlActualPowerState, 0);
constexpr uint32_t kFu21Mute1 = Sdw::sdcaCtl(kFuncAmp, kEntFu21, kCtlFuMute, 1);
constexpr uint32_t kFu21Mute2 = Sdw::sdcaCtl(kFuncAmp, kEntFu21, kCtlFuMute, 2);
// The SmartMic function (Audio A4): rt1320-sdw.h:45-83.
constexpr uint32_t kFuncMic = 0x02, kEntPde11 = 0x2a, kEntFu113 = 0x30, kEntFu14 = 0x32, kEntCs113 = 0x12,
                   kEntCs14 = 0x13, kCtlSampleFreqIndex = 0x10;
constexpr uint8_t kRate48000 = 0x09;                     // RT1320_SDCA_RATE_48000HZ
constexpr uint8_t kPs0 = 0x00, kPs3 = 0x03;
constexpr uint32_t kMicFunctionStatus = Sdw::sdcaCtl(kFuncMic, kEnt0, kCtlFuncStatus, 0);
constexpr uint32_t kPde11Request = Sdw::sdcaCtl(kFuncMic, kEntPde11, kCtlReqPowerState, 0);
constexpr uint32_t kPde11Actual = Sdw::sdcaCtl(kFuncMic, kEntPde11, kCtlActualPowerState, 0);
constexpr uint32_t kCs113Rate = Sdw::sdcaCtl(kFuncMic, kEntCs113, kCtlSampleFreqIndex, 0);
constexpr uint32_t kCs14Rate = Sdw::sdcaCtl(kFuncMic, kEntCs14, kCtlSampleFreqIndex, 0);
constexpr uint32_t kFu113Mute1 = Sdw::sdcaCtl(kFuncMic, kEntFu113, kCtlFuMute, 1);   // + 1: CH_02
constexpr uint32_t kFu14Mute1 = Sdw::sdcaCtl(kFuncMic, kEntFu14, kCtlFuMute, 1);
// rt1320_pde_transition_delay (rt1320-sdw.c:1145-1167): 2000 reads, 1-1.5 ms apart.
constexpr unsigned kPdeRetry = 2000;
constexpr uint32_t kPdeSleepMinUs = 1000, kPdeSleepMaxUs = 1500;
// rt1320_read_prop (:1078-1140): source ports 4, 8, 10; Linux's RT1320_DEV_ID capture
// uses DP8 and DP10 with two channels each (rt1320_sdw_hw_params, :3300-3330).
constexpr unsigned kMicPortA = 8, kMicPortB = 10;
constexpr uint8_t kMicPortMask = 0x3;
constexpr uint32_t kClockBase = 0x004d;                   // SCP_BUS_CLOCK_BASE, read by rt1320_bus_config

// The speaker path (Audio A6): DP1RX -> FU21 (PDE 23 supply) -> OT23 L/R -> SPOL/SPOR
// (rt1320-sdw.c:3187-3217). OT23 L/R are SOC_DAPM_SINGLE_AUTODISABLE switches on the
// FU21 mute controls, inverted (:3171-3178): switch on = mute 0. FU21's volume is
// a 16-bit MBQ control (SOC_DOUBLE_R_EXT_TLV, :3144-3147, max 0x57) with the TLV
// -65.25 dB + 0.75 dB a step (:2894); rt1320_set_gain_put writes
// 0 - (0x57 - step) * 0xc0, a Q7.8 dB value, L then R (:2610-2650).
constexpr uint32_t kEntCs21 = 0x21;                     // RT1320_SDCA_ENT_CS21 (rt1320-sdw.h:56)
// The single-amp UCM selects the RT1320 RX channel control's "L,R" posture.
constexpr uint32_t kEntPpu21 = 0x04, kCtlPostureNumber = 0x10;
constexpr uint32_t kPpu21Posture = Sdw::sdcaCtl(kFuncAmp, kEntPpu21, kCtlPostureNumber, 0);
constexpr uint8_t kPpu21Stereo = 0;
constexpr uint32_t kSapuProtectionMode = Sdw::sdcaCtl(kFuncAmp, kEntSapu, kCtlSapuProtectionMode, 0);
constexpr uint32_t kSapuProtectionStatus = Sdw::sdcaCtl(kFuncAmp, kEntSapu, kCtlSapuProtectionStatus, 0);
constexpr uint32_t kCs21Rate = Sdw::sdcaCtl(kFuncAmp, kEntCs21, kCtlSampleFreqIndex, 0);   // :3352-3355
constexpr uint32_t kFu21Volume1 = Sdw::sdcaCtl(kFuncAmp, kEntFu21, kCtlFuVolume, 1);
constexpr uint32_t kFu21Volume2 = Sdw::sdcaCtl(kFuncAmp, kEntFu21, kCtlFuVolume, 2);
constexpr unsigned kSpkPort = 1;                        // the sink port (rt1320_read_prop :1089; hw_params :3282)
constexpr uint8_t kSpkPortMask = 0x3;                   // 2 channels (snd_sdw_params_to_config)
constexpr unsigned kFu21MaxStep = 0x57;                 // 0 dB
// A step above the maximum is the maximum, 0 dB: the subtraction never wraps into a positive gain.
constexpr uint16_t fu21Value(unsigned step) {
    return uint16_t(0u - (kFu21MaxStep - (step > kFu21MaxStep ? kFu21MaxStep : step)) * 0xc0u);
}
// rt1320_set_gain_get (:2720-2725): the step a register value stands for.
constexpr unsigned fu21Step(uint16_t value) { return kFu21MaxStep - ((0u - value) & 0xffffu) / 0xc0u; }
// Audio A7: the dB value of a step for IOAudioLevelControl, as IOFixed (16.16):
// (-6525 + 75 step) / 100 dB = -4276224 + 49152 step exactly (out_vol_tlv, :2894).
constexpr int32_t fu21DbFixed(unsigned step) { return -4276224 + 49152 * int32_t(step); }
// "FU Capture Volume" (:3150-3152): FU113 CH1/CH2 and FU14 CH1/CH2 (RT1320_DEV_ID,
// :2660-2668), max 0x3f, written 0x1e00 - (0x3f - step) * 0xc0 (:2678-2680), MBQ;
// in_vol_tlv -17.25 dB + 0.75 dB a step (:2895): -17.25 dB to +30 dB.
constexpr unsigned kFu113MaxStep = 0x3f;
constexpr uint32_t kFu113Volume1 = Sdw::sdcaCtl(kFuncMic, kEntFu113, kCtlFuVolume, 1);   // + 1: CH_02
constexpr uint32_t kFu14Volume1 = Sdw::sdcaCtl(kFuncMic, kEntFu14, kCtlFuVolume, 1);
constexpr uint16_t fu113Value(unsigned step) { return uint16_t(0x1e00u - (kFu113MaxStep - step) * 0xc0u); }
constexpr int32_t fu113DbFixed(unsigned step) { return -1130496 + 49152 * int32_t(step); }
// SDW_SDCA_MBQ_CTL (sdw_registers.h:352): the high byte of a multi-byte control.
constexpr uint32_t mbq(uint32_t reg) { return reg | (1u << 13); }

constexpr uint32_t kKr0IntReady = 0x1000f021;            // RT1320_KR0_INT_READY (rt1320-sdw.h:37)
constexpr uint8_t kKr0Ready = 0x1f;
constexpr unsigned kKr0Retry = 200;                      // rt1320_vc_preset (rt1320-sdw.c:2355-2364)
constexpr uint32_t kKr0SleepMinUs = 1000, kKr0SleepMaxUs = 1500;
// rt1320_load_mcu_patch's window for RT1320_DEV_ID (min_addr, max_addr, rt1320-sdw.c:1801-1802).
constexpr uint32_t kMcuPatchFirst = 0x10007000, kMcuPatchLast = 0x10007fff;

// Register windows an initialization-table write may address. Linux bounds
// rt1320 regmap writes only by max_register 0x41081980 (rt1320-sdw.c:1044-1055);
// these are the implementation-defined windows the driver itself touches:
//   0xc000-0xffff         vendor registers (readable list, rt1320-sdw.c:840-892)
//   0x10007000-0x10007fff MCU patch window (rt1320-sdw.c:1801-1802)
//   0x1000c000-0x1000ffff MCU parameter area (rt1320-sdw.c:893-896)
//   0x3fc000c0-0x3fc2dfc8 and 0x3fe00000-0x3fe36fff DSP memory (rt1320-sdw.c:906-907)
// SDCA control addresses (bit 30) are not init-table targets on this part: both
// DSDT tables write none.
constexpr AddressRange kInitWindows[] = {
    {0x0000c000, 0x0000ffff},
    {0x10007000, 0x10007fff},
    {0x1000c000, 0x1000ffff},
    {0x3fc000c0, 0x3fc2dfc8},
    {0x3fe00000, 0x3fe36fff},
};
constexpr size_t kInitWindowCount = sizeof(kInitWindows) / sizeof(kInitWindows[0]);

struct RegValue {
    uint32_t address;
    uint8_t value;
};
// The VC amplifier preset: rt1320_vc_blind_write (rt1320-sdw.c:114-255) in four
// parts, each in Linux's order with Linux's values. rt1320_vc_preset (:2340-2374)
// walks the list once: it writes kVcPresetVendor, loads the MCU patch
// (rt1320_load_mcu_patch, when it reaches 0x3fc2bf83, :2350-2351), writes
// kVcPresetMailbox, waits for KR0_INT_READY, requests PDE23 PS0 (:207), writes
// kVcPs0Parameters and kVcAnalogTail and requests PS3 (:254). No entry carries a
// delay_us. The two PDE23 requests are not in these lists: the init writes the
// first two parts with PDE23 at PS3 (Driver::writeSequence) and the last two
// between its own PS0 and PS3 requests (Driver::ps0Phase), FU21 muted.
//
// Not the vendor writes of this machine's class-1 SmartAmp (AF04) ACPI table
// (mipi-sdca-function-initialization-table), which Linux's rt1320 driver does
// not read. That table differs from this list: it writes 0xc901/0xc900
// 0x09/0xd0, 0xdd0b-0xdd08 0x0e 0x1f 0x0e 0x1f, 0xd478 0x64, 0x3fc2bfc0 0x03 and
// 0xd540 0x01, writes 0xcd00, 0xcf02, 0xd613, 0xda81 and 0xda8d, which Linux
// leaves at reset, and has neither 0xe801 nor 0x1000cc46 nor the nine analog
// registers. The speakers sounded thin beside Linux on this machine while the
// table's values were the ones written; Linux is the reference this
// driver follows. 0xdd0b-0xdd08 are the left and right "advance gain"
// (rt1320_set_advancemode, :1505-1510): Linux's 0x0dff is below the table's 0x0e1f.
constexpr RegValue kVcPresetVendor[] = {
    {0xc003, 0xe0}, {0xe80a, 0x01}, {0xc5c3, 0xf2}, {0xc5c8, 0x03}, {0xc057, 0x51}, {0xc054, 0x35},   // :115-120
    {0xca05, 0xd6}, {0xca07, 0x07}, {0xca25, 0xd6}, {0xca27, 0x07}, {0xc604, 0x40}, {0xc609, 0x40},   // :121-126
    {0xc046, 0xff}, {0xc045, 0xff}, {0xc044, 0xff}, {0xc043, 0xff}, {0xc042, 0xff}, {0xc041, 0x7f},   // :127-132
    {0xc040, 0xff}, {0xcc10, 0x01}, {0xc700, 0xf0}, {0xc701, 0x13}, {0xc901, 0x04}, {0xc900, 0x73},   // :133-138
    {0xde03, 0x05}, {0xdd0b, 0x0d}, {0xdd0a, 0xff}, {0xdd09, 0x0d}, {0xdd08, 0xff}, {0xc570, 0x08},   // :139-144
    {0xc086, 0x02}, {0xc085, 0x7f}, {0xc084, 0x00}, {0xc081, 0xfe}, {0xf084, 0x0f}, {0xf083, 0xff},   // :145-150
    {0xf082, 0xff}, {0xf081, 0xff}, {0xf080, 0xff}, {0xe801, 0x01}, {0xe802, 0xf8}, {0xe803, 0xbe},   // :151-156
    {0xc003, 0xc0}, {0xd470, 0xec}, {0xd471, 0x3a}, {0xd474, 0x11}, {0xd475, 0x32}, {0xd478, 0xff},   // :157-162
    {0xd479, 0x20}, {0xd47a, 0x10}, {0xd47c, 0xff}, {0xc019, 0x10}, {0xd487, 0x0b}, {0xd487, 0x3b},   // :163-168
    {0xd486, 0xc3}, {0xc598, 0x04}, {0xdb03, 0xf0}, {0xdb09, 0x00}, {0xdb08, 0x7a}, {0xdb19, 0x02},   // :169-174
    {0xdb07, 0x5a}, {0xdb05, 0x45}, {0xd500, 0x00}, {0xd500, 0x17}, {0xd600, 0x01}, {0xd601, 0x02},   // :175-180
    {0xd602, 0x03}, {0xd603, 0x04}, {0xd64c, 0x03}, {0xd64d, 0x03}, {0xd64e, 0x03}, {0xd64f, 0x03},   // :181-186
    {0xd650, 0x03}, {0xd651, 0x03}, {0xd652, 0x03}, {0xd610, 0x01}, {0xd608, 0x03}, {0xd609, 0x00},   // :187-192
};
constexpr size_t kVcPresetVendorCount = sizeof(kVcPresetVendor) / sizeof(kVcPresetVendor[0]);
// The DSP mailbox, 0x1000cc46 and the 0xd486 write that starts the patched MCU
// (:193-206). KR0_INT_READY reads 0x1f only after these.
constexpr RegValue kVcPresetMailbox[] = {
    {0x3fc2bf83, 0x00}, {0x3fc2bf82, 0x00}, {0x3fc2bf81, 0x00}, {0x3fc2bf80, 0x00},   // :193-196
    {0x3fc2bfc7, 0x00}, {0x3fc2bfc6, 0x00}, {0x3fc2bfc5, 0x00}, {0x3fc2bfc4, 0x00},   // :197-200
    {0x3fc2bfc3, 0x00}, {0x3fc2bfc2, 0x00}, {0x3fc2bfc1, 0x00}, {0x3fc2bfc0, 0x07},   // :201-204
    {0x1000cc46, 0x00}, {0xd486, 0x43},   // :205-206
};
constexpr size_t kVcPresetMailboxCount = sizeof(kVcPresetMailbox) / sizeof(kVcPresetMailbox[0]);
// True for 0xc003 and 0xd487: vendor registers Linux writes on VC silicon only
// in kVcPresetVendor, ahead of the MCU start (rt1320_vc_blind_write :115, :157,
// :167-168; the start is :206), and never after it. No other function of
// rt1320-sdw.c writes them, and its regmap holds both volatile
// (rt1320_volatile_register, :952, :976), so the regcache_sync of
// rt1320_dev_resume (:3656) leaves them alone as well. A table written once the
// MCU runs leaves its entries for these two out (Driver::initMic).
constexpr bool vcWrittenBeforeMcuOnly(uint32_t address) { return address == 0xc003 || address == 0xd487; }
// The MCU parameter block and 0xd540, which Linux writes with PDE23 at PS0 (:208-244).
constexpr RegValue kVcPs0Parameters[] = {
    {0x1000db00, 0x07}, {0x1000db01, 0x00}, {0x1000db02, 0x11}, {0x1000db03, 0x00},   // :208-211
    {0x1000db04, 0x00}, {0x1000db05, 0x82}, {0x1000db06, 0x04}, {0x1000db07, 0xf1},   // :212-215
    {0x1000db08, 0x00}, {0x1000db09, 0x00}, {0x1000db0a, 0x40}, {0x1000db0b, 0x02},   // :216-219
    {0x1000db0c, 0xf2}, {0x1000db0d, 0x00}, {0x1000db0e, 0x00}, {0x1000db0f, 0xe0},   // :220-223
    {0x1000db10, 0x00}, {0x1000db11, 0x10}, {0x1000db12, 0x00}, {0x1000db13, 0x00},   // :224-227
    {0x1000db14, 0x45}, {0x1000db15, 0x0d}, {0x1000db16, 0x01}, {0x1000db17, 0x00},   // :228-231
    {0x1000db18, 0x00}, {0x1000db19, 0xbf}, {0x1000db1a, 0x13}, {0x1000db1b, 0x09},   // :232-235
    {0x1000db1c, 0x00}, {0x1000db1d, 0x00}, {0x1000db1e, 0x00}, {0x1000db1f, 0x12},   // :236-239
    {0x1000db20, 0x09}, {0x1000db21, 0x00}, {0x1000db22, 0x00}, {0x1000db23, 0x00},   // :240-243
    {0xd540, 0x21},   // :244
};
constexpr size_t kVcPs0ParametersCount = sizeof(kVcPs0Parameters) / sizeof(kVcPs0Parameters[0]);
// Audio A6c: the analog registers rt1320_vc_blind_write writes last, with PDE23
// at PS0 and FU21 muted, directly before its PS3 request (rt1320-sdw.c:245-253,
// PS0 at :207, PS3 at :254), in Linux's order with Linux's values. The SmartMic
// (AF02) ACPI table writes eight of them at PS3 with the same values; 0xc5d1 is
// in no ACPI table.
constexpr RegValue kVcAnalogTail[] = {
    {0xc01b, 0xfc},   // :245
    {0xc5d1, 0x89},   // :246
    {0xc5d8, 0x0a},   // :247
    {0xc5f7, 0x22},   // :248
    {0xc5f6, 0x22},   // :249
    {0xc065, 0xa5},   // :250
    {0xc06b, 0x0a},   // :251
    {0xd172, 0x2a},   // :252
    {0xc5d6, 0x01},   // :253
};
constexpr size_t kVcAnalogTailCount = sizeof(kVcAnalogTail) / sizeof(kVcAnalogTail[0]);
// What Linux writes to a VC part between its preset and a stream: the
// regcache_sync of rt1320_dev_resume (:3642-3665), which every Linux playback on
// this machine has behind it. The device runtime-suspends 3 s after the first
// rt1320_io_init (:3572). The Intel master then puts the bus into clock stop and
// powers the link down (intel_suspend_runtime, drivers/soundwire/intel_auxdevice.c:682-719),
// and its resume starts the bus with a bus reset (intel_resume_runtime, :816-828;
// intel_start_bus_after_reset, intel_bus_common.c:75-170: sdw_clear_slave_status,
// sdw_cdns_clock_restart and sdw_cdns_exit_reset), because SOF's clock-stop quirk defaults to
// SDW_INTEL_CLK_STOP_BUS_RESET (sound/soc/sof/intel/hda.c:57). The part attaches
// again and rt1320_io_init runs with first_hw_init set: it reads FUNC_STATUS,
// writes the preset again only when that shows FUNCTION_NEEDS_INITIALIZATION
// (:2473) and marks the cache dirty (:2518-2522). regcache_sync then writes every
// cached register, PDE23 at PS3 and FU21 muted (their reset state), before
// hw_params and the stream's PS0 request. Driver::resumeAfterInit is that reset
// and Driver::resyncAfterResume writes this list.
//
// The list is the cache of Linux v7.4-rc3, the kernel that plays on this machine,
// as it stands at the first resume after a boot: 85 sixteen-bit registers. Its
// regmap debugfs file showed these 85 while the part was suspended (Surface,
// kernel 7.4.0-rc3), and four more that a stream adds (below). regcache_write stores a written
// or read value unless regmap_volatile() is true, which takes a register that is
// in rt1320_readable_register and in rt1320_volatile_register. v7.4-rc3 has the
// MCU memory 0x10000000-0x10008fff, 0x1000c000-0x1000cfff and
// 0x1000d800-0x1000dfff in both, so the MCU patch, 0x1000cc46 and the parameter
// block 0x1000db00-23 are not cached and not written again, like the readable
// and volatile 0xc003, 0xc081, 0xc5c3, 0xc5c8, 0xc900, 0xd486, 0xd487, 0xd540
// and 0x3fc2bf80-83/0x3fc2bfc0-c7. The pinned v7.3 differs here: it has no MCU
// range readable (:836-945), caches all of them and would write 2,026 registers,
// 0x1000cc46 = 0x00 among them, where the running MCU keeps 0x5a under both
// systems. regcache_maple_sync writes in ascending address order, one register
// per write (use_single_write, :1054), each with the value written last, and
// after regcache_mark_dirty skips a register that holds its reg_default
// (:809-825): every cached SDCA control of the amplifier function, so the sync
// writes no SDCA control.
//
// The 85 are the preset's 77 sixteen-bit registers that are not volatile and
// 0xc480-0xc487, the indirect-read registers of rt1320_pr_read (:1244-1266) as
// the first rt1320_io_init's HV device-ID reads (:2450-2453) left them, addressing
// RT1320_HV_DEV_ID_1 (0xf623) last, so 0xc482 0xc0 runs that read once more.
// 0xc600-0xc603 are not in the list: rt1320_bus_config (:3380-3405) writes them
// at a stream prepare, so they enter Linux's cache with its first stream and its
// first resume does not carry them. Here, too, the stream start writes them
// (SdwStream).
constexpr RegValue kVcResync[] = {
    {0xc019, 0x10}, {0xc01b, 0xfc}, {0xc040, 0xff}, {0xc041, 0x7f}, {0xc042, 0xff}, {0xc043, 0xff},
    {0xc044, 0xff}, {0xc045, 0xff}, {0xc046, 0xff}, {0xc054, 0x35}, {0xc057, 0x51}, {0xc065, 0xa5},
    {0xc06b, 0x0a}, {0xc084, 0x00}, {0xc085, 0x7f}, {0xc086, 0x02}, {0xc480, 0x10}, {0xc481, 0x0c},
    {0xc482, 0xc0}, {0xc483, 0x80}, {0xc484, 0x23}, {0xc485, 0xf6}, {0xc486, 0x00}, {0xc487, 0x00},
    {0xc570, 0x08}, {0xc598, 0x04}, {0xc5d1, 0x89}, {0xc5d6, 0x01}, {0xc5d8, 0x0a}, {0xc5f6, 0x22},
    {0xc5f7, 0x22}, {0xc604, 0x40},
    {0xc609, 0x40}, {0xc700, 0xf0}, {0xc701, 0x13}, {0xc901, 0x04}, {0xca05, 0xd6}, {0xca07, 0x07},
    {0xca25, 0xd6}, {0xca27, 0x07}, {0xcc10, 0x01}, {0xd172, 0x2a}, {0xd470, 0xec}, {0xd471, 0x3a},
    {0xd474, 0x11}, {0xd475, 0x32}, {0xd478, 0xff}, {0xd479, 0x20}, {0xd47a, 0x10}, {0xd47c, 0xff},
    {0xd500, 0x17}, {0xd600, 0x01}, {0xd601, 0x02}, {0xd602, 0x03}, {0xd603, 0x04}, {0xd608, 0x03},
    {0xd609, 0x00}, {0xd610, 0x01}, {0xd64c, 0x03}, {0xd64d, 0x03}, {0xd64e, 0x03}, {0xd64f, 0x03},
    {0xd650, 0x03}, {0xd651, 0x03}, {0xd652, 0x03}, {0xdb03, 0xf0}, {0xdb05, 0x45}, {0xdb07, 0x5a},
    {0xdb08, 0x7a}, {0xdb09, 0x00}, {0xdb19, 0x02}, {0xdd08, 0xff}, {0xdd09, 0x0d}, {0xdd0a, 0xff},
    {0xdd0b, 0x0d}, {0xde03, 0x05}, {0xe801, 0x01}, {0xe802, 0xf8}, {0xe803, 0xbe}, {0xe80a, 0x01},
    {0xf080, 0xff}, {0xf081, 0xff}, {0xf082, 0xff}, {0xf083, 0xff}, {0xf084, 0x0f},
};
constexpr size_t kVcResyncCount = sizeof(kVcResync) / sizeof(kVcResync[0]);
static_assert(kVcResyncCount == 85, "the v7.4-rc3 regmap cache at the first resume");
// Audio A5's passive readout: those nine, then the registers where
// the preset's values are not the ACPI table's, then SAPU 29. Reads only. The
// value beside each address is what the same part held under Linux on this
// machine (kernel 7.4.0-rc3, read through regmap while the speakers played). For
// the registers Linux caches it is the preset's value. Three lie in the ranges of
// rt1320_volatile_register: 0x3fc2bfc0 read the 0x07 written, 0xc900
// read 0x73 in one playing capture and 0x70 in another, and 0x1000cc46 read
// 0x5a although the preset writes 0x00 (:205). SAPU 29 read mode 0x00, status
// 0x03 while playing; there is no Linux reading of it with PDE23 at PS3.
constexpr RegValue kReadoutAfterTail[] = {
    {0xe801, 0x01},                    // :154
    {0x3fc2bfc0, 0x07},                // :204
    {0xc900, 0x73},                    // :138
    {0x1000cc46, 0x5a},
    {0xc901, 0x04},                    // :137
    {0xd478, 0xff},                    // :162
    {0xdd08, 0xff}, {0xdd09, 0x0d}, {0xdd0a, 0xff}, {0xdd0b, 0x0d},   // :143-140
    {kSapuProtectionMode, 0x00},
    {kSapuProtectionStatus, 0x03},
};
constexpr size_t kAnalogReadoutCount = kVcAnalogTailCount + sizeof(kReadoutAfterTail) / sizeof(kReadoutAfterTail[0]);
constexpr RegValue analogReadoutEntry(size_t i) {
    return i < kVcAnalogTailCount ? kVcAnalogTail[i] : kReadoutAfterTail[i - kVcAnalogTailCount];
}

struct AnalogReadout {
    bool attempted = false;
    unsigned failures = 0;            // reads that were not answered; their value is not valid
    unsigned differences = 0;         // answered reads that are not Linux's value
    Xfer result[kAnalogReadoutCount] = {};
    uint8_t value[kAnalogReadoutCount] = {};
    // The nine analog registers all answered their read (the entries after them
    // are not part of it). The values are for the report: Linux writes these
    // registers and reads none of them back.
    bool tailAnswered() const {
        if (!attempted) return false;
        for (size_t i = 0; i < kVcAnalogTailCount; ++i)
            if (result[i] != Xfer::Ok) return false;
        return true;
    }
};

// The register dump: every address of the amplifier that a Linux regmap
// dump of this part holds a value for, so one boot's report can be compared with
// that dump register by register. Inclusive ranges, ascending. The first block is
// rt1320_readable_register's 16-bit cases (rt1320-sdw.c:839-892): Linux's debugfs
// dump read all of them while the speakers played on this machine (kernel
// 7.4.0-rc3), which is the evidence that reading them disturbs neither the part
// nor a running stream. The rest are the addresses Linux read one by one in the
// same state: 0x1000cc46, the MCU parameter block, the mailbox byte and the
// amplifier function's SDCA controls. Not in the list: 0xf080-0xf084, which
// Linux writes and never reads, and the MCU memory below 0x10009000.
struct AddressRange { uint32_t first, last; };
constexpr AddressRange kDumpRanges[] = {
    {0x004d, 0x004d}, {0xc000, 0xc086}, {0xc400, 0xc409}, {0xc480, 0xc48f}, {0xc4c0, 0xc4c4}, {0xc4e0, 0xc4e7},
    {0xc500, 0xc500}, {0xc560, 0xc56b}, {0xc570, 0xc570}, {0xc580, 0xc59a}, {0xc5b0, 0xc60f}, {0xc640, 0xc64f},
    {0xc670, 0xc670}, {0xc680, 0xc683}, {0xc700, 0xc76f}, {0xc800, 0xc801}, {0xc820, 0xc820}, {0xc900, 0xc901},
    {0xc920, 0xc921}, {0xca00, 0xca07}, {0xca20, 0xca27}, {0xca40, 0xca4b}, {0xca60, 0xca68}, {0xca80, 0xca88},
    {0xcb00, 0xcb0c}, {0xcc00, 0xcc12}, {0xcc80, 0xcc81}, {0xcd00, 0xcd00}, {0xcd80, 0xcd82}, {0xce00, 0xce4d},
    {0xcf00, 0xcf25}, {0xd000, 0xd403}, {0xd410, 0xd417}, {0xd470, 0xd497}, {0xd4dc, 0xd50f}, {0xd520, 0xd543},
    {0xd560, 0xd5ef}, {0xd600, 0xd663}, {0xda00, 0xda6e}, {0xda80, 0xda9e}, {0xdb00, 0xdb7f}, {0xdc00, 0xdc00},
    {0xdc20, 0xdc21}, {0xdd00, 0xdd17}, {0xde00, 0xde09}, {0xdf00, 0xdf1b}, {0xe000, 0xe847}, {0xf01e, 0xf01e},
    {0xf717, 0xf719}, {0xf720, 0xf723},
    {0x1000cc46, 0x1000cc46}, {0x1000db00, 0x1000db23}, {0x3fc2bfc0, 0x3fc2bfc0},
    {kFu21Mute1, kFu21Mute1}, {kFu21Mute2, kFu21Mute2},                       // 0x41000189, 0x4100018a
    {kPde23Request, kPde23Request},                                           // 0x41001988
    {kFunctionStatus, kFunctionStatus},                                       // 0x41080000
    {0x41080200, 0x41080200},                                                 // PPU21 posture
    {0x41081080, 0x41081080},                                                 // CS21 sample rate index
    {kSapuProtectionMode, kSapuProtectionMode}, {kSapuProtectionStatus, kSapuProtectionStatus},
    {kPde23Actual, kPde23Actual},                                             // 0x41081980
};
constexpr size_t kDumpRangeCount = sizeof(kDumpRanges) / sizeof(kDumpRanges[0]);
constexpr size_t dumpCountThrough(size_t ranges) {
    size_t n = 0;
    for (size_t i = 0; i < ranges; ++i) n += kDumpRanges[i].last - kDumpRanges[i].first + 1;
    return n;
}
constexpr size_t kDumpCount = dumpCountThrough(kDumpRangeCount);
static_assert(kDumpCount == 4523 + 1 + 36 + 1 + 9, "the dump's ranges are Linux's readable table and its 47 single reads");
// The address at position i of the dump (i < kDumpCount).
constexpr uint32_t dumpAddress(size_t i) {
    for (size_t r = 0; r < kDumpRangeCount; ++r) {
        const size_t n = kDumpRanges[r].last - kDumpRanges[r].first + 1;
        if (i < n) return kDumpRanges[r].first + uint32_t(i);
        i -= n;
    }
    return 0;
}
// The addresses one call reads while a stream plays. The caller is the playback
// service, which runs every 20 ms and must see a stream interrupt within
// Spk::kIrqLostUs (50 ms); the 21-read passive readout already runs there.
constexpr size_t kDumpChunk = 24;
// One dump, filled in kDumpRanges' order. value[i] and answered[i] belong to
// dumpAddress(i) and are valid for i < next. A read that is not answered leaves
// answered[i] 0 and the dump goes on; a timeout (the bus is dead) ends it:
// ended is set and next stays at the address that timed out.
struct RegisterDump {
    bool started = false;
    bool ended = false;
    size_t next = 0;
    unsigned failures = 0;
    uint8_t value[kDumpCount] = {};
    uint8_t answered[kDumpCount] = {};
    bool complete() const { return started && next == kDumpCount; }
    bool pending() const { return started && !ended && next < kDumpCount; }
    // Begins a dump in place. Not by assigning a new RegisterDump: that builds
    // 9 KB on the stack, and the kernel's is 16 KB.
    void restart(bool on) {
        started = on;
        ended = false;
        next = 0;
        failures = 0;
    }
};

// One address that read back another value than the table's last write to it.
struct Mismatch {
    uint32_t address;
    // The position in the init's sequence (InitSequence). In a PS0 block the
    // count goes on from the sequence's end: kVcPs0Parameters, then kVcAnalogTail.
    uint16_t index;
    uint8_t written, read;
};
constexpr size_t kMismatchListMax = 32;
struct MismatchList {
    Mismatch item[kMismatchListMax] = {};
    size_t count = 0;                 // every mismatch found; the first kMismatchListMax are in item
    size_t listed() const { return count < kMismatchListMax ? count : kMismatchListMax; }
    size_t notListed() const { return count - listed(); }
    void add(size_t index, uint32_t address, uint8_t written, uint8_t read) {
        if (count < kMismatchListMax) item[count] = {address, uint16_t(index), written, read};
        ++count;
    }
};


// What the driver read from the attached part (rt1320_io_init, rt1320-sdw.c:2420-2470).
struct Identity {
    bool done = false;
    Xfer status = Xfer::Ok;          // the first failed read, Ok when all succeeded
    uint8_t version = 0;              // 0xc404, version_id
    uint16_t devId = 0;               // 0xc406 << 8 | 0xc405
    uint8_t functionStatus = 0;       // AF04 FUNC_STATUS
    uint8_t pde23Actual = 0xff;       // PDE23 actual power state
    uint8_t fu21Mute[2] = {0xff, 0xff};
    unsigned attaches = 0, detaches = 0;
};

enum class AmpStatus : uint8_t {
    NotRun,
    Ok,
    IdentityFailed,      // the identity reads did not all succeed
    UnknownDevice,       // dev_id is not 0x6981 (rt1320_io_init's default branch, :2484-2485)
    NoTable,             // no SmartAmp init table for the enumerated class
    SiliconMismatch,     // the class's table is for the other silicon (patch selection, :1797-1801)
    NotPs3,              // PDE23 was not in PS3 before the table
    NoMcuPatch,          // a class-1 table without writes to the MCU patch window
    McuNotReady,         // KR0_INT_READY never read 0x1f
    NotMuted,            // VC: an FU21 mute did not read 1 before the preset's PDE23 PS0 request
    Ps0Failed,           // VC: the preset's PDE23 PS0 request was not acknowledged or never took effect
    Ps3Failed,           // VC: PDE23 did not return to PS3 after the preset's PS0 phase
    WriteFailed,         // a table write was NAKed, ignored, timed out or lost its page
    StatusWriteFailed,   // the FUNC_STATUS write-back failed
    AmpNotInitialized,   // SmartMic only: the amplifier table before it did not go in
};
const char *statusName(AmpStatus s);

// One reading of SAPU 29: both controls or neither. A failed read names the
// control it failed at and leaves the values invalid.
struct SapuReading {
    bool valid = false;
    uint8_t mode = 0, status = 0;
    Xfer result = Xfer::Ok;
    uint32_t failedAddress = 0;
    bool attempted = false;
};
SapuReading readProtection(SoundWireLink &link, Peripheral &p);

// The two ProtectionStatus values the SOF playback stream unmutes and keeps
// playing under (PlaybackStream::prepareCueAmp, servicePlayback, the cue's
// mid-tone read): bit 1 set and no bit above it.
//
// 0x03 is what SAPU 29 read on this machine under Linux while the speakers
// played (kernel 7.4.0-rc3, the value kReadoutAfterTail carries). 0x02 is what
// the same amplifier has answered to the stream's read at PS0 after this
// driver's init, which writes Linux's preset in Linux's order. The two differ in bit 0,
// and Linux's rt1320-sdw.c, which never reads the control, gives the bit no
// meaning. No Linux playback was read at 0x02; allowing playback at that
// value is specific to this device.
//
// Every other answer keeps the speakers muted: 0x00 and 0x01 lack bit 1, and a
// value above 0x03 carries a bit neither reading has shown.
constexpr uint8_t kSapuStatusPlayable = 0x03;
constexpr uint8_t kSapuStatusPlayableBit0Clear = 0x02;
// True for an answered reading with one of those two statuses. A failed read is
// not playable.
constexpr bool protectionPlayable(const SapuReading &s) {
    return s.valid && (s.status == kSapuStatusPlayable || s.status == kSapuStatusPlayableBit0Clear);
}

// Audio A6c: what writing the PS0-phase entries did. The entries are
// kVcPs0Parameters (tableEntries of them), then kVcAnalogTail.
struct Ps0Block {
    size_t entries = 0, written = 0;
    size_t tableEntries = 0, analogWritten = 0;
    // readCount addresses were compared (the parameters Rt1320Readback.hpp does
    // not exclude and the nine analog registers), mismatches of them read back
    // another value.
    size_t readCount = 0, mismatches = 0, analogMismatches = 0, excluded = 0;
    MismatchList mismatchList, excludedList;
    Xfer result = Xfer::Ok;
    uint32_t failedAddress = 0;      // the NAKed or unanswered access, or the first compared address that read back another value
    uint8_t mismatchValue = 0;
    // Every write went through and every compared address read back what was
    // written. For the report: a difference (result Ok, mismatches listed) decides
    // nothing, a write or read that was not answered (result) ends the phase.
    bool complete = false;
};

// What the amplifier init did (Audio A5).
struct AmpReport {
    AmpStatus status = AmpStatus::NotRun;
    unsigned attempts = 0;
    uint8_t classId = 0;
    bool vc = false;                  // VC silicon sequencing (MCU-ready wait)
    size_t entries = 0, written = 0;  // the init's sequence (InitSequence) and how far it got
    size_t failedIndex = 0;
    uint32_t failedAddress = 0;
    Xfer failedResult = Xfer::Ok;
    // VC: the writes that precede the MCU-ready wait, which is all of them
    // (entries). 0 on VA/VB and until the sequence is known.
    size_t mcuWaitIndex = 0;
    unsigned kr0Polls = 0;
    uint8_t kr0 = 0;                  // KR0_INT_READY, last read
    uint8_t functionStatusBefore = 0, functionStatusAfter = 0;
    uint8_t pde23Before = 0xff, pde23AtMcu = 0xff, pde23After = 0xff;
    uint8_t fu21Mute[2] = {0xff, 0xff};
    // tableHash names the sequence written (every address); the readback is compared
    // over the addresses Rt1320Readback.hpp does not exclude: comparedHash is the
    // sequence's value for them, readbackHash what was read, readbackCount how many they are
    // and readbackMismatches how many differ. The excluded addresses are read too
    // and their differences listed. All of it is a recorded reading: Linux writes
    // the preset and never reads it back (rt1320_vc_preset, :2340-2374), so no
    // difference keeps the amplifier from starting.
    uint64_t tableHash = 0, comparedHash = 0, readbackHash = 0;
    size_t readbackCount = 0, readbackMismatches = 0, readbackExcluded = 0;
    MismatchList readbackList, readbackExcludedList;
    bool readbackComplete = false;
    size_t firstMismatchIndex = 0;
    uint32_t firstMismatchAddress = 0;
    uint8_t firstMismatchValue = 0;
    uint64_t durationUs = 0;
    // Audio A7: the verification when an attach kept its preset or before
    // the legacy speaker powers again after a fault or detach. In diagnostics
    // builds the table's addresses are read back and hashed as at A5, for the
    // report; a verification fails on what verifyAmplifier names, and then the
    // amplifier stays withdrawn until a later attach passes verification or
    // rewrites the preset.
    unsigned verifies = 0, verifyFailures = 0;
    bool withdrawn = false;
    uint64_t verifyHash = 0;
    size_t verifyMismatches = 0, verifyCount = 0, verifyExcluded = 0;
    MismatchList verifyList, verifyExcludedList;
    // Audio A6c: after a completed PS0 phase the verification also reads the nine
    // analog registers, for the report; it refuses when one of them does not answer.
    AnalogReadout verifyAnalog;
    uint32_t verifyFirstMismatchAddress = 0;
    uint8_t verifyFirstMismatchValue = 0;
    // Attachments after the first completed init (Audio A8) and whether the
    // preset was rewritten (FUNCTION_NEEDS_INITIALIZATION set) or only verified.
    unsigned reinits = 0;
    bool rewritten = false;
    // Audio A5a: SAPU 29 after the table write, PDE23 at PS3.
    SapuReading sapu;
    // The preset's PS0 phase is in: a VC init that ended Ok wrote it (ps0Phase),
    // and VA/VB silicon, which has none, is marked by the speaker's first start.
    // Every init starts from false, so one that fails leaves it false.
    bool ps0Done = false;
    Ps0Block ps0;                     // the last PS0 phase's writes and readback
    // Audio A5: the readout's registers (analogReadoutEntry) as the part
    // has them after this attach's init (PDE23 at PS3), after the PS0 phase (back
    // at PS3) and at the latest stream start's first protection poll, while the
    // speakers play (PDE23 at PS0, FU21 unmuted), the state Linux's values were
    // read in. Reads only; they decide nothing.
    AnalogReadout analogAfterInit, analogAfterPs0, analogWhilePlaying;
    // KR0_INT_READY once the SmartMic table followed the VC amplifier preset: the
    // table's writes reach a part whose MCU already runs.
    bool kr0AfterMicRead = false;
    uint8_t kr0AfterMic = 0;
    // The rewrite of Linux's cached registers on the attach that follows a bus
    // reset (Driver::resyncAfterResume): how many writes it is and how many went
    // out, and SAPU 29 read once after the last of them, PDE23 at PS3.
    // resyncEntries is 0 when no rewrite was started.
    size_t resyncEntries = 0, resyncWritten = 0;
    SapuReading sapuAfterResync;
};

// The writes of one amplifier init that go out with PDE23 at PS3, in order.
// VC silicon (class 1): kVcPresetVendor, the MCU patch, kVcPresetMailbox, which
// is rt1320_vc_blind_write up to its PDE23 PS0 request (rt1320-sdw.c:115-206)
// with the patch where rt1320_vc_preset loads it (:2350-2351); the init then
// writes the preset's PS0 phase (Driver::ps0Phase). The patch bytes
// are the class's ACPI table's writes to the patch window: Linux takes them from
// realtek/rt1320/rt1320-patch-code-vc.bin, which holds the same records as this
// machine's table (tests/RealDsdtCheck.cpp compares them), and the table is at
// hand where a firmware file is not.
// VA/VB silicon (class 0): the class's ACPI table as it stands (patch only).
struct InitSequence {
    const RegValue *before = nullptr;
    size_t beforeCount = 0;
    InitTable patch;                  // a view into the ACPI table; it must outlive the sequence
    const RegValue *after = nullptr;
    size_t afterCount = 0;
    size_t count() const { return beforeCount + patch.count + afterCount; }
    uint32_t address(size_t i) const { return entry(i).address; }
    uint8_t value(size_t i) const { return entry(i).value; }
    RegValue entry(size_t i) const {
        if (i < beforeCount) return before[i];
        i -= beforeCount;
        if (i < patch.count) return {patch.address(i), patch.value(i)};
        return after[i - patch.count];
    }
};
// The sequence for one class's ACPI table. VC: the table's first run of writes
// to the patch window is the patch (in this machine's table all 1904 of them are
// one run, between 0xd609 and 0x3fc2bf83); a table without one gives an empty
// sequence. The rest of a class-1 table is not written.
InitSequence initSequence(const InitTable &acpi, bool vc);

// FNV-1a 64 over (address as __le32, value) for the entries that are the last
// write to their address, in sequence order: the state the init leaves behind.
uint64_t tableHash(const InitSequence &s);
// The same over the addresses the readback compares (Rt1320Readback.hpp).
uint64_t comparedHash(const InitSequence &s);

// The RT1320 as the codec driver: rt1320_update_status (rt1320-sdw.c:2535-2552)
// runs rt1320_io_init on attach: the identity reads, then (Audio A5) the
// initialisation write for the enumerated class (InitSequence and, on VC, the
// preset's PS0 phase), which ends with PDE23 in PS3 and never writes FU21.
// Audio A4: the SmartMic (AF02) init table of the
// enumerated class, after the amplifier's.
struct MicInitReport {
    AmpStatus status = AmpStatus::NotRun;   // Ok, NoTable, IdentityFailed, UnknownDevice, WriteFailed or AmpNotInitialized
    unsigned attempts = 0;
    uint8_t classId = 0;
    // Ok: written + heldBack == entries. heldBack counts the table's entries for
    // vcWrittenBeforeMcuOnly registers, left out on VC because the MCU runs.
    size_t entries = 0, written = 0, heldBack = 0, failedIndex = 0;
    uint32_t failedAddress = 0;
    Xfer failedResult = Xfer::Ok;
    uint8_t functionStatus = 0xff;          // AF02 FUNC_STATUS after the table (read only)
    uint64_t tableHash = 0;
};

// Driver::resumeAfterInit, for the report: what stopping the bus and starting it
// again returned, and whether the part attached again within the timeout.
struct ResumeReport {
    bool attempted = false;
    LinkStatus linkDown = LinkStatus::NotRun, linkUp = LinkStatus::NotRun;
    // The clock stop before the power-down and what the start found after it
    // (SoundWireLink::clockStop). contextKept: the part never left the bus, so
    // reattached is true without a second attach and kVcResync was not written.
    ClockStopReport clockStop;
    bool reattached = false;
    uint64_t durationUs = 0;   // from the bus stop to the end of the attach that followed
};

// Told when the peripheral that finished initialisation drops off the bus.
struct DetachListener {
    virtual void detached() = 0;
    // The part answers again: runs before updateStatus identifies or writes it so
    // any deferred mute and PS3 finish first.
    virtual void reattached(Peripheral &) {}
protected:
    ~DetachListener() = default;
};

class Driver final : public PeripheralDriver {
public:
    explicit Driver(SoundWireLink &link, Delay &delay) : link_(link), delay_(delay) {}
    void updateStatus(Peripheral &p, SlaveStatus status) override;
    // Audio A5: the SmartAmp (AF04) ACPI init tables by peripheral class; none =
    // identity only. Class 0's is written as it stands, class 1's gives the MCU
    // patch of Linux's VC preset (InitSequence). The tables must outlive the driver.
    void setInitTables(const InitTable *class0, const InitTable *class1) {
        tables_[0] = class0;
        tables_[1] = class1;
    }
    // Audio A4: the SmartMic (AF02) init tables by class, written after the amplifier's.
    void setMicTables(const InitTable *class0, const InitTable *class1) {
        micTables_[0] = class0;
        micTables_[1] = class1;
    }
    void setDetachListener(DetachListener *l) { listener_ = l; }
    void setCaptureDetachListener(DetachListener *l) { captureListener_ = l; }
    // Linux's first runtime suspend and resume of a VC part (kVcResync's header):
    // the bus goes into clock stop, the link is powered down and started again
    // with a bus reset, and the attach
    // that follows runs rt1320_io_init's second pass and the rewrite of
    // kVcResync. Called once, after the first attach's init ended Ok and before
    // anything else uses the link, under the gate that serializes the link (the
    // kext's start action); it sleeps up to TIMEOUTUS for the attach. Returns
    // ready(): false when the part did not attach again, which leaves the
    // amplifier and the capture refused. Does nothing on VA/VB silicon or after
    // an init that did not end Ok.
    bool resumeAfterInit(uint32_t timeoutUs);
    const ResumeReport &resume() const { return resume_; }
    // Audio A7: checks whether a part that did not report
    // FUNCTION_NEEDS_INITIALIZATION on its last attach still answers cleanly. In
    // diagnostics builds it reads the init sequence's addresses back and lists the
    // differences, for the report only. What it decides by is FUNC_STATUS as the
    // last attach read it (rt1320_io_init, :2468-2473): a part that reported
    // FUNCTION_NEEDS_INITIALIZATION without a completed rewrite, or whose
    // FUNC_STATUS could not be read, fails verification. Once the PS0 phase is done
    // the nine analog registers are read as well: their values are listed, and a
    // read that is not answered withdraws the amplifier. Reads only.
    bool verifyAmplifier(Peripheral &p);
    // What Linux has when rt1320_io_init and rt1320_dev_resume return, and no
    // more: every write of the table acknowledged, the MCU-ready wait satisfied
    // (:2355-2365), on VC the preset's PS0 phase written and PDE23 back at PS3
    // (:207-254) and FUNCTION_NEEDS_INITIALIZATION written back (:2488-2490), all
    // of which is AmpStatus::Ok, and not withdrawn by a detach, a failed re-attach
    // verification or a failed kVcResync. The
    // readback is not part of it: Linux's regmap_write (:2368) is never followed
    // by a read of the same register, and its cache (REGCACHE_MAPLE, :1052)
    // answers a later read of a non-volatile register with the value written.
    // The callers check the attach state (link attached, ready()) themselves.
    bool amplifierReady() const { return amp_.status == AmpStatus::Ok && !amp_.withdrawn; }
    // Linux's VC preset writes with PDE23 at PS0, FU21 muted
    // (rt1320_vc_blind_write, :207-254), the MCU parameter block 0x1000db00-0x1000db23
    // and 0xd540 (:208-244, kVcPs0Parameters), then nine analog registers
    // (:245-253, kVcAnalogTail). The VC init writes them as Linux's does, once,
    // between the MCU-ready wait and the FUNC_STATUS write-back (ps0Phase);
    // Linux's stream start only powers PDE23 up (rt1320_pde23_event, :2582-2608)
    // and writes none of them, and neither does a stream start here. True once a
    // VC init knows its sequence. VA/VB silicon has no such phase
    // (rt1320_vab_preset, :1855-1871).
    bool ps0PhaseNeeded() const { return amp_.vc && amp_.mcuWaitIndex; }
    bool ps0Done() const { return amp_.ps0Done; }
    void setPs0Done() { amp_.ps0Done = true; }
    // The PS0 phase went through and PDE23 is back at PS3: marks it done and takes
    // the passive analog readout (reads only; a failed read is recorded).
    void finishPs0(Peripheral &p);
    // The speaker's owner-present PS0-only command (Speaker::ps0Only): writes
    // kVcPs0Parameters, then kVcAnalogTail, in Linux's order, a second time after
    // the init's, then reads each address back and lists the differences (Linux
    // reads none back; they decide nothing). The caller holds PDE23 at PS0 with
    // both FU21 mutes on. No stream start calls it.
    Ps0Block writePs0Block(Peripheral &p);
    // The passive readout while the amplifier plays, for the report: the caller is
    // the playback stream's first protection poll after a start, PDE23 at PS0 and
    // FU21 unmuted, under the gate that serializes its other codec accesses. Each
    // call replaces the last readout, so the report shows the stream that plays
    // and not only the first one since the init. Reads only; a read that fails is
    // recorded and nothing else changes.
    void readoutWhilePlaying(Peripheral &p);
    // The register dump while the amplifier plays, for the report. The
    // playback service calls it, under the same gate as readoutWhilePlaying, on
    // each of its runs that has no protection poll to make, while
    // playingDump().pending(): one call reads the next kDumpChunk addresses.
    // readoutWhilePlaying starts a dump, so every stream start takes its own; a
    // stream that stops first leaves it short (next < kDumpCount). Reads only.
    void dumpWhilePlaying(Peripheral &p);
    // The dump taken at the end of the attach that wrote last (the one after
    // resumeAfterInit's bus reset, or an init no reset follows), PDE23 at PS3, and
    // the one of the last stream. Neither is started unless enableRegisterDump was
    // called before the attach: a dump is about 4,600 bus reads at each init and
    // again in the first seconds of each stream, which only a boot that is to be
    // compared with a Linux dump needs (boot argument bigsurfaudiodump=1).
    // Diagnostics builds only.
    void enableRegisterDump() { dumpEnabled_ = true; }
    const RegisterDump &initDump() const { return dumpAfterInit_; }
    const RegisterDump &playingDump() const { return dumpWhilePlaying_; }
    const Identity &identity() const { return id_; }
    const AmpReport &amp() const { return amp_; }
    const MicInitReport &mic() const { return mic_; }
    bool ready() const { return hwInit_; }

private:
    SoundWireLink &link_;
    Delay &delay_;
    bool hwInit_ = false;
    bool versionRead_ = false;
    // rt1320->first_hw_init (rt1320-sdw.c:2429, 2518, 3648): true once an attach
    // completes initialization, separating initial bring-up from every re-attach.
    bool firstHwInit_ = false;
    // The last attach read FUNCTION_NEEDS_INITIALIZATION (or could not read
    // FUNC_STATUS) and no amplifier init of that attach wrote it back.
    bool needsInit_ = false;
    const InitTable *tables_[2] = {nullptr, nullptr};
    const InitTable *micTables_[2] = {nullptr, nullptr};
    DetachListener *listener_ = nullptr;
    DetachListener *captureListener_ = nullptr;
    Identity id_;
    AmpReport amp_;
    MicInitReport mic_;
    void identify(Peripheral &p);
    void initMic(Peripheral &p, bool ampFailed);
    void initAmplifier(Peripheral &p);
    // The class's sequence; false when the class has no ACPI table.
    bool sequenceFor(const Peripheral &p, InitSequence &s) const;
    AmpStatus writeSequence(Peripheral &p, const InitSequence &s);
    void readBack(Peripheral &p, const InitSequence &s);
    struct Readback {
        bool complete = false;
        size_t compared = 0, excluded = 0;
        MismatchList mismatches, excludedMismatches;
        uint64_t hash = 0;            // over the compared addresses
    };
    Readback readSequence(Peripheral &p, const InitSequence &s);
    AnalogReadout readAnalog(Peripheral &p);
    // Not in AmpReport: a dump is 9 KB and the report is copied by value.
    RegisterDump dumpAfterInit_, dumpWhilePlaying_;
    bool dumpEnabled_ = false;
    void dumpStep(Peripheral &p, RegisterDump &d, size_t budget);
    bool pdeTransition(Peripheral &p, uint8_t state);
    AmpStatus ps0Phase(Peripheral &p);
    void resyncAfterResume(Peripheral &p, uint8_t pde23, const uint8_t mute[2]);
    // True after a first init that Linux's suspend and resume follow.
    bool resumeWanted() const { return amp_.vc && amp_.status == AmpStatus::Ok && !resume_.attempted; }
    ResumeReport resume_;
    Ps0Block ps0Block(Peripheral &p);
};

}  // namespace Rt1320
}  // namespace BigSurfAudio
