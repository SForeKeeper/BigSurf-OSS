// SPDX-License-Identifier: MIT
// Host suite for glue/xnu/probe (PLAN.md X12): stage-2a probe, GGTT scan and plan, PAT and scanout baselines,
// G2 checks, scanout checks and the stage-6 verify/scrub, driven through the real drivers/GPU LnlRegisters over a
// fake BAR0 (FakeMmio), a fake platform/registry (FakePlatform) and a sink that applies the service's rules
// (core StageRecord for keys, core LogLine with bsxe_log_v1's unknown-event fallback for lines).
#include "../core/Check.hpp"

#include "../../glue/core/LogLine.hpp"
#include "../../glue/core/Sha256.hpp"
#include "../../glue/core/StageMachine.hpp"
#include "../../glue/xnu/probe/ProbeCore.hpp"
#include "../../glue/xnu/probe/ProbeLnl.hpp"

#include <algorithm>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <functional>
#include <map>
#include <memory>
#include <set>
#include <sstream>
#include <string>
#include <vector>

#if !BSXE_PROBE_HAVE_LNL
#error "the host suite needs drivers/GPU on the include path (-Idrivers/GPU)"
#endif

using namespace bsxe;
using BigSurfGpu::Result;

namespace {

// ---- fake BAR0 ------------------------------------------------------------------------------------------------

constexpr uint32_t kFlush = 0x130030;
constexpr uint32_t kGsmBase = 0x800000;
constexpr uint32_t kWakeGt = 0xa188, kWakeMedia = 0x38a188;
constexpr uint32_t kSem = 0xfd0, kSel = 0xfd4;
constexpr uint32_t kGmdGt = (20u << 22) | (4u << 14), kGmdMedia = 20u << 22;

class FakeMmio final : public BigSurfGpu::RegisterIo {
public:
    std::map<uint32_t, uint32_t> regs;
    std::vector<uint64_t> gsm = std::vector<uint64_t>(kGsmEntries, 0);
    uint64_t clock = 1000;
    unsigned pendingFlush = 0;
    uint64_t violations = 0;      // a read without four preceding flush writes, or a GSM write when not allowed
    uint64_t gsmReads = 0, gsmWrites = 0, barriers = 0, unexpectedWrites = 0;
    std::set<uint64_t> slowGsm;   // these entries take 1.5 ms to read
    bool ackGtStuck = false, ackMediaStuck = false, semaphoreHeld = false, allowGsmWrites = false;
    bool frozen[4] = {false, false, false, false};
    uint32_t frame[4] = {100, 200, 300, 400};

    Result read32(uint32_t off, uint32_t &v) override {
        if (off & 3 || off + 4 > kBar0Bytes) return Result::Invalid;
        check();
        if (off == kSem) { v = semaphoreHeld ? 0 : 1; if (!semaphoreHeld) semaphoreHeld = semaphoreOurs = true; return Result::Ok; }
        for (unsigned p = 0; p < 4; ++p)
            if (off == kRegPipeFrameCount + p * kPipeStride) { v = frozen[p] ? frame[p] : ++frame[p]; return Result::Ok; }
        auto it = regs.find(off);
        v = it == regs.end() ? 0 : it->second;
        return Result::Ok;
    }
    Result read64(uint32_t off, uint64_t &v) override {
        if (off & 7 || off < kGsmBase || off + 8 > kBar0Bytes) return Result::Invalid;
        check();
        const uint64_t i = (off - kGsmBase) / 8;
        ++gsmReads;
        if (slowGsm.count(i)) clock += 1500;
        v = gsm[i];
        return Result::Ok;
    }
    Result write32(uint32_t off, uint32_t v) override {
        if (off & 3 || off + 4 > kBar0Bytes) return Result::Invalid;
        if (off == kFlush) { ++pendingFlush; return Result::Ok; }
        if (off == kWakeGt || off == kWakeMedia) {
            uint32_t &ack = regs[off == kWakeGt ? kRegAckGt : kMediaBase + kRegAckGt];
            const bool stuck = off == kWakeGt ? ackGtStuck : ackMediaStuck;
            if (v == 0x10001) ack |= 1;
            else if (v == 0x10000) { if (!stuck) ack &= ~1u; }
            else ++unexpectedWrites;
            return Result::Ok;
        }
        if (off == kSem) { if (v == 1 && semaphoreOurs) { semaphoreHeld = semaphoreOurs = false; } else ++unexpectedWrites; return Result::Ok; }
        if (off == kSel) { if (v != 0x80000000u || !semaphoreOurs) ++unexpectedWrites; return Result::Ok; }
        if (off == kMediaBase + kRegGmdGt && v == 0) { ++barriers; return Result::Ok; }
        ++unexpectedWrites;
        return Result::Ok;
    }
    Result write64(uint32_t off, uint64_t v) override {
        if (off & 7 || off < kGsmBase || off + 8 > kBar0Bytes) return Result::Invalid;
        if (!allowGsmWrites) ++violations;
        ++gsmWrites;
        gsm[(off - kGsmBase) / 8] = v;
        return Result::Ok;
    }
    uint64_t nowUs() override { return clock; }
    void delayUs(unsigned us) override { clock += us; }

private:
    bool semaphoreOurs = false;
    void check() {
        if (pendingFlush < 4) ++violations;
        pendingFlush = 0;
    }
};

// ---- fake platform and registry ---------------------------------------------------------------------------------

struct PatPublish { bool published; unsigned index; uint32_t gt, media; };

class FakePlatform final : public ProbePlatform {
public:
    explicit FakePlatform(FakeMmio &m) : mmio(m) {}
    FakeMmio &mmio;
    bool found = true, fbOwner = false, openOk = true, mapOk = true, hasWindow = false;
    Gfx0Facts facts{0x8086, 0x64a0, 0x1414, 0x00b5, 4, 0x030000, 0x6000000000ull, kBar0Bytes, 0x2000000000ull, 0x10000000};
    std::string holders = "IONDRVFramebuffer/AppleIntelGraphicsShared";
    int bindRc = 0;
    BindFacts bindFacts{true, 0x3c0, 0x0007, 3};
    DmaDecision dma{DmaMode::QualifiedIdentity, 0, DmaReason::Identity, 0xfc800000};
    std::vector<uint32_t> irqTypes{0, kIrqTypeMessaged};
    GgttRange window{0, 0};
    int publishGgttRc = 0;
    std::vector<std::string> calls;
    std::vector<GgttRange> published;
    unsigned ggttPublishes = 0;
    std::vector<PatPublish> pats;
    bool opened = false, bound = false, mapped = false;
    int dmaPolicy = 0;

    void newCall() { hwObj.reset(); }  // the kernel builds a fresh KernelPlatform (and LnlRegisters) per call

    bool findGfx0(Gfx0Facts &out) override { calls.push_back("find"); if (found) out = facts; return found; }
    bool framebufferOwnerPresent() override { calls.push_back("owner"); return fbOwner; }
    bool openGfx0() override { calls.push_back("open"); opened = openOk; return openOk; }
    void closeGfx0() override { calls.push_back("close"); CHECK(opened); opened = false; }
    void describeHolders(Text &out) override { out.put(holders.c_str()); }
    int bind(BindFacts &out) override { calls.push_back("bind"); out = bindFacts; bound = bindRc == 0; return bindRc; }
    void unbind() override { calls.push_back("unbind"); CHECK(bound); bound = false; }
    DmaDecision qualifyDma() override { calls.push_back("dma"); dmaPolicy = static_cast<int>(dma.mode); return dma; }
    void refuseDma() override { calls.push_back("dma-refuse"); dmaPolicy = 0; }
    unsigned interruptTypes(uint32_t *types, unsigned cap) override {
        calls.push_back("irq");
        unsigned n = 0;
        for (uint32_t t : irqTypes) if (n < cap) types[n++] = t;
        return n;
    }
    bool mapBar0() override { calls.push_back("map"); mapped = mapOk; return mapOk; }
    void unmapBar0() override { calls.push_back("unmap"); CHECK(mapped); mapped = false; hwObj.reset(); }
    ProbeHw *hw() override {
        if (!mapped) return nullptr;
        if (!hwObj) hwObj.reset(new LnlProbeHw(mmio));
        return hwObj.get();
    }
    bool bootArgWindow(GgttRange &out) override { if (hasWindow) out = window; return hasWindow; }
    // #102 seams: not in `calls`, so the D1 scenarios' call lists (and golden) stay as they were.
    bool ramFound = false, tlbtoZero = true;
    RamScanoutFacts ram{};
    bool ramScanout(RamScanoutFacts &out) override { if (ramFound) out = ram; return ramFound; }
    bool bootArgTlbtoZero() override { return tlbtoZero; }
    bool owned = false;  // #108: xe display owns the head (display::owns)
    bool displayOwned() override { return owned; }
    int publishGgtt(const GgttRange *r, unsigned n) override {
        calls.push_back("publish-ggtt");
        ++ggttPublishes;
        if (publishGgttRc) return publishGgttRc;
        published.assign(r, r + n);
        return 0;
    }
    int publishPat(bool p, unsigned index, uint32_t gt, uint32_t media) override {
        calls.push_back(p ? "publish-pat" : "publish-pat-empty");
        pats.push_back({p, index, gt, media});
        return 0;
    }
    std::function<void()> onSleep;
    void sleepMs(unsigned ms) override { mmio.clock += uint64_t(ms) * 1000; if (onSleep) onSleep(); }

private:
    std::unique_ptr<LnlProbeHw> hwObj;
};

// Applies the service's rules: keys through core StageRecord (one per stage), lines through core LogLine with
// bsxe_log_v1's fallback (unknown event -> ev=step bad-ev=<name>, ServiceHooks.cpp:71-80, ServiceLog.cpp:76-93).
class RecordingSink final : public ProbeSink {
public:
    int stage = 2;
    std::map<int, StageRecord> records;
    std::vector<std::string> out;  // golden text
    unsigned recordErrors = 0, dropped = 0;
    std::vector<unsigned> steps;

    void begin(int s) {
        stage = s;
        records[s].reset();
    }
    int number(const char *key, int64_t value) override {
        const int rc = records[stage].addNumber(key, value);
        if (rc) ++recordErrors;
        return rc;
    }
    int string(const char *key, const char *value) override {
        const int rc = records[stage].addString(key, value);
        if (rc) ++recordErrors;
        return rc;
    }
    void log(const char *ev, int32_t rc, const char *pairs) override {
        Event e = Event::Step;
        const char *bad = nullptr;
        if (!ev || !eventFromName(ev, e)) { e = Event::Step; bad = ev ? ev : "null"; }
        char buf[kLogLineMax + 1];
        LogLine line(buf, sizeof buf);
        CHECK(line.begin(++seq, 0, stage, e, rc));
        if (bad) line.addStr("bad-ev", bad);
        line.addPairs(pairs);
        const char *s = line.finish();
        dropped += line.dropped();
        out.push_back(s);
    }
    void step(unsigned s) override { steps.push_back(s); }

    void dumpRecord(int s) {
        out.push_back("# record stage=" + std::to_string(s));
        const StageRecord &r = records[s];
        for (unsigned i = 0; i < r.valueCount; ++i) {
            const RecordValue &v = r.values[i];
            out.push_back(std::string("  ") + v.key + "=" +
                          (v.isString ? "\"" + std::string(r.stringAt(v)) + "\"" : std::to_string(v.number)));
        }
    }
    bool has(int s, const char *key, std::string *value = nullptr) {
        const StageRecord &r = records[s];
        for (unsigned i = 0; i < r.valueCount; ++i)
            if (!std::strcmp(r.values[i].key, key)) {
                if (value) *value = r.values[i].isString ? r.stringAt(r.values[i]) : std::to_string(r.values[i].number);
                return true;
            }
        return false;
    }
    std::string get(int s, const char *key) {
        std::string v;
        if (!has(s, key, &v)) std::fprintf(stderr, "missing record key stage=%d key=%s\n", s, key);
        CHECK(has(s, key, &v));
        return v;
    }

private:
    uint64_t seq = 0;
};

// ---- Surface-like fixture ---------------------------------------------------------------------------------------

constexpr uint64_t kFbGgtt = 0x800000;          // GOP framebuffer GGTT address (glue-plan §4.5)
constexpr uint64_t kFbPages = 1875;             // 1600x1200x4 = 7,680,000 bytes
constexpr uint64_t kFbEnd = kFbGgtt + kFbPages * 4096;  // 0xf53000
constexpr uint64_t kFwRun = 0x3000000;          // a firmware mapping inside the default window
constexpr uint64_t kStray = 0x8000000;          // beyond the default window (0xf53000 + 64 MiB = 0x4f53000)
constexpr uint64_t kPatBits3 = 3ull << 52;

uint64_t fbPte(uint64_t i) { return (0x7c000000ull + i * 4096) | kPatBits3 | 1; }

struct Fixture {
    FakeMmio mmio;
    FakePlatform plat{mmio};
    RecordingSink sink;
    ProbeSession session{};

    Fixture() {
        session.reset();
        mmio.regs[kRegGmdGt] = kGmdGt;
        mmio.regs[kMediaBase + kRegGmdGt] = kGmdMedia;
        for (unsigned i = 0; i < 4; ++i) {
            mmio.regs[0x4800 + 4 * i] = kXe2PatTable[i];
            mmio.regs[kMediaBase + 0x4800 + 4 * i] = kXe2PatTable[i];
        }
        // pipe A lit, plane 1 enabled, linear 1600x1200 XRGB at GGTT 0x800000; pipes B-D off
        mmio.regs[kRegTransconf] = 0x80000000u;
        mmio.regs[kRegPlaneCtl] = 0x84000000u;
        mmio.regs[kRegPlaneStride] = 6400 / 64;
        mmio.regs[kRegPlaneSize] = (1199u << 16) | 1599u;
        mmio.regs[kRegPlaneSurf] = static_cast<uint32_t>(kFbGgtt);
        for (uint64_t i = 0; i < kFbPages; ++i) mmio.gsm[kFbGgtt / 4096 + i] = fbPte(i);
        for (uint64_t i = 0; i < 16; ++i) mmio.gsm[kFwRun / 4096 + i] = 0x1000000ull + i * 4096 + 1;
        mmio.gsm[kStray / 4096] = 0x5555000ull | 1;
        for (uint64_t i = 0; i < 4; ++i) mmio.gsm[0x100 + i] = 0x9000ull + 1;  // below wopcm: never ballooned
    }
    int32_t stage2a(bool full = false) {
        sink.begin(2);
        plat.newCall();
        Prober p(session, plat, sink);
        return p.stage2a(ProbeOptions{full});
    }
    int32_t scanout(int stage) {
        sink.begin(stage);
        plat.newCall();
        Prober p(session, plat, sink);
        return p.scanoutCheck(stage);
    }
    int32_t gate2(const XeInfoObserved &xe) {
        sink.stage = 2;
        plat.newCall();
        Prober p(session, plat, sink);
        return p.gateCheck2(xe);
    }
    int32_t handback(bool xeTouched, HandbackReport &rep) {
        sink.begin(6);
        plat.newCall();
        Prober p(session, plat, sink);
        return p.handback(HandbackOptions{xeTouched}, rep);
    }
    int32_t release() {
        sink.stage = 6;
        plat.newCall();
        Prober p(session, plat, sink);
        return p.release();
    }
    // xe after stage 3+: scratch in every hole of [wopcm, ggtt), its BOs somewhere, balloons untouched.
    void simulateXe() {
        const GgttRange *b = session.balloons;
        unsigned n = session.balloonCount, j = 0;
        for (uint64_t i = kWopcmBytes / 4096; i < session.ggttBytes / 4096; ++i) {
            const uint64_t a = i * 4096;
            while (j < n && b[j].end <= a) ++j;
            if (j < n && a >= b[j].start) continue;
            mmio.gsm[i] = 0xdead000ull | 1;
        }
        mmio.regs[kRegGucStatus] = 0x00000001;  // GuC held in reset after guc_fini_hw
    }
};

const XeInfoObserved kGoodXe{2004, 2000, 46, 1, 2, 0xfee00000ull};

void scenario(const std::string &, Fixture &f, int32_t, std::initializer_list<int>) {
    f.sink.out.clear();
    // Invariants every scenario keeps.
    CHECK_EQ(f.mmio.violations, 0u);
    CHECK_EQ(f.mmio.unexpectedWrites, 0u);
    CHECK_EQ(f.sink.dropped, 0u);
    CHECK_EQ(f.sink.recordErrors, 0u);
    CHECK(!f.mmio.semaphoreHeld);
}

bool released(const FakePlatform &p) { return !p.opened && !p.bound && !p.mapped && p.dmaPolicy == 0; }

std::vector<std::string> callsUpTo(const FakePlatform &p, size_t n) {
    return std::vector<std::string>(p.calls.begin(), p.calls.begin() + static_cast<long>(std::min(n, p.calls.size())));
}

// ---- pure helpers ---------------------------------------------------------------------------------------------

void testHelpers() {
    uint64_t gsm = 0;
    CHECK_EQ(ggttBytesFromGgc(0x000, &gsm), 0u);
    CHECK_EQ(gsm, 0u);
    CHECK_EQ(ggttBytesFromGgc(0x040, &gsm), 1ull << 30);  // GGMS 1: 2 MiB GSM -> 1 GiB
    CHECK_EQ(gsm, 2ull << 20);
    CHECK_EQ(ggttBytesFromGgc(0x080, &gsm), 2ull << 30);
    CHECK_EQ(ggttBytesFromGgc(0x3c0, &gsm), kGucGgttTop);  // GGMS 3: 8 MiB -> 4 GiB clamped to GUC_GGTT_TOP
    CHECK_EQ(gsm, 8ull << 20);
    uint64_t s = 0, e = 0;
    bool full = false;
    scanWindow(kGucGgttTop, false, kFbEnd, GgttRange{0, 0}, s, e, full);
    CHECK_EQ(s, kWopcmBytes);
    CHECK_EQ(e, kFbEnd + kScanMargin);
    CHECK(!full);
    scanWindow(kGucGgttTop, false, kFbEnd, GgttRange{0x10000000, 0x10100000}, s, e, full);
    CHECK_EQ(e, 0x10100000 + kScanMargin);
    scanWindow(kGucGgttTop, false, 0, GgttRange{0, 0}, s, e, full);  // nothing known: full
    CHECK_EQ(e, kGucGgttTop);
    CHECK(full);
    scanWindow(kGucGgttTop, true, kFbEnd, GgttRange{0, 0}, s, e, full);
    CHECK_EQ(e, kGucGgttTop);
    scanWindow(kGucGgttTop, false, kGucGgttTop - 4096, GgttRange{0, 0}, s, e, full);  // clamped
    CHECK_EQ(e, kGucGgttTop);
    CHECK(full);
    scanWindow(1ull << 30, false, kFbEnd, GgttRange{0, 0}, s, e, full);  // small GGTT
    CHECK_EQ(e, kFbEnd + kScanMargin);
    scanWindow(kFbEnd + 4096, false, kFbEnd, GgttRange{0, 0}, s, e, full);
    CHECK_EQ(e, kFbEnd + 4096);
    CHECK(full);
    // #44: only the adopting framebuffer (no PCI open, MMIO or lease) is not a GFX0 owner.
    CHECK(!framebufferOwnsGfx0("adopted-early-ram", "adopted"));
    CHECK(framebufferOwnsGfx0("adopted-early-ram", nullptr));            // GFX0 verdict absent
    CHECK(framebufferOwnsGfx0("adopted-early-ram", "refused-console"));   // refused (or another start)
    CHECK(framebufferOwnsGfx0("adopted-early-ram", "adopted-x"));
    CHECK(framebufferOwnsGfx0(nullptr, "adopted"));                       // capability absent
    CHECK(framebufferOwnsGfx0("inherited-linear-scanout", "adopted"));    // the retired BAR2 takeover
    CHECK(framebufferOwnsGfx0("inherited-mode-system-ram", "adopted"));
    CHECK(framebufferOwnsGfx0("", ""));
    CHECK(framebufferOwnsGfx0(nullptr, nullptr));
}

// ---- stage 2a ---------------------------------------------------------------------------------------------------

void testPassWindow() {
    Fixture f;
    const int32_t rc = f.stage2a(false);
    CHECK_EQ(rc, 0);
    CHECK(f.session.active);
    // A23 order: find -> open (timed) -> bind (before any shim attach) -> dmaQualifyAndSet(Auto)
    const std::vector<std::string> want{"find", "owner", "open", "bind", "dma", "irq", "map", "publish-pat",
                                        "publish-ggtt"};
    CHECK(f.plat.calls == want);
    CHECK_EQ(f.session.scanStart, kWopcmBytes);
    CHECK_EQ(f.session.scanEnd, kFbEnd + kScanMargin);
    CHECK(!f.session.scanFull);
    // Balloons: the framebuffer and the firmware run; not the stray entry beyond the window, nothing below wopcm.
    CHECK_EQ(f.plat.published.size(), 2u);
    CHECK_EQ(f.plat.published[0].start, kFbGgtt);
    CHECK_EQ(f.plat.published[0].end, kFbEnd);
    CHECK_EQ(f.plat.published[1].start, kFwRun);
    CHECK_EQ(f.plat.published[1].end, kFwRun + 16 * 4096);
    CHECK_EQ(f.plat.pats.size(), 1u);
    CHECK(f.plat.pats[0].published);
    CHECK_EQ(f.plat.pats[0].index, 3u);
    CHECK_EQ(f.plat.pats[0].gt, 0x3cu);
    CHECK_EQ(f.plat.pats[0].media, 0x3cu);
    CHECK_EQ(f.sink.get(2, "pat-xe-match"), "1");
    CHECK_EQ(f.sink.get(2, "pci-open"), "self");
    CHECK_EQ(f.sink.get(2, "irq-types"), "L/M");
    CHECK_EQ(f.sink.get(2, "irq-msi"), "1");
    CHECK_EQ(f.sink.get(2, "dma-mode"), "identity");
    CHECK_EQ(f.sink.get(2, "ggtt-bytes"), std::to_string(kGucGgttTop));
    // Every scanned entry was read exactly once by the scan (plus the baseline PTEs and the balloon hash).
    const uint64_t scanned = (f.session.scanEnd - kWopcmBytes) / 4096;
    CHECK_EQ(f.mmio.gsmReads, scanned + kFbPages /*baseline*/ + kFbPages + 16 /*balloon hash*/);
    CHECK_EQ(f.mmio.gsmWrites, 0u);
    CHECK_EQ(f.mmio.regs[kRegAckGt] & 1, 0u);  // leases given back
    CHECK_EQ(f.mmio.regs[kMediaBase + kRegAckGt] & 1, 0u);
    // Independent oracle for the hash: SHA-256 over the little-endian FB PTEs.
    Sha256 h;
    for (uint64_t i = 0; i < kFbPages; ++i) {
        uint64_t v = fbPte(i);
        uint8_t le[8];
        for (unsigned b = 0; b < 8; ++b) le[b] = static_cast<uint8_t>(v >> (8 * b));
        h.update(le, 8);
    }
    uint8_t want32[32];
    h.final(want32);
    CHECK(std::memcmp(want32, f.session.baseline.pipe[0].pteHash, 32) == 0);
    CHECK_EQ(f.session.baseline.pipe[0].patIndex, 3u);
    CHECK(f.sink.steps.size() == 14u && f.sink.steps.back() == 14u);
    scenario("pass-window", f, rc, {2});

    // one probe per boot
    f.sink.begin(2);
    f.plat.newCall();
    CHECK_EQ(Prober(f.session, f.plat, f.sink).stage2a(ProbeOptions{false}), -kEBUSY);
    CHECK(f.session.active);
    scenario("second-probe-refused", f, -kEBUSY, {});
}

// LNL observed (hardware b7, A53): the GOP leaves every PAT register at reset 0 on both GTs and the framebuffer's
// PTEs carry PAT index 0. Stage 2a passes and publishes that baseline; pat-xe-match=0 is recorded, not decided
// (E-PAT-1 decides at stage 3 and lets xe program its table).
void testLnlObserved() {
    Fixture f;
    for (unsigned i = 0; i < 4; ++i) {
        f.mmio.regs[0x4800 + 4 * i] = 0;
        f.mmio.regs[kMediaBase + 0x4800 + 4 * i] = 0;
    }
    for (uint64_t i = 0; i < kFbPages; ++i) f.mmio.gsm[kFbGgtt / 4096 + i] = fbPte(i) & ~kPatBits3;
    const int32_t rc = f.stage2a(false);
    CHECK_EQ(rc, 0);
    CHECK_EQ(f.sink.get(2, "pat-gt"), "0x0/0x0/0x0/0x0");
    CHECK_EQ(f.sink.get(2, "pat-media"), "0x0/0x0/0x0/0x0");
    CHECK_EQ(f.sink.get(2, "pat-index"), "0");
    CHECK_EQ(f.sink.get(2, "pat-xe-match"), "0");
    CHECK_EQ(f.plat.pats.size(), 1u);
    CHECK(f.plat.pats[0].published);
    CHECK_EQ(f.plat.pats[0].index, 0u);
    CHECK_EQ(f.plat.pats[0].gt, 0u);
    CHECK_EQ(f.plat.pats[0].media, 0u);
    CHECK_EQ(f.session.baseline.pipe[0].patIndex, 0u);
    scenario("lnl-observed-pat-reset", f, rc, {2});
}

void testPassFull() {
    Fixture f;
    const int32_t rc = f.stage2a(true);
    CHECK_EQ(rc, 0);
    CHECK(f.session.scanFull);
    CHECK_EQ(f.session.scanEnd, kGucGgttTop);
    CHECK_EQ(f.plat.published.size(), 3u);
    CHECK_EQ(f.plat.published[2].start, kStray);
    CHECK_EQ(f.plat.published[2].end, kStray + 4096);
    scenario("pass-full", f, rc, {2});
}

void testBootArgWindow() {
    Fixture f;
    f.plat.hasWindow = true;
    f.plat.window = {0x10000000, 0x10100000};
    const int32_t rc = f.stage2a(false);
    CHECK_EQ(rc, 0);
    CHECK_EQ(f.session.scanEnd, 0x10100000 + kScanMargin);
    CHECK_EQ(f.plat.published.size(), 4u);  // FB, firmware run, stray (now inside), boot-arg window
    CHECK_EQ(f.plat.published[3].start, 0x10000000u);
    CHECK_EQ(f.plat.published[3].end, 0x10100000u);
    scenario("pass-bootarg-window", f, rc, {2});
}

void testNoLitPipe() {
    Fixture f;
    f.mmio.regs[kRegTransconf] = 0;
    const int32_t rc = f.stage2a(false);
    CHECK_EQ(rc, 0);
    CHECK(f.session.scanFull);  // nothing tells where firmware mappings end
    CHECK_EQ(f.plat.pats.size(), 1u);
    CHECK(!f.plat.pats[0].published);
    CHECK_EQ(f.sink.get(2, "pat-index"), "-1");
    CHECK_EQ(f.plat.published.size(), 3u);  // the FB PTEs are still non-zero: ballooned as a run
    scenario("no-lit-pipe", f, rc, {2});

    // scanout checks then report skipped-pipe-off with rc 0
    CHECK_EQ(f.scanout(3), 0);
    CHECK_EQ(f.sink.get(3, "scanout"), "skipped-pipe-off");
    scenario("no-lit-pipe-scanout", f, 0, {3});
}

void testGfx0Busy() {
    {
        Fixture f;
        f.plat.openOk = false;
        const int32_t rc = f.stage2a();
        CHECK_EQ(rc, kRcOwner);
        CHECK(!f.session.active);
        CHECK_EQ(f.sink.get(2, "gfx0-holders"), "IONDRVFramebuffer/AppleIntelGraphicsShared");
        CHECK((f.plat.calls == std::vector<std::string>{"find", "owner", "open"}));  // no bind, no DMA, no MMIO
        CHECK_EQ(f.mmio.gsmReads, 0u);
        CHECK(released(f.plat));
        CHECK(f.plat.ggttPublishes == 0 && f.plat.pats.empty());
        scenario("gfx0-busy-open", f, rc, {2});
    }
    {
        Fixture f;
        f.plat.fbOwner = true;
        f.plat.holders = "";
        const int32_t rc = f.stage2a();
        CHECK_EQ(rc, kRcOwner);
        CHECK((f.plat.calls == std::vector<std::string>{"find", "owner"}));  // never opened
        CHECK_EQ(f.sink.get(2, "gfx0-holders"), "none");
        scenario("gfx0-busy-framebuffer-owner", f, rc, {2});
    }
}

void testFailures() {
    {
        Fixture f;
        f.plat.found = false;
        const int32_t rc = f.stage2a();
        CHECK_EQ(rc, kRcProbeIdentity);
        CHECK((f.plat.calls == std::vector<std::string>{"find"}));
        scenario("gfx0-missing", f, rc, {2});
    }
    {
        Fixture f;
        f.mmio.regs[kRegAckGt] = 1;  // an inherited kernel forcewake owner
        f.mmio.ackGtStuck = true;
        const int32_t rc = f.stage2a();
        CHECK_EQ(rc, kRcForcewakeBusy);
        CHECK(released(f.plat));
        CHECK(f.plat.ggttPublishes == 0 && f.plat.pats.empty());
        CHECK_EQ(f.mmio.gsmReads, 0u);
        scenario("forcewake-busy", f, rc, {2});
    }
    {
        Fixture f;
        f.mmio.regs[kMediaBase + kRegGmdGt] = (20u << 22) | (1u << 14);  // media 20.01
        const int32_t rc = f.stage2a();
        CHECK_EQ(rc, kRcProbeIdentity);
        CHECK(released(f.plat));
        scenario("gmd-mismatch", f, rc, {2});
    }
    {
        Fixture f;
        f.plat.dma = DmaDecision{DmaMode::Refuse, kRcDmaRefused, DmaReason::TranslationOn, 0xfc800000};
        const int32_t rc = f.stage2a();
        CHECK_EQ(rc, kRcDmaRefused);
        CHECK(released(f.plat));
        CHECK((callsUpTo(f.plat, 5) == std::vector<std::string>{"find", "owner", "open", "bind", "dma"}));
        scenario("dma-refused", f, rc, {2});
    }
    {
        Fixture f;
        f.mmio.gsm[0x2000000 / 4096] = UINT64_MAX;  // a faulting GSM read inside the window
        const int32_t rc = f.stage2a();
        CHECK_EQ(rc, -kEIO);
        CHECK(released(f.plat));
        CHECK(f.plat.ggttPublishes == 0 && f.plat.pats.empty());
        CHECK_EQ(f.mmio.regs[kRegAckGt] & 1, 0u);  // leases given back on the failure path
        scenario("ggtt-scan-fault", f, rc, {2});
    }
    {
        Fixture f;
        f.plat.bindFacts.ggcFromMmio = false;
        const int32_t rc = f.stage2a();
        CHECK_EQ(rc, -kEIO);
        CHECK(released(f.plat));
        scenario("ggc-unread", f, rc, {2});
    }
    {
        Fixture f;
        f.plat.publishGgttRc = -7;  // -BSXE_E2BIG
        const int32_t rc = f.stage2a();
        CHECK_EQ(rc, -kEIO);
        CHECK_EQ(f.plat.pats.size(), 2u);  // published, then retracted
        CHECK(!f.plat.pats[1].published);
        CHECK(released(f.plat));
        CHECK(!f.session.active);
        scenario("ggtt-publish-failed", f, rc, {2});
    }
    {
        Fixture f;
        f.mmio.regs[kRegPlaneSurf] = 0x100000;  // a lit plane below wopcm: not a GGTT surface xe can keep out
        const int32_t rc = f.stage2a();
        CHECK_EQ(rc, -kEIO);
        CHECK(released(f.plat));
        scenario("surface-below-wopcm", f, rc, {2});
    }
}

void testSlowBlock() {
    Fixture f;
    f.mmio.slowGsm.insert(0x1000);  // entry at 16 MiB: in the scan's block (0x1000-0x200)/4096 = 0
    f.mmio.slowGsm.insert(0x2345);
    const int32_t rc = f.stage2a();
    CHECK_EQ(rc, 0);
    CHECK_EQ(f.sink.get(2, "scan-slow-blocks"), "2");
    CHECK_EQ(f.sink.get(2, "scan-max-us"), "1500");
    scenario("mmio-slow-blocks", f, rc, {2});
}

void testManyRuns() {
    Fixture f;
    // 100 single-page runs 256 KiB apart inside the window: the planner keeps at most 64 balloons.
    for (unsigned i = 0; i < 100; ++i) f.mmio.gsm[(0x1000000 + uint64_t(i) * 0x40000) / 4096] = 0x4000ull * i + 1;
    const int32_t rc = f.stage2a();
    CHECK_EQ(rc, 0);
    CHECK_EQ(f.plat.published.size(), 64u);
    CHECK(f.sink.get(2, "balloon-merges") != "0");
    for (size_t i = 0; i + 1 < f.plat.published.size(); ++i)
        CHECK(f.plat.published[i].end + kBalloonMergeGap <= f.plat.published[i + 1].start);
    // every non-zero scanned entry is covered
    uint64_t uncovered = 0;
    for (uint64_t i = kWopcmBytes / 4096; i < f.session.scanEnd / 4096; ++i) {
        if (!f.mmio.gsm[i]) continue;
        bool covered = false;
        for (auto &r : f.plat.published) covered |= i * 4096 >= r.start && i * 4096 < r.end;
        uncovered += covered ? 0 : 1;
    }
    CHECK_EQ(uncovered, 0u);
    f.sink.out.clear();
}

// ---- G2 and scanout checks ---------------------------------------------------------------------------------------

void testGateAndScanout() {
    Fixture f;
    CHECK_EQ(f.stage2a(), 0);
    f.sink.out.clear();
    CHECK_EQ(f.gate2(kGoodXe), 0);
    CHECK_EQ(f.sink.get(2, "scanout"), "ok");
    scenario("gate2-pass", f, 0, {2});

    Fixture g;
    CHECK_EQ(g.stage2a(), 0);
    g.sink.out.clear();
    XeInfoObserved bad = kGoodXe;
    bad.mediaVerx100 = 2001;
    bad.ggttBytes = 1ull << 30;
    CHECK_EQ(g.gate2(bad), kRcProbeXeInfo);
    scenario("gate2-xe-info", g, kRcProbeXeInfo, {2});

    CHECK_EQ(g.scanout(3), 0);
    CHECK_EQ(g.sink.get(3, "scanout"), "ok");
    scenario("scanout-ok", g, 0, {3});

    g.mmio.frozen[0] = true;
    CHECK_EQ(g.scanout(4), kRcFrameStopped);
    scenario("scanout-frame-stopped", g, kRcFrameStopped, {4});
    g.mmio.frozen[0] = false;

    g.mmio.regs[kRegPlaneStride] = 6400 / 64 + 1;  // registers changed (also changes the hashed range)
    CHECK_EQ(g.scanout(4), kRcPteHash);              // A16: PTE beats registers
    g.mmio.regs[kRegPlaneStride] = 6400 / 64;
    g.mmio.regs[kRegPlaneCtl] = 0x84000400u;         // only the plane control changed
    CHECK_EQ(g.scanout(5), kRcPlaneRegs);
    scenario("scanout-regs", g, kRcPlaneRegs, {4, 5});
    g.mmio.regs[kRegPlaneCtl] = 0x84000000u;

    g.mmio.gsm[kFbGgtt / 4096 + 1000] ^= 0x1000;     // one FB PTE moved
    CHECK_EQ(g.scanout(5), kRcPteHash);
    g.mmio.gsm[kFbGgtt / 4096 + 1000] ^= 0x1000;
    CHECK_EQ(g.scanout(7), 0);
    scenario("scanout-pte", g, kRcPteHash, {5, 7});

    Fixture none;  // without a session
    CHECK_EQ(none.scanout(3), -kEINVAL);
    CHECK_EQ(none.gate2(kGoodXe), -kEINVAL);
}

// ---- stage 6 -----------------------------------------------------------------------------------------------------

void testHandback() {
    {
        Fixture f;
        CHECK_EQ(f.stage2a(), 0);
        f.sink.out.clear();
        f.simulateXe();
        const std::vector<uint64_t> before(f.mmio.gsm.begin(), f.mmio.gsm.begin() + kWopcmBytes / 4096);
        f.mmio.allowGsmWrites = true;
        const uint64_t barriersBefore = f.mmio.barriers;
        HandbackReport rep{};
        const int32_t rc = f.handback(true, rep);
        CHECK_EQ(rc, 0);
        CHECK(rep.ran && rep.forcewakeIdle && rep.masterIrqOff && !rep.gucRunning && rep.scrubbed && rep.balloonHashOk);
        uint64_t balloonPages = 0;
        for (unsigned i = 0; i < f.session.balloonCount; ++i)
            balloonPages += (f.session.balloons[i].end - f.session.balloons[i].start) / 4096;
        const uint64_t want = (kGucGgttTop - kWopcmBytes) / 4096 - balloonPages;
        CHECK_EQ(rep.scrubbedEntries, want);
        CHECK_EQ(f.mmio.gsmWrites, want);
        CHECK_EQ(f.mmio.barriers - barriersBefore, want / kScrubBarrierEvery);
        // oracle: everything outside the balloons in [wopcm, top) is 0; balloons and the area below wopcm kept
        uint64_t leftovers = 0, kept = 0;
        for (uint64_t i = kWopcmBytes / 4096; i < kGucGgttTop / 4096; ++i) {
            bool in = false;
            for (unsigned b = 0; b < f.session.balloonCount; ++b)
                in |= i * 4096 >= f.session.balloons[b].start && i * 4096 < f.session.balloons[b].end;
            if (!in && f.mmio.gsm[i] != 0) ++leftovers;
            if (in && f.mmio.gsm[i] != 0) ++kept;
        }
        CHECK_EQ(leftovers, 0u);
        CHECK_EQ(kept, kFbPages + 16);
        CHECK_EQ(f.mmio.gsm[kFbGgtt / 4096], fbPte(0));
        CHECK(std::equal(before.begin(), before.end(), f.mmio.gsm.begin()));
        CHECK_EQ(f.mmio.regs[kRegAckGt] & 1, 0u);
        CHECK_EQ(f.release(), 0);
        CHECK(released(f.plat));
        CHECK(!f.session.active);
        CHECK_EQ(f.sink.get(6, "pci-closed"), "1");
        CHECK_EQ(f.sink.get(6, "pat-hold"), "ok");
        scenario("handback-clean", f, rc, {6});
    }
    {
        Fixture f;
        CHECK_EQ(f.stage2a(), 0);
        f.sink.out.clear();
        f.mmio.regs[kMediaBase + kRegAckVdbox0] = 1;  // xe left a media domain awake
        HandbackReport rep{};
        const int32_t rc = f.handback(true, rep);
        CHECK_EQ(rc, kRcForcewakeBusy);
        CHECK(!rep.scrubbed);
        CHECK_EQ(f.mmio.gsmWrites, 0u);
        scenario("handback-forcewake-busy", f, rc, {6});
    }
    {
        Fixture f;
        CHECK_EQ(f.stage2a(), 0);
        f.sink.out.clear();
        f.mmio.regs[kRegGucStatus] = kGucReady << kGucUkernelShift;
        HandbackReport rep{};
        const int32_t rc = f.handback(true, rep);
        CHECK_EQ(rc, kRcHandbackLive);
        CHECK(rep.gucRunning && !rep.scrubbed);
        CHECK_EQ(f.mmio.gsmWrites, 0u);
        scenario("handback-guc-running", f, rc, {6});
    }
    {
        Fixture f;
        CHECK_EQ(f.stage2a(), 0);
        f.sink.out.clear();
        f.mmio.regs[kRegMasterIrq] = kMasterIrqEnable;
        f.mmio.allowGsmWrites = true;
        HandbackReport rep{};
        const int32_t rc = f.handback(false, rep);
        CHECK_EQ(rc, kRcHandbackLive);
        CHECK(!rep.masterIrqOff && !rep.scrubbed);
        CHECK_EQ(f.sink.get(6, "scrub"), "skipped-no-xe");
        scenario("handback-master-irq-no-xe", f, rc, {6});
    }
    {
        Fixture f;
        CHECK_EQ(f.stage2a(), 0);
        f.sink.out.clear();
        f.simulateXe();
        f.mmio.gsm[kFwRun / 4096 + 3] = 0;  // xe wrote inside a balloon
        f.mmio.allowGsmWrites = true;
        HandbackReport rep{};
        const int32_t rc = f.handback(true, rep);
        CHECK_EQ(rc, kRcPteHash);
        CHECK(!rep.balloonHashOk && rep.scrubbed && rep.scanoutRc == 0);
        scenario("handback-balloon-changed", f, rc, {6});
    }
    {
        Fixture f;
        HandbackReport rep{};
        CHECK_EQ(f.handback(true, rep), 0);
        CHECK(!rep.ran);
        CHECK_EQ(f.release(), 0);
        CHECK((f.plat.calls.empty()));
        scenario("handback-without-session", f, 0, {6});
    }
}


// ---- #102 RAM scanout (C-1, C-2, C-5) --------------------------------------------------------------------------

constexpr uint64_t kRamGgtt = 0x1000000, kRamPhys = 0x7d000000, kRamBytes = 0x301000;  // 3 MiB + 4 KiB, 769 PTEs
constexpr uint64_t kRamPages = kRamBytes / 4096;
constexpr uint64_t kGopGgtt = 0xfea00000, kGopPages = (kGucGgttTop - kGopGgtt) / 4096;  // D1 S2 balloon i=0
uint64_t ramPte(uint64_t i, uint64_t pat = 3) { return (kRamPhys + i * 4096) | (pat << 52) | 1; }

// A combined boot as H5 leaves it: pipe A scans DisplayEarly's RAM (1024x768 XRGB) at the window base through
// system PTEs with PAT 3; the GOP's stolen-memory PTEs (DM, PAT 0) stay at 0xfea00000; no tlbto_us=0.
void ramBoot(Fixture &f) {
    for (uint64_t i = 0; i < kFbPages; ++i) f.mmio.gsm[kFbGgtt / 4096 + i] = 0;
    for (uint64_t i = 0; i < kRamPages; ++i) f.mmio.gsm[kRamGgtt / 4096 + i] = ramPte(i);
    for (uint64_t i = 0; i < kGopPages; ++i) f.mmio.gsm[kGopGgtt / 4096 + i] = (0x3c000000ull + i * 4096) | 2 | 1;
    f.mmio.regs[kRegPlaneStride] = 4096 / 64;
    f.mmio.regs[kRegPlaneSize] = (767u << 16) | 1023u;
    f.mmio.regs[kRegPlaneSurf] = static_cast<uint32_t>(kRamGgtt);
    f.plat.hasWindow = true;
    f.plat.window = {0x1000000, 0x2000000};
    f.plat.tlbtoZero = false;
    f.plat.ramFound = true;
    RamScanoutFacts &r = f.plat.ram;
    std::snprintf(r.state, sizeof r.state, "redirected");
    std::snprintf(r.step, sizeof r.step, "done");
    std::snprintf(r.providerOpen, sizeof r.providerOpen, "yielded");
    r.contract = 1;
    r.powerIdle = true;
    r.patIndex = 3;
    r.gpu = kRamGgtt;
    r.physical = kRamPhys;
    r.bytes = kRamBytes;
    r.windowBase = 0x1000000;
    r.windowBytes = 0x1000000;
    r.inheritedSurface = kGopGgtt;
}

void testRamRedirected() {
    Fixture f;
    ramBoot(f);
    const int32_t rc = f.stage2a(false);  // not requested: the RAM facts force the full scan (D-d)
    CHECK_EQ(rc, 0);
    CHECK(f.session.active && f.session.ram && f.session.scanFull);
    CHECK_EQ(f.session.scanEnd, kGucGgttTop);
    bool window = false, gop = false;
    for (auto &b : f.plat.published) {
        window |= b.start <= 0x1000000 && b.end >= 0x2000000;
        gop |= b.start <= kGopGgtt && b.end >= kGucGgttTop;
    }
    CHECK(window && gop);
    CHECK_EQ(f.sink.get(2, "ram-scanout"), "redirected");
    CHECK_EQ(f.sink.get(2, "tlbto-guard"), "ram");
    CHECK_EQ(f.sink.get(2, "ram-gpu"), std::to_string(kRamGgtt));
    CHECK_EQ(f.sink.get(2, "ram-bytes"), std::to_string(kRamBytes));
    CHECK_EQ(f.sink.get(2, "ram-pat-index"), "3");
    CHECK_EQ(f.sink.get(2, "pat-xe-match"), "1");
    CHECK_EQ(f.sink.get(2, "scan-full"), "1");
    CHECK(f.sink.records[2].valueCount <= 39u);  // bsxe_probe.hpp S2 budget with RAM facts
    scenario("ram-redirected", f, rc, {2});
}

// D1 boots: no nub, or a nub that refused on its boot-args (refused-not-armed, refused-bigsurfxe-armed), with
// tlbto_us=0: admitted exactly as before, no #102 key (the earlier scenarios' golden lines are unchanged).
void testRamAbsentD1() {
    for (const char *state : {"", "refused-not-armed", "refused-bigsurfxe-armed"}) {
        Fixture f;
        if (*state) {
            f.plat.ramFound = true;
            std::snprintf(f.plat.ram.state, sizeof f.plat.ram.state, "%s", state);
        }
        CHECK_EQ(f.stage2a(false), 0);
        CHECK(!f.session.ram && !f.session.scanFull);
        CHECK(!f.sink.has(2, "ram-scanout") && !f.sink.has(2, "tlbto-guard"));
        CHECK_EQ(f.sink.records[2].valueCount, 32u);  // as pass-window
    }
    Fixture f;  // absent and no tlbto_us=0: nothing guards the boot (#36)
    f.plat.tlbtoZero = false;
    const int32_t rc = f.stage2a(false);
    CHECK_EQ(rc, kRcRamScanout);
    CHECK((f.plat.calls == std::vector<std::string>{"find"}));
    CHECK_EQ(f.sink.get(2, "ram-scanout"), "absent");
    CHECK_EQ(f.sink.get(2, "tlbto-guard"), "none");
    CHECK_EQ(f.sink.get(2, "probe-fail"), "tlbto-guard");
    scenario("ram-absent-no-tlbto", f, rc, {2});
}

// One failing fact each: -1030 (or -1006 for a held open), everything released, nothing published.
void ramFails(const std::string &name, int32_t want, const char *what, const std::function<void(Fixture &)> &edit) {
    Fixture f;
    ramBoot(f);
    edit(f);
    const int32_t rc = f.stage2a(false);
    CHECK_EQ(rc, want);
    CHECK(!f.session.active && released(f.plat));
    CHECK(f.plat.ggttPublishes == 0 && f.plat.pats.empty());
    if (what) CHECK_EQ(f.sink.get(2, "probe-fail"), what);
    CHECK(!f.sink.has(2, "tlbto-guard"));
    scenario(name, f, rc, {2});
}

void testRamFailures() {
    for (const char *state : {"refused", "rolled-back", "failed-retained", "armed"}) {
        ramFails(std::string("ram-state-") + state, kRcRamScanout, "ram-scanout-state", [state](Fixture &f) {
            std::snprintf(f.plat.ram.state, sizeof f.plat.ram.state, "%s", state);
            f.plat.tlbtoZero = true;  // tlbto_us=0 does not excuse an armed DisplayEarly that did not redirect
        });
    }
    ramFails("ram-no-contract", kRcRamScanout, "ram-contract", [](Fixture &f) { f.plat.ram.contract = 0; });
    ramFails("ram-not-idle", kRcRamScanout, "ram-contract", [](Fixture &f) { f.plat.ram.powerIdle = false; });
    ramFails("ram-held-open-refused", kRcOwner, nullptr, [](Fixture &f) {
        std::snprintf(f.plat.ram.providerOpen, sizeof f.plat.ram.providerOpen, "held");
        f.plat.openOk = false;
    });
    ramFails("ram-held-open-succeeded", kRcRamScanout, "ram-provider-held", [](Fixture &f) {
        std::snprintf(f.plat.ram.providerOpen, sizeof f.plat.ram.providerOpen, "held");
    });
    ramFails("ram-surf-not-gpu", kRcRamScanout, "ram-surface", [](Fixture &f) {
        f.plat.ram.gpu = kRamGgtt + 0x100000;
    });
    ramFails("ram-pte-dm", kRcRamScanout, "ram-pte", [](Fixture &f) { f.mmio.gsm[kRamGgtt / 4096] |= 2; });
    ramFails("ram-pte-pat-index", kRcRamScanout, "ram-pte", [](Fixture &f) { f.plat.ram.patIndex = 2; });
    ramFails("ram-physical", kRcRamScanout, "ram-physical", [](Fixture &f) { f.plat.ram.physical += 0x1000; });
    // K4: DisplayEarly reused a 0x3c entry at index 1, where xe2's table has 0xe (xe_pat_init would change it).
    ramFails("ram-pat-xe-match-0", kRcRamScanout, "ram-pat-xe-match", [](Fixture &f) {
        for (uint64_t i = 0; i < kRamPages; ++i) f.mmio.gsm[kRamGgtt / 4096 + i] = ramPte(i, 1);
        f.mmio.regs[0x4800 + 4] = 0x3c;
        f.mmio.regs[kMediaBase + 0x4800 + 4] = 0x3c;
        f.plat.ram.patIndex = 1;
    });
    ramFails("ram-window-misses-ram", kRcRamScanout, "ram-window", [](Fixture &f) {
        f.plat.window = {0x2000000, 0x3000000};
        f.plat.ram.windowBase = 0x2000000;
    });
    ramFails("ram-window-not-bootarg", kRcRamScanout, "ram-window", [](Fixture &f) { f.plat.hasWindow = false; });
    ramFails("ram-two-planes", kRcRamScanout, "ram-planes", [](Fixture &f) {
        f.mmio.regs[kRegTransconf + kPipeStride] = 0x80000000u;
        f.mmio.regs[kRegPlaneCtl + kPipeStride] = 0x84000000u;
        f.mmio.regs[kRegPlaneStride + kPipeStride] = 4096 / 64;
        f.mmio.regs[kRegPlaneSize + kPipeStride] = (15u << 16) | 1023u;
        f.mmio.regs[kRegPlaneSurf + kPipeStride] = 0x1400000;
    });
}

// #104: the daily HiDPI mode uses the alias, with the same pages and PAT as the main binding.
void testRamAlias() {
    constexpr uint64_t alias = 0x2540000, bytes = 0x1519000;
    for (unsigned which = 0; which < 8; ++which) {
        Fixture f;
        ramBoot(f);
        f.plat.ram.alias = alias;
        f.plat.ram.bytes = bytes;
        f.plat.ram.windowBytes = 0x3000000;
        f.plat.window = {kRamGgtt, 0x4000000};
        for (uint64_t i = 0; i < bytes / 4096; ++i) {
            f.mmio.gsm[kRamGgtt / 4096 + i] = ramPte(i);
            f.mmio.gsm[alias / 4096 + i] = ramPte(i);
        }
        f.mmio.regs[kRegPlaneStride] = 11520 / 64;
        f.mmio.regs[kRegPlaneSize] = (1919u << 16) | 2879u;
        f.mmio.regs[kRegPlaneSurf] = which == 0 ? kRamGgtt : alias;
        const char *failure = nullptr;
        switch (which) {
            case 2: f.plat.ram.alias += 4096; failure = "ram-surface"; break;
            case 3: f.plat.ram.alias = 0; failure = "ram-surface"; break;
            case 4: f.plat.ram.bytes = 0x1500000; failure = "ram-range"; break;
            case 5:
                f.plat.window.end = alias + bytes - 4096;
                f.plat.ram.windowBytes = f.plat.window.end - kRamGgtt;
                failure = "ram-window";
                break;
            case 6: f.mmio.gsm[alias / 4096] = ramPte(0, 2); failure = "ram-pte"; break;
            case 7: f.mmio.gsm[alias / 4096] = ramPte(1); failure = "ram-physical"; break;
        }
        CHECK_EQ(f.stage2a(false), failure ? kRcRamScanout : 0);
        if (failure) {
            CHECK_EQ(f.sink.get(2, "probe-fail"), failure);
            CHECK(!f.session.active && released(f.plat));
            CHECK(f.plat.ggttPublishes == 0 && f.plat.pats.empty());
        } else {
            CHECK(f.session.active && f.session.ram && f.session.scanFull);
        }
    }
}

// #102 C-2 at stage 6: PAT index 3 is read on both GTs under the probe's wake. With RAM facts a changed entry fails
// the handback -1018; in a D1 session it is recorded only.
void testRamHandback() {
    {
        Fixture f;
        ramBoot(f);
        CHECK_EQ(f.stage2a(false), 0);
        f.sink.out.clear();
        f.simulateXe();
        f.mmio.allowGsmWrites = true;
        HandbackReport rep{};
        const int32_t rc = f.handback(true, rep);
        CHECK_EQ(rc, 0);
        CHECK(rep.patRead && rep.patHeld && rep.patGt == 0x3c && rep.patMedia == 0x3c);
        CHECK_EQ(f.sink.get(6, "pat-hold"), "ok");
        CHECK_EQ(f.sink.get(6, "scrub"), "done");
        CHECK_EQ(f.sink.get(6, "balloon-hash-ok"), "1");
        CHECK_EQ(f.mmio.gsm[kGopGgtt / 4096], 0x3c000000ull | 3);  // the GOP's entries survived the scrub (D-d)
        CHECK_EQ(f.mmio.gsm[kRamGgtt / 4096], ramPte(0));
        CHECK_EQ(f.release(), 0);
        scenario("ram-handback-pat-held", f, rc, {6});
    }
    {
        Fixture f;
        ramBoot(f);
        CHECK_EQ(f.stage2a(false), 0);
        f.sink.out.clear();
        f.mmio.regs[kMediaBase + 0x4800 + 12] = 0;  // a GT reset window left the media GT's index 3 at 0
        HandbackReport rep{};
        const int32_t rc = f.handback(false, rep);
        CHECK_EQ(rc, kRcPatMismatch);
        CHECK(rep.patRead && !rep.patHeld);
        CHECK_EQ(f.sink.get(6, "pat-hold"), "changed");
        scenario("ram-handback-pat-changed", f, rc, {6});
    }
    {
        Fixture f;  // D1: recorded, not decided
        CHECK_EQ(f.stage2a(false), 0);
        f.sink.out.clear();
        f.mmio.regs[0x4800 + 12] = 0;
        HandbackReport rep{};
        const int32_t rc = f.handback(false, rep);
        CHECK_EQ(rc, 0);
        CHECK_EQ(f.sink.get(6, "pat-hold"), "changed");
        scenario("d1-handback-pat-changed", f, rc, {6});
    }
}

void testRamModeChange() {
    constexpr uint64_t alias = 0x1400000;
    Fixture f;
    ramBoot(f);
    f.plat.ram.alias = alias;
    for (uint64_t i = 0; i < kRamPages; ++i) f.mmio.gsm[alias / 4096 + i] = ramPte(i);
    CHECK_EQ(f.stage2a(false), 0);
    f.mmio.regs[kRegPlaneSurf] = static_cast<uint32_t>(alias);
    f.mmio.regs[kRegPlaneStride] = 3200 / 64;
    f.mmio.regs[kRegPlaneSize] = (599u << 16) | 799u;
    // Independent literal fixture ranges: 16 MiB RAM window, 16 firmware pages,
    // one stray page and 4 MiB GOP balloon. The active 3200x600 frame spans 469 pages.
    constexpr uint64_t balloonPages = 4096 + 16 + 1 + 1024;
    CHECK_EQ(f.session.balloonCount, 4u);
    CHECK(f.session.balloons[0].start==0x1000000 && f.session.balloons[0].end==0x2000000);
    CHECK(f.session.balloons[1].start==0x3000000 && f.session.balloons[1].end==0x3010000);
    CHECK(f.session.balloons[2].start==0x8000000 && f.session.balloons[2].end==0x8001000);
    CHECK(f.session.balloons[3].start==0xfea00000 && f.session.balloons[3].end==0xfee00000);
    const uint64_t before = f.mmio.gsmReads;
    CHECK_EQ(f.scanout(8), 0);
    CHECK_EQ(f.mmio.gsmReads - before, balloonPages + 469); // one protected hash and current frame, no full scan
    const uint64_t original = kRamGgtt / 4096 + kRamPages - 1;
    const uint64_t alternate = alias / 4096 + kRamPages - 1;
    for (uint64_t index : {kRamGgtt / 4096, original, alias / 4096, alternate, kGopGgtt / 4096 + 17}) {
        const uint64_t saved = f.mmio.gsm[index];
        f.mmio.gsm[index] ^= 4096;
        CHECK_EQ(f.scanout(8), kRcPteHash);
        f.mmio.gsm[index] = saved;
    }
    // Stable reverse transition: the admitted primary remains valid after an alias baseline.
    {
        Fixture reverse; ramBoot(reverse); reverse.plat.ram.alias=alias;
        for(uint64_t i=0;i<kRamPages;++i) reverse.mmio.gsm[alias/4096+i]=ramPte(i);
        reverse.mmio.regs[kRegPlaneSurf]=static_cast<uint32_t>(alias); CHECK_EQ(reverse.stage2a(false),0);
        reverse.mmio.regs[kRegPlaneSurf]=static_cast<uint32_t>(kRamGgtt);
        reverse.mmio.regs[kRegPlaneStride]=50; reverse.mmio.regs[kRegPlaneSize]=(599u<<16)|799u;
        CHECK_EQ(reverse.scanout(8),0);
    }
    // Protected tuple checks reject unknown or unaligned binding, changed control and transcoder.
    for(uint32_t surf : {uint32_t(alias+0x1000),uint32_t(alias+1)}) {
        f.mmio.regs[kRegPlaneSurf]=surf; CHECK(f.scanout(8)!=0);
    }
    f.mmio.regs[kRegPlaneSurf]=uint32_t(alias);
    for(uint32_t reg : {kRegPlaneCtl,kRegTransconf}) {
        const auto saved=f.mmio.regs[reg]; f.mmio.regs[reg]^=0x100; CHECK(f.scanout(8)!=0); f.mmio.regs[reg]=saved;
    }
    // Observe each mode register on both sides of the existing frame wait.
    for(uint32_t reg : {kRegPlaneCtl,kRegTransconf,kRegPlaneStride,kRegPlaneSize,kRegPlaneSurf}) {
        const auto saved=f.mmio.regs[reg]; f.plat.onSleep=[&]{f.mmio.regs[reg]^=(reg==kRegPlaneSurf?0x1000:1);};
        CHECK_EQ(f.scanout(8),kRcPlaneRegs); f.plat.onSleep={}; f.mmio.regs[reg]=saved;
    }
    f.mmio.regs[kRegPlaneStride] = 49;
    CHECK_EQ(f.scanout(8), kRcPlaneRegs); // 800 BGRA pixels cannot fit in 3136 bytes
    f.mmio.regs[kRegPlaneStride] = 50;
    f.plat.onSleep = [&] { f.mmio.regs[kRegPlaneSurf] = static_cast<uint32_t>(kRamGgtt); };
    CHECK_EQ(f.scanout(8), kRcPlaneRegs); // post-wait tuple differs
    f.plat.onSleep = {};
    f.mmio.regs[kRegPlaneSurf] = static_cast<uint32_t>(alias);
    f.mmio.frozen[0] = true;
    CHECK_EQ(f.scanout(8), kRcFrameStopped);
    f.mmio.frozen[0] = false;
    HandbackReport clean{};
    const uint64_t beforeCleanHandback=f.mmio.gsmReads;
    CHECK_EQ(f.handback(false, clean), 0); CHECK_EQ(clean.scanoutRc,0);
    CHECK_EQ(f.mmio.gsmReads-beforeCleanHandback,balloonPages+469); // one handback hash, not two
    f.mmio.gsm[original] ^= 4096;
    HandbackReport report{};
    const uint64_t beforeBadHandback=f.mmio.gsmReads;
    CHECK_EQ(f.handback(false, report), kRcPteHash);
    CHECK_EQ(report.scanoutRc, kRcPteHash); // failed protected digest must not be reported as scanout ok
    CHECK_EQ(f.mmio.gsmReads-beforeBadHandback,balloonPages+469); // failed hash also is not repeated

}

}  // namespace

// #108: once xe display owns the head Linux moves the surface to its own GGTT node (skl_fixup_initial_plane_config),
// may disable the plane (intel_plane_disable_noatomic) or stop the pipe for a modeset. Only the balloons, which hold
// the RAM binding the head parks on, are compared then.
void testDisplayOwned() {
    Fixture f;
    ramBoot(f);
    CHECK_EQ(f.stage2a(false), 0);
    f.mmio.regs[kRegPlaneSurf] = 0x4000000;  // xe's pin, outside the window and every scanout mapping
    CHECK_EQ(f.scanout(3), kRcPlaneRegs);    // not owned: the firmware head was disturbed
    f.plat.owned = true;
    CHECK_EQ(f.scanout(3), 0);
    f.mmio.regs[kRegPlaneCtl] = 0;
    f.mmio.regs[kRegPlaneSurf] = 0;
    f.mmio.frozen[0] = true;
    CHECK_EQ(f.scanout(4), 0);
    for (uint64_t index : {kRamGgtt / 4096, kRamGgtt / 4096 + kRamPages - 1, kGopGgtt / 4096}) {
        const uint64_t saved = f.mmio.gsm[index];
        f.mmio.gsm[index] ^= 4096;
        CHECK_EQ(f.scanout(5), kRcPteHash);
        f.mmio.gsm[index] = saved;
    }
    HandbackReport rep{};  // stage 6 is refused while owned (G7); the rule is the same if it ran
    CHECK_EQ(f.handback(true, rep), 0);
    CHECK_EQ(rep.scanoutRc, 0);
}

int main() {
    testHelpers();
    testPassWindow();
    testLnlObserved();
    testPassFull();
    testBootArgWindow();
    testNoLitPipe();
    testGfx0Busy();
    testFailures();
    testSlowBlock();
    testManyRuns();
    testGateAndScanout();
    testHandback();
    // #102 last, after the earlier scenarios.
    testRamRedirected();
    testRamAbsentD1();
    testRamFailures();
    testRamHandback();
    testRamAlias();
    testRamModeChange();
    testDisplayOwned();

    return finishSuite("probe");
}
