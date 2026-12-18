// SPDX-License-Identifier: MIT
#include "ProbeCore.hpp"

#include "Sha256.hpp"

namespace bsxe {

namespace {

struct AckReg {
    uint32_t offset;
    const char *name;
};
// Forcewake acks the stage-6 check reads (bit 0 = FORCEWAKE_KERNEL, the bit xe's xe_force_wake.c:39-58 sets).
constexpr AckReg kAckRegs[6] = {
    {kRegAckGt, "gt"},
    {kRegAckRender, "render"},
    {kMediaBase + kRegAckGt, "media"},
    {kMediaBase + kRegAckVdbox0, "vdbox0"},
    {kMediaBase + kRegAckVebox0, "vebox0"},
    {kMediaBase + kRegAckGsc, "gsc"},
};
static_assert(sizeof kAckRegs / sizeof kAckRegs[0] == sizeof(HandbackReport{}.acks) / sizeof(uint32_t),
              "ack table and report out of sync");

constexpr uint32_t kPlaneEnable = 1u << 31;  // PLANE_CTL bit 31

void pairU(Text &t, const char *key, uint64_t v) {
    if (t.length()) t.put(' ');
    t.put(key);
    t.put('=');
    t.putUnsigned(v);
}
void pairI(Text &t, const char *key, int64_t v) {
    if (t.length()) t.put(' ');
    t.put(key);
    t.put('=');
    t.putSigned(v);
}
void pairX(Text &t, const char *key, uint64_t v) {
    if (t.length()) t.put(' ');
    t.put(key);
    t.put('=');
    t.putHex(v);
}
void pairS(Text &t, const char *key, const char *v) {
    if (t.length()) t.put(' ');
    t.put(key);
    t.put('=');
    t.put(v);
}

// First 8 bytes of a digest as 16 lowercase hex digits (a registry/log fingerprint, not the comparison).
void hashPrefix(const uint8_t digest[32], char out[17]) {
    static constexpr char digits[] = "0123456789abcdef";
    for (unsigned i = 0; i < 8; ++i) {
        out[2 * i] = digits[digest[i] >> 4];
        out[2 * i + 1] = digits[digest[i] & 0xf];
    }
    out[16] = 0;
}

void putLe64(uint8_t out[8], uint64_t v) {
    for (unsigned i = 0; i < 8; ++i) out[i] = static_cast<uint8_t>(v >> (8 * i));
}

uint64_t alignUp(uint64_t v, uint64_t a) { return v > UINT64_MAX - (a - 1) ? UINT64_MAX & ~(a - 1) : (v + a - 1) & ~(a - 1); }

// The first lit pipe whose primary plane is enabled: only such a pipe has scanout PTEs (and so a PAT index).
int firstLitPlane(const ScanoutSample &s, unsigned mask) {
    for (unsigned p = 0; p < kScanoutPipes; ++p)
        if ((mask & (1u << p)) && (s.pipe[p].planeCtl & kPlaneEnable)) return static_cast<int>(p);
    return -1;
}

// The pipe and plane registers in the keys of the stage-2 `what=baseline` line.
void pairPlane(Text &t, unsigned pipe, const PipeScanout &p) {
    pairU(t, "pipe", pipe);
    pairX(t, "transconf", p.transconf);
    pairX(t, "ctl", p.planeCtl);
    pairX(t, "stride", p.planeStride);
    pairX(t, "size", p.planeSize);
    pairX(t, "surf", p.planeSurf);
}

}  // namespace

uint64_t ggttBytesFromGgc(uint32_t ggc, uint64_t *gsmBytes) {
    const uint32_t ggms = (ggc >> kGgcGgmsShift) & kGgcGgmsMask;
    const uint64_t gsm = ggms ? (1ull << 20) << ggms : 0;
    if (gsmBytes) *gsmBytes = gsm;
    uint64_t bytes = gsm / 8 * kGgttPage;
    return bytes > kGucGgttTop ? kGucGgttTop : bytes;
}

void scanWindow(uint64_t ggttBytes, bool full, uint64_t surfaceEnd, const GgttRange &window, uint64_t &start,
                uint64_t &end, bool &fullOut) {
    const uint64_t top = ggttBytes > kGucGgttTop ? kGucGgttTop : ggttBytes;
    start = kWopcmBytes;
    uint64_t hi = surfaceEnd;
    if (window.end > window.start && window.end > hi) hi = window.end;
    if (full || hi == 0) {
        end = top;
    } else {
        end = alignUp(hi > UINT64_MAX - kScanMargin ? UINT64_MAX : hi + kScanMargin, kGgttPage);
        if (end > top) end = top;
    }
    if (end < start) end = start;
    fullOut = end == top;
}

RamMode ramMode(bool found, const RamScanoutFacts &f) {
    if (!found) return RamMode::Absent;
    static constexpr char kPreArm[] = "refused-";  // earlyRedirectRefusal (drivers/Display EarlyRedirect.cpp:17-31)
    bool preArm = true;
    for (unsigned i = 0; i + 1 < sizeof kPreArm && preArm; ++i) preArm = f.state[i] == kPreArm[i];
    if (preArm) return RamMode::Absent;
    return strEq(f.state, "redirected") ? RamMode::Redirected : RamMode::Other;
}

bool framebufferOwnsGfx0(const char *capability, const char *gfx0Adopt) {
    return !capability || !gfx0Adopt || !strEq(capability, "adopted-early-ram") || !strEq(gfx0Adopt, "adopted");
}

const char *scanoutVerdictName(const ScanoutResult &r) {
    if (r.rc == kRcPteHash) return "pte-changed";
    if (r.rc == kRcPlaneRegs) return "regs-changed";
    if (r.rc == kRcFrameStopped) return "frame-stopped";
    if (r.rc != 0) return "error";
    return r.litPipes ? "ok" : "skipped-pipe-off";
}

// Times each access of one MMIO loop; reports blocks of kMmioBlock accesses whose worst access took >= 1 ms.
struct Prober::LoopTimer {
    Prober &p;
    const char *loop;
    uint64_t accesses = 0, maxUs = 0, blockWorst = 0, block = 0, t0 = 0;
    unsigned inBlock = 0, slowBlocks = 0, logged = 0;

    LoopTimer(Prober &prober, const char *name) : p(prober), loop(name) {}
    void start() { t0 = p.hw_->nowUs(); }
    void stop() {
        const uint64_t t = p.hw_->nowUs();
        const uint64_t d = t >= t0 ? t - t0 : 0;
        ++accesses;
        if (d > maxUs) maxUs = d;
        if (d > blockWorst) blockWorst = d;
        if (++inBlock == kMmioBlock) close();
    }
    void close() {
        if (!inBlock) return;
        if (blockWorst >= kMmioSlowUs) {
            ++slowBlocks;
            if (logged < kSlowLogMax) {
                ++logged;
                char buf[160];
                Text t(buf, sizeof buf);
                pairS(t, "what", "mmio-slow");
                pairS(t, "loop", loop);
                pairU(t, "block", block);
                pairU(t, "accesses", inBlock);
                pairU(t, "worst-us", blockWorst);
                p.log("step", 0, t.c_str());
            }
        }
        ++block;
        inBlock = 0;
        blockWorst = 0;
    }
    void finish() { close(); }
};

void Prober::record(const char *key, int64_t value) { (void)k_.number(key, value); }
void Prober::recordStr(const char *key, const char *value) { (void)k_.string(key, value); }
void Prober::log(const char *ev, int32_t rc, const char *pairs) { k_.log(ev, rc, pairs); }

int32_t Prober::fail(int32_t rc, const char *what, const char *extra) {
    char buf[256];
    Text t(buf, sizeof buf);
    pairS(t, "what", what);
    if (extra && *extra) {
        t.put(' ');
        t.put(extra);
    }
    log("step", rc, t.c_str());
    recordStr("probe-fail", what);
    cleanup();
    return rc;
}

// Gives back everything stage 2a took, newest first. Nothing was published (publication is the last step).
// #102 C-5 admission, before GFX0 is opened. Absent facts keep the D1 rule (tlbto_us=0 required) and record
// nothing, so a D1 boot's S2 is unchanged. ProviderOpen is decided after the open (held: the open fails, -1006).
int32_t Prober::ramAdmit(RamMode mode, const RamScanoutFacts &f) {
    const bool tlbto = p_.bootArgTlbtoZero();
    if (mode == RamMode::Absent) {
        if (tlbto) return 0;
        recordStr("ram-scanout", "absent");
        recordStr("tlbto-guard", "none");
        return fail(kRcRamScanout, "tlbto-guard");
    }
    char buf[400];
    Text t(buf, sizeof buf);
    pairS(t, "what", "ram-scanout");
    pairS(t, "state", f.state[0] ? f.state : "none");
    pairS(t, "step", f.step[0] ? f.step : "none");
    pairS(t, "open", f.providerOpen[0] ? f.providerOpen : "none");
    pairU(t, "contract", f.contract);
    pairU(t, "idle", f.powerIdle ? 1 : 0);
    pairX(t, "gpu", f.gpu);
    pairX(t, "phys", f.physical);
    pairX(t, "bytes", f.bytes);
    pairX(t, "window-base", f.windowBase);
    pairX(t, "window-bytes", f.windowBytes);
    pairX(t, "inherited", f.inheritedSurface);
    pairU(t, "pat-index", f.patIndex);
    pairU(t, "tlbto-zero", tlbto ? 1 : 0);
    log("step", mode == RamMode::Redirected ? 0 : kRcRamScanout, t.c_str());
    if (mode == RamMode::Other) {
        char v[kRamTextMax + 16];
        Text r(v, sizeof v);
        r.put("refused:");
        r.put(f.state[0] ? f.state : "none");
        recordStr("ram-scanout", v);
        return fail(kRcRamScanout, "ram-scanout-state");
    }
    recordStr("ram-scanout", "redirected");
    record("ram-gpu", static_cast<int64_t>(f.gpu));
    record("ram-bytes", static_cast<int64_t>(f.bytes));
    record("ram-pat-index", f.patIndex);
    // C-3/C-4: a finished redirect, the contract, and DisplayEarly holding no forcewake.
    if (!strEq(f.step, "done") || f.contract != 1 || !f.powerIdle) return fail(kRcRamScanout, "ram-contract");
    s_.ram = true;
    return 0;
}

// #102 C-1 cross-checks against the stage-2a baseline: one lit plane scanning DisplayEarly's RAM through system
// PTEs with its PAT index, inside the boot-arg window DisplayEarly used.
int32_t Prober::ramCheckScanout(const RamScanoutFacts &f, const GgttRange &window, DmaMode dma) {
    char buf[200];
    Text t(buf, sizeof buf);
    unsigned pipes = 0, planes = 0;
    int lit = -1;
    for (unsigned p = 0; p < kScanoutPipes; ++p) {
        if (!(s_.litMask & (1u << p))) continue;
        ++pipes;
        if (s_.baseline.pipe[p].planeCtl & kPlaneEnable) ++planes, lit = static_cast<int>(p);
    }
    if (pipes != 1 || planes != 1) {
        pairX(t, "lit", s_.litMask);
        pairU(t, "planes", planes);
        return fail(kRcRamScanout, "ram-planes", t.c_str());
    }
    const PipeScanout &ps = s_.baseline.pipe[lit];
    uint64_t start = 0, end = 0;
    (void)surfaceRange(ps.planeSurf, ps.planeStride, ps.planeSize, start, end);  // checked by sample()
    pairX(t, "surf", ps.planeSurf);
    pairX(t, "pte-first", ps.firstPte);
    // Runtime source switches alternate between two bindings of the same RAM pages.
    const uint64_t binding = ps.planeSurf & ~uint32_t(kGgttPage - 1);
    if (binding != f.gpu && (!f.alias || binding != f.alias))
        return fail(kRcRamScanout, "ram-surface", t.c_str());
    const bool sized = f.bytes && f.bytes <= UINT64_MAX - binding && f.windowBytes <= UINT64_MAX - f.windowBase;
    const uint64_t ramEnd = sized ? binding + f.bytes : 0, winEnd = f.windowBase + f.windowBytes;
    if (!sized || start < binding || end > ramEnd) return fail(kRcRamScanout, "ram-range", t.c_str());
    if (window.end <= window.start || window.start != f.windowBase || window.end != winEnd ||
        binding < window.start || ramEnd > window.end)
        return fail(kRcRamScanout, "ram-window", t.c_str());
    // Both pre-established mappings must be inside the protected window, even when only one is active at S2.
    if (!f.gpu || f.gpu < window.start || f.gpu > window.end || f.bytes > window.end - f.gpu ||
        (f.alias && (f.alias < window.start || f.alias > window.end || f.bytes > window.end - f.alias)))
        return fail(kRcRamScanout, "ram-window", t.c_str());
    if (!(ps.firstPte & kPtePresent) || (ps.firstPte & kPteDm) || ps.patIndex != f.patIndex)
        return fail(kRcRamScanout, "ram-pte", t.c_str());
    if (dma == DmaMode::QualifiedIdentity && (ps.firstPte & kPteAddrMask) != f.physical)
        return fail(kRcRamScanout, "ram-physical", t.c_str());
    return 0;
}

void Prober::cleanup() {
    if (hw_ && awake_) (void)hw_->wake(false);
    awake_ = false;
    if (s_.mapped) p_.unmapBar0();
    if (s_.dmaSet) p_.refuseDma();
    if (s_.bound) p_.unbind();
    if (s_.opened) p_.closeGfx0();
    hw_ = nullptr;
    s_.reset();
}

int32_t Prober::sample(ScanoutSample &out, unsigned &litMask) {
    byteZero(&out, sizeof out);
    litMask = 0;
    LoopTimer timer(*this, "scanout");
    auto rd = [&](uint32_t off, uint32_t &v) {
        timer.start();
        int rc = hw_->read32(off, v);
        timer.stop();
        return rc;
    };
    for (unsigned p = 0; p < kScanoutPipes; ++p) {
        PipeScanout &ps = out.pipe[p];
        const uint32_t base = p * kPipeStride;
        if (rd(kRegTransconf + base, ps.transconf)) return -kEIO;
        if (!pipeLit(ps)) {
            ps.transconf = 0;  // an off pipe is skipped; do not compare its other bits
            continue;
        }
        litMask |= 1u << p;
        if (rd(kRegPlaneCtl + base, ps.planeCtl) || rd(kRegPlaneStride + base, ps.planeStride) ||
            rd(kRegPlaneSize + base, ps.planeSize) || rd(kRegPlaneSurf + base, ps.planeSurf))
            return -kEIO;
        Sha256 h;
        if (ps.planeCtl & kPlaneEnable) {
            uint64_t start = 0, end = 0;
            if (!surfaceRange(ps.planeSurf, ps.planeStride, ps.planeSize, start, end) || end > s_.ggttBytes ||
                start < kWopcmBytes) {
                char buf[128];
                Text t(buf, sizeof buf);
                pairS(t, "what", "surface-range");
                pairU(t, "pipe", p);
                pairX(t, "surf", ps.planeSurf);
                pairX(t, "stride", ps.planeStride);
                pairX(t, "size", ps.planeSize);
                log("step", -kEIO, t.c_str());
                return -kEIO;
            }
            for (uint64_t i = start / kGgttPage; i < end / kGgttPage; ++i) {
                uint64_t pte = 0;
                timer.start();
                int rc = hw_->readPte(i, pte);
                timer.stop();
                if (rc) return -kEIO;
                uint8_t le[8];
                putLe64(le, pte);
                h.update(le, sizeof le);
                if (i == start / kGgttPage) ps.firstPte = pte;
                ps.lastPte = pte;
            }
            ps.patIndex = static_cast<uint32_t>((ps.firstPte >> kPtePatShift) & (kPatEntries - 1));
        }
        h.final(ps.pteHash);
    }
    if (litMask) {
        for (unsigned p = 0; p < kScanoutPipes; ++p)
            if ((litMask & (1u << p)) && rd(kRegPipeFrameCount + p * kPipeStride, out.frame0[p])) return -kEIO;
        p_.sleepMs(100);
        for (unsigned p = 0; p < kScanoutPipes; ++p)
            if ((litMask & (1u << p)) && rd(kRegPipeFrameCount + p * kPipeStride, out.frame1[p])) return -kEIO;
    }
    timer.finish();
    return 0;
}

int32_t Prober::scan(const GgttRange *extras, unsigned extraCount) {
    BalloonPlan plan(s_.balloons, kBalloonMax + 1);
    if (plan.begin(kWopcmBytes, s_.scanEnd, extras, extraCount)) return -kEINVAL;
    LoopTimer timer(*this, "ggtt-scan");
    const uint64_t first = s_.scanStart / kGgttPage, total = s_.scanEnd / kGgttPage;
    // Below wopcm xe neither allocates nor clears (drm_mm starts at xe_wopcm_size); the planner clips there.
    for (uint64_t i = 0; i < first; ++i)
        if (plan.pte(i, 0)) return -kEIO;
    for (uint64_t i = first; i < total; ++i) {
        uint64_t pte = 0;
        timer.start();
        int rc = hw_->readPte(i, pte);
        timer.stop();
        if (rc || plan.pte(i, pte)) {
            char buf[96];
            Text t(buf, sizeof buf);
            pairS(t, "what", "ggtt-scan-fault");
            pairU(t, "index", i);
            pairU(t, "read-rc", static_cast<uint64_t>(rc < 0 ? -rc : rc));
            log("step", -kEIO, t.c_str());
            timer.finish();
            return -kEIO;
        }
    }
    timer.finish();
    const int n = plan.finish();
    if (n < 0) return -kEIO;
    s_.balloonCount = static_cast<unsigned>(n);
    record("scan-end", static_cast<int64_t>(s_.scanEnd));
    record("scan-full", s_.scanFull ? 1 : 0);
    record("scan-nonzero", static_cast<int64_t>(plan.nonZeroPtes()));
    record("scan-max-us", static_cast<int64_t>(timer.maxUs));
    record("scan-slow-blocks", timer.slowBlocks);
    record("balloons", s_.balloonCount);
    record("balloon-merges", static_cast<int64_t>(plan.forcedMerges()));
    for (unsigned i = 0; i < s_.balloonCount; ++i) {
        char buf[128];
        Text t(buf, sizeof buf);
        pairS(t, "what", "balloon");
        pairU(t, "i", i);
        pairX(t, "start", s_.balloons[i].start);
        pairX(t, "end", s_.balloons[i].end);
        log("step", 0, t.c_str());
    }
    return 0;
}

uint64_t Prober::balloonBytes() const {
    uint64_t bytes = 0;
    for (unsigned i = 0; i < s_.balloonCount; ++i) bytes += s_.balloons[i].end - s_.balloons[i].start;
    return bytes;
}

int32_t Prober::hashBalloons(uint8_t out[32]) {
    Sha256 h;
    LoopTimer timer(*this, "balloon-hash");
    for (unsigned b = 0; b < s_.balloonCount; ++b) {
        for (uint64_t i = s_.balloons[b].start / kGgttPage; i < s_.balloons[b].end / kGgttPage; ++i) {
            uint64_t pte = 0;
            timer.start();
            int rc = hw_->readPte(i, pte);
            timer.stop();
            if (rc) return -kEIO;
            uint8_t le[8];
            putLe64(le, pte);
            h.update(le, sizeof le);
        }
    }
    timer.finish();
    h.final(out);
    return 0;
}

int32_t Prober::readPats() {
    for (unsigned i = 0; i < kPatEntries; ++i)
        if (hw_->readPat(i, s_.patGt[i], s_.patMedia[i])) return -kEIO;
    return 0;
}

int32_t Prober::stage2a(const ProbeOptions &opt) {
    if (s_.active || s_.opened) {
        log("step", -kEBUSY, "what=probe-active");  // one probe per boot; the session is left as it is
        return -kEBUSY;
    }
    s_.reset();
    awake_ = false;
    hw_ = nullptr;

    k_.step(1);
    if (!p_.findGfx0(s_.gfx)) return fail(kRcProbeIdentity, "gfx0-missing");
    record("device-id", s_.gfx.device);
    record("subsystem", static_cast<int64_t>((uint32_t(s_.gfx.subvendor) << 16) | s_.gfx.subdevice));
    record("revision", s_.gfx.revision);
    record("bar0-base", static_cast<int64_t>(s_.gfx.bar0Base));
    record("bar2-base", static_cast<int64_t>(s_.gfx.bar2Base));
    record("bar2-bytes", static_cast<int64_t>(s_.gfx.bar2Bytes));
    if (s_.gfx.bar0Bytes != kBar0Bytes) {
        char buf[48];
        Text t(buf, sizeof buf);
        pairX(t, "bar0-bytes", s_.gfx.bar0Bytes);
        return fail(kRcProbeIdentity, "bar0-size", t.c_str());
    }
    RamScanoutFacts ram;
    byteZero(&ram, sizeof ram);
    if (int32_t rc = ramAdmit(ramMode(p_.ramScanout(ram), ram), ram)) return rc;

    k_.step(2);
    for (int attempt = 0; attempt < 2; ++attempt) {
        const bool owner = attempt == 0 && p_.framebufferOwnerPresent();
        if (attempt == 0 && !owner) continue;
        if (attempt == 1) {
            k_.step(3);
            if (p_.openGfx0()) break;
        }
        // PLAN-ADDENDA A40 (1): record the client list, ev=gfx0-busy, -1006; no borrowing.
        char holders[200];
        Text h(holders, sizeof holders);
        p_.describeHolders(h);
        if (!h.length()) h.put("none");
        recordStr("gfx0-holders", holders);
        char buf[300];
        Text t(buf, sizeof buf);
        pairS(t, "what", owner ? "framebuffer-owner" : "open-failed");
        pairS(t, "holders", holders);
        log("gfx0-busy", kRcOwner, t.c_str());
        cleanup();
        return kRcOwner;
    }
    s_.opened = true;
    recordStr("pci-open", "self");
    // #102 C-3: DisplayEarly says it still holds GFX0 and yet the open succeeded; the contract does not hold.
    if (s_.ram && !strEq(ram.providerOpen, "yielded")) return fail(kRcRamScanout, "ram-provider-held");

    k_.step(4);
    if (int rc = p_.bind(s_.bind)) {
        char buf[32];
        Text t(buf, sizeof buf);
        pairI(t, "bind-rc", rc);
        return fail(-kEIO, "pci-bind", t.c_str());
    }
    s_.bound = true;
    if (!s_.bind.ggcFromMmio) return fail(-kEIO, "ggc-unread");
    uint64_t gsm = 0;
    s_.ggttBytes = ggttBytesFromGgc(s_.bind.ggc, &gsm);
    record("ggc", s_.bind.ggc);
    record("ggtt-bytes", static_cast<int64_t>(s_.ggttBytes));
    if (s_.ggttBytes <= kWopcmBytes) return fail(-kEIO, "ggc-no-gsm");

    k_.step(5);
    const DmaDecision dma = p_.qualifyDma();
    s_.dmaSet = true;
    recordStr("dma-mode", dmaModeName(dma.mode));
    recordStr("dma-reason", dmaReasonName(dma.reason));
    record("dmar-gfx-base", static_cast<int64_t>(dma.gfxUnitBase));
    if (dma.rc != 0 || dma.mode == DmaMode::Refuse) {
        char buf[64];
        Text t(buf, sizeof buf);
        pairS(t, "reason", dmaReasonName(dma.reason));
        return fail(kRcDmaRefused, "dma-refused", t.c_str());
    }

    k_.step(6);
    {
        uint32_t types[kIrqTypesMax];
        const unsigned n = p_.interruptTypes(types, kIrqTypesMax);
        char list[2 * kIrqTypesMax + 8];
        Text l(list, sizeof list);
        unsigned msi = 0;
        for (unsigned i = 0; i < n && i < kIrqTypesMax; ++i) {
            if (i) l.put('/');
            const bool m = (types[i] & kIrqTypeMessaged) != 0;
            l.put(m ? 'M' : 'L');
            msi += m ? 1 : 0;
        }
        if (!l.length()) l.put("none");
        recordStr("irq-types", list);
        record("irq-msi", msi);
        char buf[96];
        Text t(buf, sizeof buf);
        pairS(t, "what", "irq-inventory");
        pairS(t, "types", list);
        pairU(t, "msi", msi);
        log("step", 0, t.c_str());
    }

    k_.step(7);
    if (!p_.mapBar0()) return fail(-kEIO, "bar0-map");
    s_.mapped = true;
    hw_ = p_.hw();
    if (!hw_) return fail(-kEIO, "no-lnl-backend");

    k_.step(8);
    {
        uint32_t gmdGt = 0, gmdMedia = 0, ackGt = 0, ackMedia = 0;
        if (hw_->read32(kRegGmdGt, gmdGt) || hw_->read32(kMediaBase + kRegGmdGt, gmdMedia) ||
            hw_->read32(kRegAckGt, ackGt) || hw_->read32(kMediaBase + kRegAckGt, ackMedia))
            return fail(-kEIO, "gmd-read");
        record("gmd-gt", gmdGt);
        record("gmd-media", gmdMedia);
        record("fw-ack-gt", ackGt);
        record("fw-ack-media", ackMedia);
        const int q = hw_->qualify();
        if (q) {
            char buf[96];
            Text t(buf, sizeof buf);
            pairX(t, "gmd-gt", gmdGt);
            pairX(t, "gmd-media", gmdMedia);
            pairX(t, "ack-gt", ackGt);
            pairX(t, "ack-media", ackMedia);
            if (q == kRcForcewakeBusy) return fail(kRcForcewakeBusy, "forcewake-busy", t.c_str());
            if (q == kRcProbeIdentity) return fail(kRcProbeIdentity, "gmd-id", t.c_str());
            return fail(-kEIO, "qualify", t.c_str());
        }
    }

    k_.step(9);
    if (int32_t rc = sample(s_.baseline, s_.litMask)) return fail(rc, "scanout-baseline");
    record("scanout-lit", s_.litMask);
    uint64_t surfaceEnd = 0;
    GgttRange extras[kBalloonExtraMax];
    unsigned extraCount = 0;
    {
        GgttRange pipes[kScanoutPipes];
        unsigned pipeCount = 0;
        for (unsigned p = 0; p < kScanoutPipes; ++p) {
            if (!(s_.litMask & (1u << p))) continue;
            const PipeScanout &ps = s_.baseline.pipe[p];
            char hash[17];
            hashPrefix(ps.pteHash, hash);
            char buf[256];
            Text t(buf, sizeof buf);
            pairS(t, "what", "baseline");
            pairU(t, "pipe", p);
            pairX(t, "transconf", ps.transconf);
            pairX(t, "ctl", ps.planeCtl);
            pairX(t, "stride", ps.planeStride);
            pairX(t, "size", ps.planeSize);
            pairX(t, "surf", ps.planeSurf);
            pairX(t, "pte-first", ps.firstPte);
            pairU(t, "pat", ps.patIndex);
            pairS(t, "pte-hash", hash);
            log("scanout", 0, t.c_str());
            uint64_t start = 0, end = 0;
            if ((ps.planeCtl & kPlaneEnable) && surfaceRange(ps.planeSurf, ps.planeStride, ps.planeSize, start, end)) {
                pipes[pipeCount++] = {start, end};
                if (end > surfaceEnd) surfaceEnd = end;
            }
        }
        const int lit = firstLitPlane(s_.baseline, s_.litMask);
        if (lit >= 0) {
            const PipeScanout &ps = s_.baseline.pipe[lit];
            char hash[17];
            hashPrefix(ps.pteHash, hash);
            recordStr("scanout-pte-hash", hash);
        }
        // Extras for the planner (kBalloonExtraMax = 4): the lit planes' surfaces and the boot-arg window. With
        // more than three lit planes their hull replaces them (one extra), so the window always fits.
        if (pipeCount > kBalloonExtraMax - 1) {
            GgttRange hull = pipes[0];
            for (unsigned i = 1; i < pipeCount; ++i) {
                if (pipes[i].start < hull.start) hull.start = pipes[i].start;
                if (pipes[i].end > hull.end) hull.end = pipes[i].end;
            }
            pipes[0] = hull;
            pipeCount = 1;
        }
        for (unsigned i = 0; i < pipeCount; ++i) extras[extraCount++] = pipes[i];
    }
    GgttRange window{0, 0};
    if (p_.bootArgWindow(window) && window.end > window.start) {
        window.start &= ~(kGgttPage - 1);
        window.end = alignUp(window.end, kGgttPage);
        extras[extraCount++] = window;
        record("bootarg-start", static_cast<int64_t>(window.start));
        record("bootarg-bytes", static_cast<int64_t>(window.end - window.start));
    } else {
        window = {0, 0};
    }
    if (s_.ram)
        if (int32_t rc = ramCheckScanout(ram, window, dma.mode)) return rc;

    k_.step(10);
    if (hw_->wake(true)) return fail(-kEIO, "forcewake-acquire");
    awake_ = true;
    if (readPats()) return fail(-kEIO, "pat-read");
    {
        char gt[64], media[64];
        Text g(gt, sizeof gt), m(media, sizeof media);
        for (unsigned i = 0; i < kPatEntries; ++i) {
            if (i) { g.put('/'); m.put('/'); }
            g.putHex(s_.patGt[i]);
            m.putHex(s_.patMedia[i]);
        }
        recordStr("pat-gt", gt);
        recordStr("pat-media", media);
        const int lit = firstLitPlane(s_.baseline, s_.litMask);   // agy review 3, C: timing on with the plane off has no PTE
        s_.patPublished = lit >= 0;
        s_.patIndex = lit >= 0 ? s_.baseline.pipe[lit].patIndex : 0;
        // A40 (5): publish and compare, do not decide. E-PAT-1 (X5) decides at stage 3.
        int64_t match = -1;
        if (s_.patPublished)
            match = s_.patGt[s_.patIndex] == kXe2PatTable[s_.patIndex] &&
                    s_.patMedia[s_.patIndex] == kXe2PatTable[s_.patIndex];
        record("pat-index", s_.patPublished ? static_cast<int64_t>(s_.patIndex) : -1);
        record("pat-xe-match", match);
        char buf[200];
        Text t(buf, sizeof buf);
        pairS(t, "what", "pat-baseline");
        pairS(t, "gt", gt);
        pairS(t, "media", media);
        pairI(t, "index", s_.patPublished ? static_cast<int64_t>(s_.patIndex) : -1);
        pairI(t, "xe-match", match);
        log("step", 0, t.c_str());
        // #102 D-e (C-2): xe_pat_init must rewrite the RAM scanout's PAT entry with the value it already has.
        if (s_.ram && match != 1) return fail(kRcRamScanout, "ram-pat-xe-match");
    }

    k_.step(11);
    scanWindow(s_.ggttBytes, opt.scanFull || s_.ram, surfaceEnd, window, s_.scanStart, s_.scanEnd, s_.scanFull);
    {
        char buf[128];
        Text t(buf, sizeof buf);
        pairS(t, "what", "ggtt-scan");
        pairX(t, "gsm-bytes", gsm);
        pairX(t, "command", s_.bind.command);
        pairX(t, "start", s_.scanStart);
        pairX(t, "end", s_.scanEnd);
        pairU(t, "full", s_.scanFull ? 1 : 0);
        pairU(t, "requested-full", opt.scanFull ? 1 : 0);
        log("step", 0, t.c_str());
    }
    if (int32_t rc = scan(extras, extraCount)) return fail(rc, "ggtt-scan");
    if (s_.ram) {
        bool protectedWindow = false;
        for (unsigned i = 0; i < s_.balloonCount; ++i)
            if (s_.balloons[i].start <= window.start && s_.balloons[i].end >= window.end)
                protectedWindow = true;
        if (!protectedWindow) return fail(kRcRamScanout, "ram-window-unprotected");
        s_.ramFacts = ram;
    }

    k_.step(12);
    if (hashBalloons(s_.balloonHash)) return fail(-kEIO, "balloon-hash");
    {
        char hash[17];
        hashPrefix(s_.balloonHash, hash);
        recordStr("balloon-hash", hash);
    }

    k_.step(13);
    awake_ = false;
    if (hw_->wake(false)) return fail(-kEIO, "forcewake-release");

    // Publication is last: PAT first (retractable with published = 0), then the GGTT list (bsxe_ggtt_publish has no
    // retraction: n = 0 means "explicitly empty").
    k_.step(14);
    if (int rc = p_.publishPat(s_.patPublished, s_.patIndex, s_.patGt[s_.patIndex], s_.patMedia[s_.patIndex])) {
        char buf[32];
        Text t(buf, sizeof buf);
        pairI(t, "publish-rc", rc);
        return fail(-kEIO, "pat-publish", t.c_str());
    }
    if (int rc = p_.publishGgtt(s_.balloons, s_.balloonCount)) {
        (void)p_.publishPat(false, 0, 0, 0);
        char buf[32];
        Text t(buf, sizeof buf);
        pairI(t, "publish-rc", rc);
        return fail(-kEIO, "ggtt-publish", t.c_str());
    }
    s_.active = true;
    if (s_.ram) recordStr("tlbto-guard", "ram");
    {
        char hash[17];
        hashPrefix(s_.balloonHash, hash);
        char buf[200];
        Text t(buf, sizeof buf);
        pairS(t, "what", "probe-ready");
        pairX(t, "ggtt-bytes", s_.ggttBytes);
        pairU(t, "balloons", s_.balloonCount);
        pairX(t, "balloon-bytes", balloonBytes());
        pairS(t, "balloon-hash", hash);
        pairX(t, "lit", s_.litMask);
        pairS(t, "dma", dmaModeName(dma.mode));
        log("step", 0, t.c_str());
    }
    return 0;
}

int32_t Prober::gateCheck2(const XeInfoObserved &xe) {
    if (!s_.active) return -kEINVAL;
    record("xe-graphics-verx100", xe.graphicsVerx100);
    record("xe-media-verx100", xe.mediaVerx100);
    record("xe-dma-bits", xe.dmaBits);
    record("xe-tiles", xe.tiles);
    record("xe-gts", xe.gts);
    record("xe-ggtt-bytes", static_cast<int64_t>(xe.ggttBytes));
    struct Field { const char *name; uint64_t got, want; };
    const Field fields[] = {
        {"graphics-verx100", xe.graphicsVerx100, kXeGraphicsVerx100},
        {"media-verx100", xe.mediaVerx100, kXeMediaVerx100},
        {"dma-bits", xe.dmaBits, kXeDmaBits},
        {"tiles", xe.tiles, kXeTiles},
        {"gts", xe.gts, kXeGts},
        {"ggtt-bytes", xe.ggttBytes, s_.ggttBytes},
    };
    int32_t rc = 0;
    for (const Field &f : fields) {
        if (f.got == f.want) continue;
        rc = kRcProbeXeInfo;
        char buf[128];
        Text t(buf, sizeof buf);
        pairS(t, "what", "xe-info");
        pairS(t, "field", f.name);
        pairU(t, "got", f.got);
        pairU(t, "want", f.want);
        log("step", kRcProbeXeInfo, t.c_str());
    }
    const int32_t scan = scanoutCheck(2);
    return rc ? rc : scan;
}

int32_t Prober::scanoutCheck(int afterStage, const bool *balloonHashOk) {
    if (!s_.active) return -kEINVAL;
    hw_ = p_.hw();
    if (!hw_) return -kEIO;
    ScanoutSample now;
    unsigned lit = 0;
    char buf[320];
    Text t(buf, sizeof buf);
    pairI(t, "after", afterStage);
    // #108: from display::Step::Noirq on xe display owns the head (DisplayTakeover.hpp owns()), and Linux programs
    // the pipe and plane on purpose: readout, sanitize, the initial-plane pin (skl_fixup_initial_plane_config moves
    // PLANE_SURF to xe's own GGTT node), the initial commit. Linux checks none of that against the firmware state,
    // so the plane registers, the surface's RAM binding, the surface PTE hash and the frame counter are not compared
    // (the dark timer, PLAN-xe-internal 5.2, watches the lit panel). Kept: the balloon PTE hash. The balloons hold the
    // RAM block's binding, which the head parks on at unbind and DisplayEarly relights at reclaim (plan 2.3, 5.2);
    // xe never writes them, so a change there is still damage. The registers are logged, not compared.
    if (p_.displayOwned()) {
        uint8_t hash[32];
        if (!balloonHashOk && hashBalloons(hash)) {
            pairS(t, "what", "balloon-hash-fault");
            log("scanout", -kEIO, t.c_str());
            recordStr("scanout", "error");
            record("scanout-rc", -kEIO);
            return -kEIO;
        }
        const bool kept = balloonHashOk ? *balloonHashOk : byteEq(hash, s_.balloonHash, sizeof hash);
        const int32_t rc = kept ? 0 : kRcPteHash;
        pairS(t, "owner", "xe-display");
        pairS(t, "balloons", kept ? "kept" : "changed");
        const int pipe = firstLitPlane(s_.baseline, s_.litMask);
        PipeScanout cur{};
        const uint32_t base = unsigned(pipe) * kPipeStride;
        if (pipe >= 0 && !hw_->read32(kRegTransconf + base, cur.transconf) &&
            !hw_->read32(kRegPlaneCtl + base, cur.planeCtl) && !hw_->read32(kRegPlaneStride + base, cur.planeStride) &&
            !hw_->read32(kRegPlaneSize + base, cur.planeSize) && !hw_->read32(kRegPlaneSurf + base, cur.planeSurf))
            pairPlane(t, unsigned(pipe), cur);
        log("scanout", rc, t.c_str());
        recordStr("scanout", kept ? "xe-display" : "pte-changed");
        record("scanout-rc", rc);
        return rc;
    }
    if (sample(now, lit)) {
        pairS(t, "what", "mmio-fault");
        log("scanout", -kEIO, t.c_str());
        recordStr("scanout", "error");
        record("scanout-rc", -kEIO);
        return -kEIO;
    }
    ScanoutResult r = compareScanout(s_.baseline, now);
    const int pipe = firstLitPlane(s_.baseline, s_.litMask);
    if (s_.ram && pipe >= 0) {
        const PipeScanout &old = s_.baseline.pipe[pipe], &cur = now.pipe[pipe];
        const bool changed = old.planeSurf != cur.planeSurf || old.planeStride != cur.planeStride ||
                             old.planeSize != cur.planeSize;
        if (changed) {
            uint8_t hash[32];
            if (!balloonHashOk && hashBalloons(hash)) {
                pairS(t, "what", "balloon-hash-fault");
                log("scanout", -kEIO, t.c_str());
                recordStr("scanout", "error");
                record("scanout-rc", -kEIO);
                return -kEIO;
            }
            if (balloonHashOk ? !*balloonHashOk : !byteEq(hash, s_.balloonHash, sizeof hash)) {
                r.pipe[pipe] = PipeVerdict::PteChanged;
                r.rc = kRcPteHash;
            } else {
                const RamScanoutFacts &f = s_.ramFacts;
                const uint64_t binding = cur.planeSurf & ~uint32_t(kGgttPage - 1);
                const uint64_t pitch = uint64_t(cur.planeStride & 0xfff) * 64;
                const uint64_t width = uint64_t(cur.planeSize & 0xffff) + 1;
                uint64_t start = 0, end = 0;
                const bool common = s_.litMask == lit && lit == (1u << pipe) &&
                    (cur.planeCtl & kPlaneEnable) && cur.planeCtl == old.planeCtl &&
                    cur.transconf == old.transconf && cur.patIndex == f.patIndex && cur.planeSurf == binding &&
                    surfaceRange(cur.planeSurf, cur.planeStride, cur.planeSize, start, end) &&
                    width * 4 <= pitch && start >= binding && end >= start;
                const bool ramBinding = (binding == f.gpu || (f.alias && binding == f.alias)) &&
                    f.bytes <= UINT64_MAX - binding && end <= binding + f.bytes &&
                    start >= f.windowBase && f.windowBytes <= UINT64_MAX - f.windowBase &&
                    end <= f.windowBase + f.windowBytes;
                const bool safe = common && ramBinding;
                uint32_t trans = 0, ctl = 0, stride = 0, size = 0, surf = 0;
                const uint32_t base = unsigned(pipe) * kPipeStride;
                if (hw_->read32(kRegTransconf + base, trans) || hw_->read32(kRegPlaneCtl + base, ctl) ||
                    hw_->read32(kRegPlaneStride + base, stride) || hw_->read32(kRegPlaneSize + base, size) ||
                    hw_->read32(kRegPlaneSurf + base, surf)) {
                    pairS(t, "what", "mode-reread-fault");
                    log("scanout", -kEIO, t.c_str());
                    recordStr("scanout", "error");
                    record("scanout-rc", -kEIO);
                    return -kEIO;
                }
                const bool stable = trans == cur.transconf && ctl == cur.planeCtl && stride == cur.planeStride &&
                                    size == cur.planeSize && surf == cur.planeSurf;
                r.pipe[pipe] = !safe || !stable ? PipeVerdict::RegsChanged :
                    now.frame0[pipe] == now.frame1[pipe] ? PipeVerdict::FrameStopped : PipeVerdict::Ok;
                r.rc = !safe || !stable ? kRcPlaneRegs :
                    now.frame0[pipe] == now.frame1[pipe] ? kRcFrameStopped : 0;
            }
        }
    }
    pairX(t, "lit", s_.litMask);
    pairX(t, "lit-now", lit);
    for (unsigned p = 0; p < kScanoutPipes; ++p) {
        if (!(s_.litMask & (1u << p))) continue;
        char key[8] = {'p', 'i', 'p', 'e', static_cast<char>('0' + p), 0};
        pairS(t, key, pipeVerdictName(r.pipe[p]));
    }
    // A failure names the register: the first failing pipe's current values, keyed like the baseline line.
    for (unsigned p = 0; r.rc && p < kScanoutPipes; ++p) {
        if (r.pipe[p] == PipeVerdict::Ok || r.pipe[p] == PipeVerdict::SkippedPipeOff) continue;
        pairPlane(t, p, now.pipe[p]);
        break;
    }
    log("scanout", r.rc, t.c_str());
    recordStr("scanout", scanoutVerdictName(r));
    record("scanout-rc", r.rc);
    return r.rc;
}

int32_t Prober::scrub(uint64_t &entries) {
    entries = 0;
    LoopTimer timer(*this, "ggtt-scrub");
    unsigned since = 0, b = 0;
    for (uint64_t i = kWopcmBytes / kGgttPage; i < s_.ggttBytes / kGgttPage; ++i) {
        const uint64_t addr = i * kGgttPage;
        while (b < s_.balloonCount && s_.balloons[b].end <= addr) ++b;
        if (b < s_.balloonCount && addr >= s_.balloons[b].start) continue;
        timer.start();
        int rc = hw_->writePte(i, 0);
        timer.stop();
        if (rc) return -kEIO;
        ++entries;
        if (++since == kScrubBarrierEvery) {
            since = 0;
            if (hw_->mediaBarrier()) return -kEIO;
        }
    }
    timer.finish();
    if (hw_->flushGgtt()) return -kEIO;
    record("scrub-max-us", static_cast<int64_t>(timer.maxUs));
    record("scrub-slow-blocks", timer.slowBlocks);
    return 0;
}

int32_t Prober::handback(const HandbackOptions &opt, HandbackReport &out) {
    byteZero(&out, sizeof out);
    if (!s_.active) {
        log("handback", 0, "what=verify ran=0");
        return 0;
    }
    out.ran = true;
    hw_ = p_.hw();
    if (!hw_) return out.rc = -kEIO;
    int32_t io = 0;
    bool acksClear = true;
    for (unsigned i = 0; i < sizeof kAckRegs / sizeof kAckRegs[0]; ++i) {
        if (hw_->read32(kAckRegs[i].offset, out.acks[i])) { io = -kEIO; break; }
        if (out.acks[i] & 1u) acksClear = false;
    }
    // A fresh LnlRegisters: qualify() re-checks GMD and both kernel acks (the glue's forcewake-idle proof).
    const int q = io ? -kEIO : hw_->qualify();
    out.forcewakeIdle = !io && acksClear && q == 0;
    uint32_t master = 0;
    if (!io && hw_->read32(kRegMasterIrq, master)) io = -kEIO;
    out.masterIrqOff = !io && !(master & kMasterIrqEnable);
    out.gucRunning = true;  // unknown until read under our own forcewake
    if (!io && out.forcewakeIdle) {
        if (hw_->wake(true)) {
            io = -kEIO;
        } else {
            awake_ = true;
            if (hw_->readAwake32(kRegGucStatus, out.gucStatus)) io = -kEIO;
            else out.gucRunning = ((out.gucStatus >> kGucUkernelShift) & 0xff) == kGucReady &&
                                  !(out.gucStatus & kGucMiaInReset);
            if (!io && s_.patPublished) {
                const int r = hw_->readPat(s_.patIndex, out.patGt, out.patMedia);
                if (r == -kEIO) io = -kEIO;
                out.patRead = r == 0;
                const uint32_t wantGt = opt.xeTouchedGgtt ? kXe2PatTable[s_.patIndex] : s_.patGt[s_.patIndex];
                const uint32_t wantMedia = opt.xeTouchedGgtt ? kXe2PatTable[s_.patIndex] : s_.patMedia[s_.patIndex];
                out.patHeld = out.patRead && out.patGt == wantGt && out.patMedia == wantMedia;
            }
        }
    }
    const char *scrubState = "skipped-forcewake";
    if (io) scrubState = "skipped-mmio-fault";
    else if (!out.forcewakeIdle) scrubState = "skipped-forcewake";
    else if (out.gucRunning) scrubState = "skipped-guc-running";
    else if (!opt.xeTouchedGgtt) scrubState = "skipped-no-xe";
    else if (scrub(out.scrubbedEntries)) io = -kEIO, scrubState = "failed";
    else out.scrubbed = true, scrubState = "done";
    if (awake_) {
        awake_ = false;
        if (hw_->wake(false)) io = -kEIO;
    }
    uint8_t hash[32];
    out.balloonHashOk = !io && hashBalloons(hash) == 0 && byteEq(hash, s_.balloonHash, sizeof hash);
    out.scanoutRc = io ? -kEIO : scanoutCheck(6, &out.balloonHashOk);
    if (io) out.rc = -kEIO;
    else if (!out.forcewakeIdle) out.rc = kRcForcewakeBusy;
    else if (!out.masterIrqOff || out.gucRunning) out.rc = kRcHandbackLive;
    else if (!out.balloonHashOk) out.rc = kRcPteHash;
    else if (out.scanoutRc) out.rc = out.scanoutRc;
    else if (s_.ram && !out.patHeld) out.rc = kRcPatMismatch;
    else out.rc = 0;
    const char *patHold = !s_.patPublished ? "skipped-no-pipe" : !out.patRead ? "unread" : out.patHeld ? "ok" : "changed";

    record("forcewake-idle", out.forcewakeIdle ? 1 : 0);
    record("master-irq-off", out.masterIrqOff ? 1 : 0);
    record("guc-status", out.gucStatus);
    record("guc-running", out.gucRunning ? 1 : 0);
    recordStr("scrub", scrubState);
    record("ggtt-scrubbed-entries", static_cast<int64_t>(out.scrubbedEntries));
    record("balloon-hash-ok", out.balloonHashOk ? 1 : 0);
    recordStr("pat-hold", patHold);
    char buf[400];
    Text t(buf, sizeof buf);
    pairS(t, "what", "verify");
    for (unsigned i = 0; i < sizeof kAckRegs / sizeof kAckRegs[0]; ++i) {
        char key[24];
        Text k(key, sizeof key);
        k.put("ack-");
        k.put(kAckRegs[i].name);
        pairX(t, key, out.acks[i]);
    }
    pairU(t, "forcewake-idle", out.forcewakeIdle ? 1 : 0);
    pairU(t, "master-irq-off", out.masterIrqOff ? 1 : 0);
    pairX(t, "guc-status", out.gucStatus);
    pairS(t, "scrub", scrubState);
    pairU(t, "scrubbed", out.scrubbedEntries);
    pairU(t, "balloon-hash-ok", out.balloonHashOk ? 1 : 0);
    pairI(t, "scanout-rc", out.scanoutRc);
    pairS(t, "pat-hold", patHold);
    if (out.patRead) {
        pairX(t, "pat-gt", out.patGt);
        pairX(t, "pat-media", out.patMedia);
    }
    log("handback", out.rc, t.c_str());
    return out.rc;
}

int32_t Prober::release() {
    const bool opened = s_.opened;
    if (hw_ && awake_ && s_.mapped) (void)hw_->wake(false);  // agy review 4, F-12: as cleanup(), before BAR0 goes
    if (s_.mapped) p_.unmapBar0();
    if (s_.dmaSet) p_.refuseDma();
    if (s_.bound) p_.unbind();
    if (s_.opened) p_.closeGfx0();
    record("pci-closed", opened ? 1 : 0);
    char buf[48];
    Text t(buf, sizeof buf);
    pairS(t, "what", "released");
    pairU(t, "pci-closed", opened ? 1 : 0);
    log("handback", 0, t.c_str());
    hw_ = nullptr;
    awake_ = false;
    s_.reset();
    return 0;
}

}  // namespace bsxe
