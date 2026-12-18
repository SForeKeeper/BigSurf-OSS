// SPDX-License-Identifier: MIT
// Shared definitions for the freestanding BigSurfXe glue core (PLAN.md D27).
//
// Everything under glue/core compiles both into the kext and on the host: C++17 without exceptions, RTTI,
// static constructors, the standard library or operator new. Storage is owned by the caller. The only
// headers used are <stddef.h> and <stdint.h>.
#ifndef BSXE_CORE_HPP
#define BSXE_CORE_HPP

#include <stddef.h>
#include <stdint.h>

namespace bsxe {

// XNU errno values returned to sysctl writers (XNU bsd/sys/errno.h). These are not the BSXE_E* values of the
// xe-facing C ABI (bsxe_hooks.h, PLAN.md D29); the core never hands these to xe.
constexpr int kEPERM = 1;
constexpr int kENOENT = 2;
constexpr int kEIO = 5;
constexpr int kEBUSY = 16;
constexpr int kENODEV = 19;
constexpr int kEINVAL = 22;
constexpr int kERANGE = 34;

// Stage result values (glue-plan.md §2). 0 = not run, 1 = pass, negative = failure.
constexpr int32_t kRcNotRun = 0;
constexpr int32_t kRcPass = 1;
constexpr int32_t kRcPteHash = -1001;       // GGTT PTEs behind the scanout changed
constexpr int32_t kRcFrameStopped = -1002;  // frame counter did not advance
constexpr int32_t kRcPlaneRegs = -1003;     // pipe/plane registers changed
constexpr int32_t kRcForcewakeBusy = -1004; // a forcewake ack was set at probe
constexpr int32_t kRcDmaRefused = -1005;    // no qualified DMA mode
constexpr int32_t kRcOwner = -1006;         // GFX0 open/owner conflict
constexpr int32_t kRcWatchdog = -1008;      // stage overran its watchdog (quarantine)
constexpr int32_t kRcGateProtocol = -1010;  // stage ended at the wrong place (gate missing or unexpected)
constexpr int32_t kRcNoMsi = -1013;         // MSI unavailable (no INTx fallback, D21)
constexpr int32_t kRcProbeIdentity = -1014; // GFX0 not found by registry identity, or GMD_ID is not 20.04/20.00
constexpr int32_t kRcProbeXeInfo = -1015;   // xe->info at G2 differs from the stage-2 expectations
constexpr int32_t kRcHandbackLive = -1016;  // stage 6: master interrupt on, GuC running or MSI still delivered
constexpr int32_t kRcGucNotRunning = -1017;  // G3: GuC firmware not RUNNING, submission or CT off
constexpr int32_t kRcPatMismatch = -1018;    // G3: a PAT register differs from xe's table (or could not be read)
constexpr int32_t kRcWedged = -1019;         // G3: xe declared the device wedged
constexpr int32_t kRcFenceTimeout = -1020;   // a job's fence missed its 2 s deadline (work parked, not freed)
constexpr int32_t kRcReadback = -1021;       // CPU readback differs (clear not zero, store value wrong)
constexpr int32_t kRcTlbInval = -1022;       // xe_gt_tlb_invalidation_ggtt failed
constexpr int32_t kRcXeProbe = -1023;        // xe_pci_probe failed, or no uabi engine after probe
constexpr int32_t kRcRc6Residency = -1024;   // R: the RC6 residency counter did not advance
constexpr int32_t kRcJobError = -1025;       // a job's fence signalled with an error (reset, ban)
// D2 (#98) sub-stage U, the userspace window.
constexpr int32_t kRcUapiLive = -1026;       // 6/99/R refused while the window holds opens, maps or entries
constexpr int32_t kRcUapiOverrun = -1027;    // a uAPI entry overran its deadline: quarantined like a stage watchdog
constexpr int32_t kRcDrmRegister = -1028;    // U open: drm_dev_register failed (or no xe device)
constexpr int32_t kRcDrmUnregister = -1029;  // U close: drm_dev_unregister could not run (no xe device)
// #102: stage 2a found DisplayEarly's RAM scanout not as contracted, or
// neither a verified RAM scanout nor tlbto_us=0 guards the boot.
constexpr int32_t kRcRamScanout = -1030;

constexpr int kStageCount = 9;  // index 0 unused, 1-6 stages, 7 = R, 8 = U (D2 window)
constexpr int kStageR = 7;
constexpr int kStageU = 8;
// Results published without the D2 window (profile d0/d1: int32[8], no u= in the summary); StageConfig::uapi
// publishes all kStageCount.
constexpr int kStageCountD1 = 8;
constexpr int kStageAbort = 99;

inline size_t strLen(const char *s, size_t max) {
    size_t n = 0;
    if (!s) return 0;
    while (n < max && s[n]) ++n;
    return n;
}

inline bool strEq(const char *a, const char *b) {
    if (!a || !b) return a == b;
    while (*a && *a == *b) { ++a; ++b; }
    return *a == *b;
}

// Copies at most cap-1 bytes and always terminates (cap > 0). Returns false when src did not fit.
inline bool copyStr(char *dst, size_t cap, const char *src) {
    if (!dst || cap == 0) return false;
    size_t i = 0;
    if (src) {
        for (; src[i] && i + 1 < cap; ++i) dst[i] = src[i];
    }
    dst[i] = 0;
    return !src || src[i] == 0;
}

inline void byteCopy(void *dst, const void *src, size_t n) {
    auto *d = static_cast<uint8_t *>(dst);
    auto *s = static_cast<const uint8_t *>(src);
    for (size_t i = 0; i < n; ++i) d[i] = s[i];
}

inline void byteZero(void *dst, size_t n) {
    auto *d = static_cast<uint8_t *>(dst);
    for (size_t i = 0; i < n; ++i) d[i] = 0;
}

inline bool byteEq(const void *a, const void *b, size_t n) {
    auto *x = static_cast<const uint8_t *>(a);
    auto *y = static_cast<const uint8_t *>(b);
    for (size_t i = 0; i < n; ++i)
        if (x[i] != y[i]) return false;
    return true;
}

// Fixed-capacity text buffer used by formatters. Writes past the capacity set `overflow` and are dropped;
// the contents stay NUL-terminated.
class Text {
public:
    Text(char *storage, size_t cap) : buf_(storage), cap_(cap), len_(0), overflow_(false) {
        if (cap_) buf_[0] = 0;
    }
    void put(char c) {
        if (len_ + 1 >= cap_) { overflow_ = true; return; }
        buf_[len_++] = c;
        buf_[len_] = 0;
    }
    void put(const char *s) { while (s && *s) put(*s++); }
    void putUnsigned(uint64_t v) {
        char tmp[20];
        int n = 0;
        do { tmp[n++] = static_cast<char>('0' + v % 10); v /= 10; } while (v);
        while (n) put(tmp[--n]);
    }
    void putSigned(int64_t v) {
        if (v < 0) { put('-'); putUnsigned(0 - static_cast<uint64_t>(v)); }
        else putUnsigned(static_cast<uint64_t>(v));
    }
    void putHex(uint64_t v) {
        static constexpr char digits[] = "0123456789abcdef";
        put("0x");
        int shift = 60;
        while (shift > 0 && ((v >> shift) & 0xf) == 0) shift -= 4;
        for (; shift >= 0; shift -= 4) put(digits[(v >> shift) & 0xf]);
    }
    size_t length() const { return len_; }
    bool overflow() const { return overflow_; }
    const char *c_str() const { return buf_; }
    void truncate(size_t len) {
        if (len < len_) { len_ = len; buf_[len_] = 0; }
    }

private:
    char *buf_;
    size_t cap_;
    size_t len_;
    bool overflow_;
};

}  // namespace bsxe

#endif
