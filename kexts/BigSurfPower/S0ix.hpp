#pragma once
#include "Firmware.hpp"

namespace bsp { namespace s0ix {

constexpr uint32_t SurfacePwrmBase = 0xfe000000;
constexpr uint32_t PwrmLength = 0x2708;
constexpr uint32_t SlpS0 = 0x193c;
constexpr uint32_t SlpS0StepUS = 122;
constexpr uint32_t LpmEnable = 0x1798;
// Lunar Lake lnl_socm_reg_map uses pmc_core_substate_res_show's mode-indexed counters.
constexpr uint32_t LpmResidency = 0x17a0;
template<class Read, size_t N>
void captureLpmResidency(uint32_t enable, uint32_t (&ticks)[N], Read read) {
    for (unsigned mode = 0; mode < N; ++mode)
        if (enable & (1U << mode)) ticks[mode] = read(LpmResidency + 4 * mode);
}

// LNL uses TGL_PMC_LPM_RES_COUNTER_STEP_X2 (61 half-microseconds); subtract before scaling to handle wrap.
inline uint64_t lpmResidencyUS(uint32_t before, uint32_t after) {
    return uint64_t(uint32_t(after - before)) * 61 / 2;
}

constexpr uint32_t LpmPriority = 0x179c;
// Linux lnl_socm_reg_map and lnl_lpm_maps, in hardware status-register order.
// core.h LPM_STS_LATCH_MODE (bit 31 of LpmLatchMode 0x16f8): 0 latches LpmStatus (0x1700) on Package C10 entry,
// 1 latches LpmStatus on entry into the enabled LPM substate(s) selected in bits 7:0 (pmc_core_lpm_latch_mode_show,
// drivers/platform/x86/intel/pmc/core.c:1113-1140).
constexpr uint32_t LpmLatchMode = 0x16f8, LpmStatus = 0x1700, LpmLiveStatus = 0x175c;
constexpr uint32_t LpmLatchModeBit = 1U << 31;
constexpr unsigned LpmStatusWords = 14;
struct LpmSnapshot {
    uint32_t latchMode {}, latched[LpmStatusWords] {}, live[LpmStatusWords] {};
};

enum class LpmLatchSource : uint8_t { None = 0, C10 = 1, Substate = 2, Mixed = 3 };

inline const char *lpmLatchSourceName(LpmLatchSource source) {
    switch (source) {
        case LpmLatchSource::C10: return "c10";
        case LpmLatchSource::Substate: return "lpm";
        case LpmLatchSource::Mixed: return "mixed";
        default: return "none";
    }
}

inline LpmLatchSource classifyLpmLatch(bool entryValid, uint32_t entryMode, bool exitValid, uint32_t exitMode) {
    if (!entryValid || !exitValid) return LpmLatchSource::None;
    const bool entrySub = (entryMode & LpmLatchModeBit) != 0;
    const bool exitSub = (exitMode & LpmLatchModeBit) != 0;
    if (entrySub != exitSub) return LpmLatchSource::Mixed;
    if (!exitSub) return LpmLatchSource::C10;
    return entryMode == exitMode ? LpmLatchSource::Substate : LpmLatchSource::Mixed;
}

// True only when LpmStatus (0x1700) is guaranteed to have been re-latched during this interval rather than retaining
// an earlier boot/interval capture (#1052): in c10 mode, Package C10 residency must advance; in selected-substate
// mode, at least one selected enabled LPM substate's residency counter must advance.
template <size_t N>
inline bool lpmLatchCapturedInInterval(LpmLatchSource source, uint32_t exitMode, uint32_t enabledModes,
                                       bool pkgC10Valid, uint64_t pkgC10Entry, uint64_t pkgC10Exit,
                                       const uint32_t (&lpmEntry)[N], const uint32_t (&lpmExit)[N]) {
    if (source == LpmLatchSource::C10) return pkgC10Valid && pkgC10Exit != pkgC10Entry;
    if (source != LpmLatchSource::Substate) return false;
    const uint32_t selected = exitMode & enabledModes & uint32_t((1ULL << N) - 1ULL);
    for (size_t mode = 0; mode < N; ++mode)
        if ((selected & (1U << mode)) && lpmExit[mode] != lpmEntry[mode]) return true;
    return false;
}

template<class Read> void captureLpm(LpmSnapshot &snapshot, Read read) {
    snapshot.latchMode = read(LpmLatchMode);
    for (unsigned i = 0; i < LpmStatusWords; ++i) {
        snapshot.latched[i] = read(LpmStatus + 4 * i);
        snapshot.live[i] = read(LpmLiveStatus + 4 * i);
    }
}

// ABI 102 InterruptStats increments the counter of each vector in IRR or ISR.
// The BSP owns the scratch array and clears each used counter for the next cycle.
inline void collectPendingVectors(uint64_t (&counts)[256], uint32_t (&words)[8]) {
    for (unsigned i = 0; i < 256; ++i) {
        if (counts[i]) {
            words[i / 32] |= uint32_t(1) << (i % 32);
            counts[i] = 0;
        }
    }
}
// Lunar Lake lnl_blk_maps (drivers/platform/x86/intel/pmc/lnl.c): 105 blocker counters from 0x2004 through 0x21a8,
// including lnl_rsc_status_map (0x2084..0x20a0) and lnl_signal_status_map (0x218c..0x21a8), skipping only the second
// DWORD (0x20fc) of the two-slot GPIOCOM5_VNN_REQ_STS entry at 0x20f8 (#1052).
constexpr uint32_t FirstBlocker = 0x2004;
constexpr uint32_t LastBlocker = 0x21a8;
constexpr uint32_t GpioCom5SecondSlot = 0x20fc;
constexpr uint32_t LowPowerS0 = 1U << 21;
constexpr uint16_t LidGpeStatus = 0x1865;
constexpr uint16_t LidGpeEnable = 0x1875;
constexpr uint8_t LidGpeMask = 1U << 6;
constexpr unsigned SurfaceSuspendHint = 0x60;

// FADT GPE0 block of the Surface (surfaceWakeFadt checks 0x1860, length 0x20): four status DWORDs, then four
// enable DWORDs. Status bits are write-one-to-clear, so reading them changes nothing.
constexpr uint16_t Gpe0Status = 0x1860, Gpe0Enable = 0x1870;
constexpr unsigned Gpe0Words = 4;
constexpr unsigned LidGpe = 0x2e;   // the bit LidGpeMask names at LidGpeStatus

// LTR_IGN of the Lunar Lake PMC (Linux lnl_reg_map: CNP_PMC_LTR_IGNORE_OFFSET, with LNL_NUM_IP_IGN_ALLOWED = 27 as
// the highest IP index). A set bit makes the PMC disregard that IP's latency tolerance when it decides on S0ix.
constexpr uint32_t LtrIgnore = 0x1b0c;
constexpr uint32_t LtrIgnoreAll = 0x0fffffff;   // GENMASK(27, 0)
constexpr uint32_t LtrMe = 1U << 6;

// The latency tolerance registers Linux's pmc_core_ltr_show reads on Lunar Lake, in lnl_ltr_show_map order
// (drivers/platform/x86/intel/pmc/lnl.c): entry i is the IP whose tolerance bit i of LTR_IGN disregards, for i up
// to 27. The last two have no ignore bit and are the PMC's own results: CURRENT_PLATFORM, the tolerance it passes
// on to the processor, and AGGREGATED_SYSTEM. A register holds two 16-bit fields, snoop in the low half and
// non-snoop in the high half. In a field, bit 15 says the IP states a requirement, bits 12:10 are the scale and
// bits 9:0 the value: value * 2^(5 * scale) ns, scale 0 to 5 (Linux convert_ltr_scale). Reading them changes
// nothing.
constexpr unsigned LtrRegisters = 30;
constexpr uint32_t LtrOffset[LtrRegisters] = {
    0x1b60,  //  0 SOUTHPORT_A
    0x1b64,  //  1 SOUTHPORT_B
    0x1b68,  //  2 SATA
    0x1b6c,  //  3 GIGABIT_ETHERNET
    0x1b70,  //  4 XHCI
    0x1c00,  //  5 SOUTHPORT_F
    0x1b78,  //  6 ME
    0x1b7c,  //  7 SATA1
    0x1b80,  //  8 SOUTHPORT_C
    0x1b84,  //  9 HD_AUDIO
    0x1bf0,  // 10 CNV
    0x1b8c,  // 11 LPSS
    0x1b94,  // 12 SOUTHPORT_D
    0x1b98,  // 13 SOUTHPORT_E
    0x1b90,  // 14 SATA2
    0x1b9c,  // 15 ESPI
    0x1ba0,  // 16 SCC
    0x1ba4,  // 17 ISH
    0x1bf8,  // 18 UFSX2
    0x1bf4,  // 19 EMMC
    0x1bfc,  // 20 WIGIG
    0x1c04,  // 21 THC0
    0x1c08,  // 22 THC1
    0x1b74,  // 23 SOUTHPORT_G
    0x1bac,  // 24 ESE
    0x1c0c,  // 25 IOE_PMC
    0x1be4,  // 26 DMI3
    0x1b88,  // 27 OSSE
    0x1b50,  // 28 CURRENT_PLATFORM
    0x1b54,  // 29 AGGREGATED_SYSTEM
};

// `ltr` receives the LtrRegisters registers in table order and `ignore` LTR_IGN. Read: uint32_t read(uint32_t).
template<class Read> void captureLtr(uint32_t (&ltr)[LtrRegisters], uint32_t &ignore, Read read) {
    ignore = read(LtrIgnore);
    for (unsigned i = 0; i < LtrRegisters; ++i) ltr[i] = read(LtrOffset[i]);
}

// The LTR_IGN value of the running system, kept while a sleep holds the all-ignore value. `held` keeps a second
// hold from saving the all-ignore value as if it were the running one, which would leave every LTR ignored
// after the wake.
struct LtrHold {
    uint32_t saved {};
    bool held {};
};

// Linux pmc_core_suspend with its default ltr_ignore_all_suspend: pmc_core_ltr_ignore_all sets every ignore bit,
// then clears the ME bit again (ignoring ME keeps PCH platforms out of the deeper substates). cnl_suspend's GBE
// bit (3) is inside the all-ignore mask. Io: uint32_t read(uint32_t offset); void write(uint32_t offset, uint32_t).
// Two callers hold it, each with its own LtrHold: the Deep Idle sleep and the runtime standby interval. Their
// holds never overlap (BigSurfPower.cpp standbyLtr), which is what lets each save the running value.
template<class Io> void holdLtr(LtrHold &hold, Io &io) {
    if (hold.held) return;
    hold.saved = io.read(LtrIgnore);
    hold.held = true;
    io.write(LtrIgnore, (hold.saved | LtrIgnoreAll) & ~LtrMe);
}

// Linux pmc_core_ltr_restore_all. Linux's cnl_resume then clears the GBE bit it set in cnl_suspend; this writes
// the saved value back unchanged, which differs only if firmware had set that bit itself.
template<class Io> void releaseLtr(LtrHold &hold, Io &io) {
    if (!hold.held) return;
    io.write(LtrIgnore, hold.saved);
    hold.held = false;
}

// Linux intel_pmc_core uses LPIT to locate the primary PMC when SSRAM is unavailable.
// Map only the Lunar Lake aperture named by the Surface LPIT, with no default-address fallback.
inline bool validTable(const uint8_t *bytes, size_t size, const char (&signature)[5], size_t min) {
    if (!bytes || size < min || size > 65536 || firmware::u32(bytes + 4) != size) return false;
    for (unsigned i = 0; i < 4; ++i) if (bytes[i] != signature[i]) return false;
    uint8_t checksum = 0;
    for (size_t i = 0; i < size; ++i) checksum += bytes[i];
    return checksum == 0;
}

inline bool hasLowPowerS0(const uint8_t *bytes, size_t size) {
    return validTable(bytes, size, "FACP", 116) && (firmware::u32(bytes + 112) & LowPowerS0);
}

inline bool surfaceWakeFadt(const uint8_t *bytes, size_t size) {
    // Legacy GPE0 and X_GPE0 name the same SystemIO block. The extended width is zero on this firmware.
    return hasLowPowerS0(bytes, size) && size >= 232 && bytes[46] == 9 && !bytes[47] &&
        firmware::u32(bytes + 80) == 0x1860 && bytes[92] == 0x20 && bytes[220] == 1 &&
        !bytes[221] && !bytes[222] && bytes[223] == 1 &&
        firmware::u32(bytes + 224) == 0x1860 && !firmware::u32(bytes + 228);
}

inline bool hasSuspendHint(const CPU &cpu, const firmware::Candidate *states, unsigned count) {
    if (!c1Supported(cpu) || !(cpu.features & (1U << 2)) || !cpu.invariantTSC ||
        !mwaitHint(cpu.mwait, SurfaceSuspendHint) || count > firmware::MaxStates) return false;
    for (unsigned i = 0; i < count; ++i) {
        const auto &state = states[i];
        if (state.valid && state.type == 3 && state.hint == SurfaceSuspendHint && state.latencyUS && !state.busMasterCheck)
            return true;
    }
    return false;
}

inline uint32_t pwrmBase(const uint8_t *bytes, size_t size) {
    constexpr size_t TableHeader = 36, StateHeader = 16, NativeLength = 56, Counter = 36;
    if (!validTable(bytes, size, "LPIT", TableHeader + NativeLength)) return 0;
    uint32_t base = 0;
    for (size_t i = TableHeader; i < size;) {
        if (size - i < StateHeader) return 0;
        const auto *state = bytes + i;
        const uint32_t length = firmware::u32(state + 4);
        if (length < StateHeader || length > size - i) return 0;
        if (firmware::u32(state) == 0) {
            if (length != NativeLength) return 0;
            const auto *gas = state + Counter;
            if (firmware::u32(state + 12) == 0 && gas[0] == 0) {
                // SystemMemory, 32 bits at bit 0, DWORD access (or unspecified), no high address word.
                if (base || gas[1] != 32 || gas[2] || (gas[3] != 3 && gas[3] != 0) ||
                    firmware::u32(gas + 4) != SurfacePwrmBase + SlpS0 || firmware::u32(gas + 8)) return 0;
                base = firmware::u32(gas + 4) - SlpS0;
            }
        }
        i += length;
    }
    return base;
}

constexpr uint64_t microseconds(uint32_t ticks) { return uint64_t(ticks) * SlpS0StepUS; }

// Linux lnl_blk_maps starts at 0x2004 and reads only the first DWORD for the two-slot GPIOCOM5 entry.
constexpr bool isBlockerSlot(uint32_t offset) {
    return offset >= FirstBlocker && offset <= LastBlocker && !(offset % 4) && offset != GpioCom5SecondSlot;
}
static_assert(LastBlocker + 4 <= PwrmLength && SlpS0 + 4 <= PwrmLength && LpmEnable + 4 <= PwrmLength &&
                  LtrIgnore + 4 <= PwrmLength, "PMC registers fit in the Lunar Lake aperture");
constexpr bool ltrRegistersFit(unsigned i = 0) {
    return i == LtrRegisters || (LtrOffset[i] + 4 <= PwrmLength && !(LtrOffset[i] % 4) && ltrRegistersFit(i + 1));
}
static_assert(ltrRegistersFit(), "LTR registers fit in the Lunar Lake aperture");

struct DsmUUID { uint8_t bytes[16]; uint32_t queryRevision; };
constexpr DsmUUID Microsoft {{0x56, 0x0d, 0xe0, 0x11, 0x64, 0xce, 0xce, 0x47,
                              0x83, 0x7b, 0x1f, 0x89, 0x8f, 0x9a, 0xa4, 0x61}, 0};
constexpr DsmUUID Intel {{0xa0, 0x40, 0xeb, 0xc4, 0xd2, 0x6c, 0xe2, 0x11,
                          0xbc, 0xfd, 0x08, 0x00, 0x20, 0x0c, 0x9a, 0x66}, 1};

inline uint32_t dsmMask(const uint8_t *bytes, size_t size) {
    if (!bytes || size == 0 || size > 4 || !(bytes[0] & 1U)) return 0;
    uint32_t mask = 0;
    for (size_t i = 0; i < size; ++i) mask |= uint32_t(bytes[i]) << (8 * i);
    return mask;
}

} }
