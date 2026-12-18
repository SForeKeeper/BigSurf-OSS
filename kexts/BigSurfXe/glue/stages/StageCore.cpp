// SPDX-License-Identifier: MIT
// Stage bodies (PLAN.md section 7.2 X13). Behaviour and registry keys: StageCore.hpp and the key list below.
//
// Registry keys added to the stage dictionaries (StageRecord: at most 48 values, 1024 string bytes per stage):
//   S2 (G2):  irqs-at-g2 (or irqs-at-g2=-1 without platform counters), xe-present=0 on a missing device; the
//             probe adds its G2 keys (bsxe_probe.hpp).
//   S3 (G3):  guc-status guc-version guc-submission ct-enabled guc-hw-status huc-status gsc-status wedged
//             irqs irq-vectors pat-gt-entries pat-gt-mismatches [pat-gt-first-bad pat-gt-got pat-gt-want]
//             pat-media-* (same) scanout scanout-rc (probe)
//   S2-S4 when xe_pci_probe fails: xe-probe-failed=<stage it failed in>
//   S4:       forcewake-hold gpu-power guc-pc-fallback-gt guc-pc-fallback-media
//             huc-media-status huc-version huc-load-info huc-query (#112 K1, media GT: up only after G3)
//             engines engine-count clear-bytes clear-ns clear-nonzero clear-err tlb-gt tlb-media
//             flat-ccs pat-gt-* pat-media-* (as S3; #102 PAT hold, also in S5, R and U close) scanout scanout-rc
//   S5:       <engine>-wc <engine>-wb (value read back), <engine>-wc-err/-wb-err (only on failure),
//             engines-tested stores-ok store-timeouts irqs scanout scanout-rc; per timed-out store (A55)
//             <engine>-<mode>-seqno-want/-seqno-start/-seqno-now/-guc-state/-guc-id/-lrc-ggtt/-irq-delta, -regs
//             (string "head:0x../tail:0x../.."), after the late wait <engine>-<mode>-late-ms (-1: still pending)
//             and -late-err, wedged late-pending; the render retry as <engine>-retry-<mode>[-err] (mode wc|wb).
//   R:        ping-engine forcewake-release c6-enable rc6-before rc6-after mc6-before mc6-after pings pings-ok rc6-advanced
//             c6-disable forcewake-hold scanout scanout-rc
//   S6:       jobs-pending [jobs-drained drained-errs wedged] forcewake-release irqs-before detached xe-released irqs-after-detach irqs-quiet irq-stopped, the
//             probe's handback keys, pci-closed; the service adds flr-suppressed-count.
// Log lines: ev=step what=<step> ... (one per step; every stage logs before and after each device action, because a
// freeze is silent with tlbto_us=0), ev=handback what=teardown|irq-quiet|gpu-busy.
#include "StageCore.hpp"

namespace bsxe {

namespace {

constexpr size_t kPairs = 320;
constexpr size_t kPairsWide = 640;  // the store-diag-regs line (A55): twelve registers in hex

void putKeySafe(Text &t, const char *s) {
    for (; s && *s; ++s) {
        const char c = *s;
        const bool ok = (c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') || c == '_' || c == '.' || c == '-';
        t.put(ok ? c : (c >= 'A' && c <= 'Z') ? static_cast<char>(c - 'A' + 'a') : '_');
    }
}

// "<engine>-<suffix>" as a record key (engine names are xe's "rcs0", "vecs0", ...).
void engineKey(char *buf, size_t cap, const char *engine, const char *suffix) {
    Text t(buf, cap);
    putKeySafe(t, engine);
    t.put('-');
    t.put(suffix);
}

// A failed xe/LinuxKPI call as a stage rc: -EIO, the value the stage results and the harness expect. The call's own
// errno is never lost: every caller logs it on the step line it decides (`err=`, `*-err=`; AUDIT-OV F-22).
int32_t callRc(int err) { return err == 0 ? 0 : -kEIO; }

}  // namespace

const char *workName(Work w) {
    switch (w) {
    case Work::None: return "none";
    case Work::Stage1: return "stage1";
    case Work::ProbeStart: return "probe-start";
    case Work::ResumeGate2: return "resume-g2";
    case Work::ResumeGate3: return "resume-g3";
    case Work::Stage5: return "stage5";
    case Work::Handback: return "handback";
    case Work::AbortAtGate: return "abort-at-gate";
    case Work::AbortRelease: return "abort-release";
    case Work::Rc6: return "rc6";
    case Work::UapiOpen: return "uapi-open";
    case Work::UapiClose: return "uapi-close";
    }
    return "unknown";
}

int32_t firstFailure(const int32_t *rcs, unsigned n) {
    for (unsigned i = 0; i < n; ++i)
        if (rcs[i] != 0) return rcs[i];
    return 0;
}

void StageRunner::record(const char *key, int64_t value) { k_.number(key, value); }
void StageRunner::recordStr(const char *key, const char *value) { k_.string(key, value); }
void StageRunner::log(const char *ev, int32_t rc, const char *pairs) { k_.log(ev, rc, pairs); }

// ---- entry points ---------------------------------------------------------------------------------------------

int32_t StageRunner::run(const WorkItem &item) {
    switch (item.work) {
    case Work::ProbeStart: return probeStart(item);
    case Work::Stage5: return stage5();
    case Work::Rc6: return rc6();
    case Work::Handback: return handback("handback");
    case Work::AbortRelease: return handback("abort-release");
    case Work::UapiOpen: return uapiOpen();
    case Work::UapiClose: return uapiClose();
    default: break;
    }
    // ResumeGate2/3 and AbortAtGate are consumed inside bsxe_gate; Stage1 and None never reach stage bodies.
    char pairs[kPairs];
    Text t(pairs, sizeof pairs);
    t.put("what=unexpected-work work=");
    t.put(workName(item.work));
    log("step", kRcGateProtocol, pairs);
    return kRcGateProtocol;
}

int32_t StageRunner::gateCheck(const WorkItem &item, int gate) {
    if (gate == 2 && item.stage == 2) return gate2(item);
    if (gate == 3 && item.stage == 3) return gate3(item);
    // A gate outside its stage is the core's protocol failure (A37); nothing of ours to check.
    char pairs[kPairs];
    Text t(pairs, sizeof pairs);
    t.put("what=gate-check-skipped gate=");
    t.putSigned(gate);
    t.put(" item-stage=");
    t.putSigned(item.stage);
    log("step", 0, pairs);
    return 0;
}

void StageRunner::quiesce(bool sleep) {
    if (!s_.attached || !x_.present()) {
        log("step", 0, sleep ? "what=quiesce reason=sleep live=0" : "what=quiesce reason=power live=0");
        return;
    }
    log("step", 0, sleep ? "what=quiesce reason=sleep live=1 action=xe-device-shutdown"
                         : "what=quiesce reason=power live=1 action=xe-device-shutdown");
    const int err = x_.quiesce();
    char pairs[kPairs];
    Text t(pairs, sizeof pairs);
    t.put("what=quiesce-done err=");
    t.putSigned(err);
    log("step", callRc(err), pairs);
}

// ---- stage 2: probe start, the attach that carries xe through G2/G3, and what follows it ----------------------

int32_t StageRunner::probeStart(const WorkItem &) {
    k_.step(1);
    const bool full = h_.scanFullRequested();
    log("step", 0, full ? "what=probe-start scan-full=1" : "what=probe-start scan-full=0");
    const int32_t rc = h_.probeStage2a(full);
    if (rc != 0) return rc;  // the probe released everything it took; nothing is live
    // A probe that came back after the 30 s watchdog quarantined the stage (a stalled config cycle, open or MMIO
    // loop cannot be interrupted) does not start xe: the quarantine keeps what the probe holds and starts nothing
    // new (glue-plan section 2.3); the worker records the late completion.
    if (h_.stageOverrun()) {
        log("step", kRcWatchdog, "what=xe-attach-skipped reason=watchdog");
        return kRcWatchdog;
    }

    k_.step(2);
    log("step", 0, "what=xe-attach-begin");
    s_.attached = h_.attach();
    const WorkItem now = h_.currentWork();
    s_.stage3Began = s_.reachedG3 || now.work == Work::ResumeGate2 || now.work == Work::ResumeGate3;
    {
        char pairs[kPairs];
        Text t(pairs, sizeof pairs);
        t.put("what=xe-attach-returned attached=");
        t.putUnsigned(s_.attached ? 1 : 0);
        t.put(" work=");
        t.put(workName(now.work));
        t.put(" current-stage=");
        t.putSigned(now.stage);
        log("step", 0, pairs);
    }
    switch (now.work) {
    case Work::ResumeGate3:  // stage 4 is current: xe_pci_probe ran to its end
        // The stage-4 watchdog may have fired while xe finished GT1 init after G3: then nothing new starts
        // (glue-plan section 2.3, as before the attach above); the quarantine keeps what xe holds.
        if (s_.attached) return tailOverrun("before-tail") ? kRcWatchdog : stage4Tail();
        break;
    case Work::AbortAtGate:  // 99 while parked: xe unwound; the handback is the stage-6 result
        return handback("abort-at-gate");
    case Work::None:
        // The session ended at the gate without a handback (sleep/power release or a protocol unwind). Nothing
        // is touched; a later 99 (Work::AbortRelease) hands back what the probe still holds.
        log("step", 0, "what=session-ended-at-gate");
        return 0;
    case Work::ProbeStart:   // xe_pci_probe failed before G2
    case Work::ResumeGate2:  // ... between G2 and G3
        break;
    default:
        return kRcGateProtocol;
    }
    record("xe-probe-failed", now.stage);
    // A53: an E-PAT-1 precheck or verify failure (xe_gt_init_hwconfig) is reported as the PAT result.
    const unsigned patFailures = x_.patFailures();
    const int32_t rcFailed = patFailures ? kRcPatMismatch : kRcXeProbe;
    char pairs[kPairs];
    Text t(pairs, sizeof pairs);
    t.put("what=xe-probe-failed failed-stage=");
    t.putSigned(now.stage);
    t.put(" attached=");
    t.putUnsigned(s_.attached ? 1 : 0);
    if (patFailures) {
        t.put(" pat-failures=");
        t.putUnsigned(patFailures);
    }
    log("step", rcFailed, pairs);
    return rcFailed;
}

// ---- G2: xe->info, then the probe's G2 checks (balloons, GGTT size, scanout) --------------------------------

int32_t StageRunner::gate2(const WorkItem &) {
    k_.step(20);
    if (!x_.present()) {
        record("xe-present", 0);
        log("step", kRcProbeXeInfo, "what=gate2 xe-present=0");
        return kRcProbeXeInfo;
    }
    bsxe_sx_info info;
    const int err = x_.info(info);
    if (err != 0) {
        log("step", kRcProbeXeInfo, "what=gate2 xe-info=unreadable");
        return kRcProbeXeInfo;
    }
    XeInfoObserved obs;
    obs.graphicsVerx100 = info.graphics_verx100;
    obs.mediaVerx100 = info.media_verx100;
    obs.dmaBits = info.dma_bits;
    obs.tiles = info.tiles;
    obs.gts = info.gts;
    obs.ggttBytes = info.ggtt_bytes;
    const int32_t rc = h_.probeGateCheck2(obs);

    uint64_t delivered = 0;
    unsigned vectors = 0;
    s_.irqBaseline = h_.irqCounters(delivered, vectors);
    s_.irqAtG2 = delivered;
    record("irqs-at-g2", s_.irqBaseline ? static_cast<int64_t>(delivered) : -1);
    return rc;
}

// ---- G3: GuC, CT, MSI, PAT on both GTs, wedged, scanout ---------------------------------------------------

int32_t StageRunner::gate3(const WorkItem &) {
    s_.reachedG3 = true;
    s_.stage3Began = true;
    k_.step(30);
    if (!x_.present()) {
        log("step", kRcGucNotRunning, "what=gate3 xe-present=0");
        return kRcGucNotRunning;
    }
    char pairs[kPairs];

    // GuC of GT0 (xe_gt_init(GT0) ran xe_uc_init_hw: upload, CT, default-LRC jobs).
    bsxe_sx_uc uc;
    int32_t rcGuc = 0, rcWedged = 0;
    if (x_.uc(0, uc) != 0) {
        rcGuc = kRcGucNotRunning;
        log("step", rcGuc, "what=guc gt=0 readable=0");
    } else {
        char ver[32];
        Text v(ver, sizeof ver);
        v.putUnsigned(uc.guc_major);
        v.put('.');
        v.putUnsigned(uc.guc_minor);
        v.put('.');
        v.putUnsigned(uc.guc_patch);
        record("guc-status", uc.guc_status);
        recordStr("guc-version", ver);
        record("guc-submission", uc.submission);
        record("ct-enabled", uc.ct);
        record("guc-hw-status", uc.guc_hw_status);
        record("huc-status", uc.huc_status);
        record("gsc-status", uc.gsc_status);
        record("wedged", uc.wedged);
        if (uc.guc_status != kUcRunning || !uc.submission || !uc.ct) rcGuc = kRcGucNotRunning;
        if (uc.wedged) rcWedged = kRcWedged;
        Text t(pairs, sizeof pairs);
        t.put("what=guc gt=0 status=");
        t.putSigned(uc.guc_status);
        t.put(" version=");
        t.put(ver);
        t.put(" submission=");
        t.putSigned(uc.submission);
        t.put(" ct=");
        t.putSigned(uc.ct);
        t.put(" hw-status=");
        t.putHex(uc.guc_hw_status);
        t.put(" huc=");
        t.putSigned(uc.huc_status);
        t.put(" gsc=");
        t.putSigned(uc.gsc_status);
        t.put(" wedged=");
        t.putSigned(uc.wedged);
        log("step", rcGuc ? rcGuc : rcWedged, pairs);
    }

    // MSI: xe_irq_install ran in stage 3; GuC CT traffic and the default-LRC jobs interrupt (D21: no INTx).
    k_.step(31);
    int32_t rcIrq = 0;
    uint64_t delivered = 0;
    unsigned vectors = 0;
    if (!h_.irqCounters(delivered, vectors)) {
        rcIrq = kRcNoMsi;
        record("irqs", -1);
        log("step", rcIrq, "what=irq counters=unavailable");
    } else {
        record("irqs", static_cast<int64_t>(delivered));
        record("irq-vectors", vectors);
        if (vectors == 0 || !s_.irqBaseline || delivered <= s_.irqAtG2) rcIrq = kRcNoMsi;
        Text t(pairs, sizeof pairs);
        t.put("what=irq delivered=");
        t.putUnsigned(delivered);
        t.put(" at-g2=");
        if (s_.irqBaseline) t.putUnsigned(s_.irqAtG2);
        else t.put("none");
        t.put(" vectors=");
        t.putUnsigned(vectors);
        log("step", rcIrq, pairs);
    }

    // PAT readback on both GTs (xe_gt_init_hwconfig of each ran in stage 3, with E-PAT-1 around xe_pat_init).
    k_.step(32);
    const int32_t rcPat = patCheck();

    k_.step(33);
    const int32_t rcScan = h_.probeScanoutCheck(3);
    // Priority: desktop damage first, then the device state, then the interrupt path, then the PAT table.
    const int32_t rcs[] = {rcScan, rcWedged, rcGuc, rcIrq, rcPat};
    return firstFailure(rcs, sizeof rcs / sizeof rcs[0]);
}

// ---- PAT hold: xe's whole table on both GTs (G3, and #102 C-2 at the end of 4, 5, R and U close) -------------

// Records pat-<gt>-entries/-mismatches (with -first-bad/-got/-want, or -err when unreadable) and returns
// kRcPatMismatch or 0. Only a GT reset (xe_gt.c do_gt_reset -> xe_pat_init) rewrites the table after stage 3.
int32_t StageRunner::patCheck() {
    char pairs[kPairs];
    int32_t rcPat = 0;
    bsxe_sx_info info;
    const unsigned gts = x_.info(info) == 0 ? info.gts : 1;
    for (unsigned gt = 0; gt < gts && gt < 2; ++gt) {
        const char *name = gt == 0 ? "gt" : "media";
        char key[kLogKeyMax + 1];
        bsxe_sx_pat p;
        const int err = x_.pat(gt, p);
        Text t(pairs, sizeof pairs);
        t.put("what=pat gt=");
        t.put(name);
        if (err != 0) {
            rcPat = kRcPatMismatch;
            Text kt(key, sizeof key);
            kt.put("pat-");
            kt.put(name);
            kt.put("-err");
            record(key, err);
            t.put(" readable=0 err=");
            t.putSigned(err);
            log("step", kRcPatMismatch, pairs);
            continue;
        }
        {
            Text kt(key, sizeof key);
            kt.put("pat-");
            kt.put(name);
            kt.put("-entries");
            record(key, p.entries);
        }
        {
            Text kt(key, sizeof key);
            kt.put("pat-");
            kt.put(name);
            kt.put("-mismatches");
            record(key, p.mismatches);
        }
        t.put(" entries=");
        t.putUnsigned(p.entries);
        t.put(" mismatches=");
        t.putUnsigned(p.mismatches);
        if (p.mismatches || p.entries == 0) {
            rcPat = kRcPatMismatch;
            const char *suffix[3] = {"-first-bad", "-got", "-want"};
            const unsigned value[3] = {p.first_bad, p.got, p.want};
            for (unsigned i = 0; i < 3 && p.mismatches; ++i) {
                Text kt(key, sizeof key);
                kt.put("pat-");
                kt.put(name);
                kt.put(suffix[i]);
                record(key, value[i]);
            }
            t.put(" first-bad=");
            t.putUnsigned(p.first_bad);
            t.put(" got=");
            t.putHex(p.got);
            t.put(" want=");
            t.putHex(p.want);
        }
        log("step", p.mismatches || p.entries == 0 ? kRcPatMismatch : 0, pairs);
    }
    return rcPat;
}

// ---- stage 4 tail: after xe_pci_probe returned ------------------------------------------------------------

// The current stage's watchdog fired (quarantine): log it and start no further device action.
bool StageRunner::tailOverrun(const char *where) {
    if (!h_.stageOverrun()) return false;
    char pairs[kPairs];
    Text t(pairs, sizeof pairs);
    t.put("what=stage4-tail-skipped reason=watchdog at=");
    t.put(where);
    log("step", kRcWatchdog, pairs);
    return true;
}

unsigned StageRunner::listEngines(bsxe_sx_engine *out, unsigned cap, int32_t &rc) {
    unsigned count = 0;
    const int err = x_.engines(out, cap, count);
    rc = callRc(err);
    if (err) {
        char pairs[kPairs];
        Text t(pairs, sizeof pairs);
        t.put("what=engines-err err=");
        t.putSigned(err);
        log("step", rc, pairs);
    }
    if (rc == 0 && count == 0) rc = kRcXeProbe;
    return count < cap ? count : cap;
}

// #112 K1: HuC lives on the media GT (xe_huc.c:75-79). Its xe_gt_init (xe_uc_init_hw: HuC DMA, GuC upload, SLPC,
// GuC authentication, xe_uc.c:189-214) runs after G3, which parks after GT0's xe_gt_init only (fork edit G3), so the
// first point where the media GT's HuC is final is here, after xe_pci_probe returned; at G3 it is still LOADABLE
// from xe_huc_init. Optional: never fails stage 4. huc-query is what DRM_XE_DEVICE_QUERY_UC_FW_VERSION(HuC) answers
// from the same state (xe_query.c:597-614).
void StageRunner::hucReport() {
    bsxe_sx_uc media;
    if (x_.uc(1, media) != 0) return;
    char pairs[kPairs];
    char ver[32];
    Text v(ver, sizeof ver);
    v.putUnsigned(media.huc_major);
    v.put('.');
    v.putUnsigned(media.huc_minor);
    v.put('.');
    v.putUnsigned(media.huc_patch);
    const int query = media.huc_status == kUcRunning ? 0 : -19;
    record("huc-media-status", media.huc_status);
    recordStr("huc-version", ver);
    record("huc-load-info", media.huc_load_info);
    record("huc-query", query);
    Text t(pairs, sizeof pairs);
    t.put("what=huc gt=1 status=");
    t.putSigned(media.huc_status);
    t.put(" version=");
    t.put(ver);
    t.put(" load-info=");
    t.putHex(media.huc_load_info);
    t.put(" query=");
    t.putSigned(query);
    log("step", 0, pairs);
}

int32_t StageRunner::stage4Tail() {
    char pairs[kPairs];
    k_.step(40);
    // #109: from GPU power level 2 the GuC owns RC6 and nothing may rely on a forcewake hold (PLAN-gpu-power 3.2).
    const int level = x_.powerLevel();
    int holdErr = 0;
    if (level < 2) {
        log("step", 0, "what=forcewake-hold-begin");
        holdErr = x_.hold(true);
        record("forcewake-hold", holdErr == 0 ? 1 : 0);
        Text t(pairs, sizeof pairs);
        t.put("what=forcewake-hold on=1 err=");
        t.putSigned(holdErr);
        log("step", callRc(holdErr), pairs);
    } else {
        record("forcewake-hold", 0);
        Text t(pairs, sizeof pairs);
        t.put("what=forcewake-hold on=0 gpu-power=");
        t.putUnsigned(static_cast<unsigned>(level));
        log("step", 0, pairs);
    }
    const int32_t rcHold = callRc(holdErr);
    record("gpu-power", level);
    record("guc-pc-fallback-gt", x_.pcFallback(0));
    record("guc-pc-fallback-media", x_.pcFallback(1));
    hucReport();

    if (tailOverrun("engines")) return kRcWatchdog;
    k_.step(41);
    bsxe_sx_engine engines[kStageEnginesMax];
    int32_t rcEngines = 0;
    const unsigned n = listEngines(engines, kStageEnginesMax, rcEngines);
    s_.engineCount = n;
    {
        char list[256];
        Text l(list, sizeof list);
        Text t(pairs, sizeof pairs);
        t.put("what=engines count=");
        t.putUnsigned(n);
        t.put(" list=");
        for (unsigned i = 0; i < n; ++i) {
            if (i) { l.put('/'); t.put('/'); }
            l.put(engines[i].name);
            l.put(':');
            l.putUnsigned(engines[i].cls);
            l.put(':');
            l.putUnsigned(engines[i].instance);
            l.put(':');
            l.putUnsigned(engines[i].gt);
            t.put(engines[i].name);
        }
        recordStr("engines", n ? list : "none");
        record("engine-count", n);
        if (!n) t.put("none");
        log("step", rcEngines, pairs);
    }

    if (tailOverrun("migrate-clear")) return kRcWatchdog;
    k_.step(42);
    bsxe_sx_info info;
    const bool haveInfo = x_.info(info) == 0;
    record("flat-ccs", haveInfo ? info.has_flat_ccs : -1);
    log("step", 0, "what=migrate-clear-begin bytes=0x200000");
    bsxe_sx_clear clear;
    const int clearErr = x_.migrateClear(kClearBytes, kFenceDeadlineMs, clear);
    int32_t rcClear = callRc(clearErr);
    if (clearErr == 0 || clear.timed_out) {
        if (clear.timed_out) rcClear = kRcFenceTimeout;
        else if (clear.fence_err) rcClear = kRcJobError;
        else if (clear.nonzero) rcClear = kRcReadback;
    }
    record("clear-bytes", clear.bytes);
    record("clear-ns", static_cast<int64_t>(clear.ns));
    record("clear-nonzero", clear.nonzero);
    record("clear-err", clearErr ? clearErr : clear.fence_err);
    {
        Text t(pairs, sizeof pairs);
        t.put("what=migrate-clear bytes=");
        t.putHex(clear.bytes);
        t.put(" us=");
        t.putUnsigned(clear.ns / 1000);
        t.put(" nonzero=");
        t.putUnsigned(clear.nonzero);
        if (clear.nonzero) {
            t.put(" first-nonzero=");
            t.putHex(clear.first_nonzero);
        }
        t.put(" timed-out=");
        t.putUnsigned(clear.timed_out ? 1 : 0);
        t.put(" fence-err=");
        t.putSigned(clear.fence_err);
        t.put(" err=");
        t.putSigned(clearErr);
        log("step", rcClear, pairs);
    }

    if (tailOverrun("tlb-ggtt")) return kRcWatchdog;
    k_.step(43);
    int32_t rcTlb = 0;
    const unsigned gts = haveInfo ? info.gts : 1;
    for (unsigned gt = 0; gt < gts && gt < 2; ++gt) {
        log("step", 0, gt == 0 ? "what=tlb-ggtt-begin gt=gt" : "what=tlb-ggtt-begin gt=media");
        const int err = x_.tlbGgtt(gt);
        record(gt == 0 ? "tlb-gt" : "tlb-media", err);
        if (err != 0 && rcTlb == 0) rcTlb = kRcTlbInval;
        Text t(pairs, sizeof pairs);
        t.put(gt == 0 ? "what=tlb-ggtt gt=gt err=" : "what=tlb-ggtt gt=media err=");
        t.putSigned(err);
        log("step", err ? kRcTlbInval : 0, pairs);
    }

    k_.step(44);
    const int32_t rcPat = patCheck();
    const int32_t rcScan = h_.probeScanoutCheck(4);
    const int32_t rcs[] = {rcScan, rcClear, rcTlb, rcEngines, rcHold, rcPat};
    return firstFailure(rcs, sizeof rcs / sizeof rcs[0]);
}

// ---- stage 5: store-dword per uabi engine, WC then WB ------------------------------------------------------

// A55: the snapshot bsxe_sx_run_store took of a store that missed its deadline, as two v1 lines (store-diag:
// the queue and its seqnos; store-diag-regs: the engine and GuC registers) and, with keys, stage-5 record values.
void StageRunner::storeDiag(const bsxe_sx_engine &e, const char *mode, const bsxe_sx_store &r, int64_t irqDelta,
                            bool keys) {
    const bsxe_sx_store_diag &d = r.diag;
    char pairs[kPairsWide];
    {
        Text t(pairs, sizeof pairs);
        t.put("what=store-diag engine=");
        t.put(e.name);
        t.put(" mode=");
        t.put(mode);
        t.put(" got=");
        t.putHex(r.got);
        t.put(" seqno-want=");
        t.putHex(d.lrc_seqno);
        t.put(" seqno-start=");
        t.putHex(d.lrc_start_seqno);
        t.put(" seqno-now=");
        t.putHex(d.lrc_seqno_now);
        t.put(" guc-state=");
        t.putHex(d.guc_state);
        t.put(" guc-id=");
        t.putUnsigned(d.guc_id);
        t.put(" lrc-ggtt=");
        t.putHex(d.lrc_ggtt);
        t.put(" irq-delta=");
        t.putSigned(irqDelta);
        t.put(" slot=");
        t.putSigned(r.park_slot);
        log("step", 0, pairs);
    }
    const char *names[] = {"head", "tail", "start", "ctl", "acthd", "ipehr", "eir", "esr", "mi-mode", "bbaddr",
                           "execlist-lo", "guc-status"};
    const unsigned values[] = {d.ring_head, d.ring_tail, d.ring_start, d.ring_ctl, d.acthd, d.ipehr, d.eir, d.esr,
                               d.mi_mode, d.bbaddr, d.execlist_lo, d.guc_status};
    static_assert(sizeof names / sizeof names[0] == sizeof values / sizeof values[0], "one name per register");
    char regs[kPairs];
    Text rt(regs, sizeof regs);
    {
        Text t(pairs, sizeof pairs);
        t.put("what=store-diag-regs engine=");
        t.put(e.name);
        t.put(" mode=");
        t.put(mode);
        t.put(" fw=");
        t.putUnsigned(d.regs ? 1 : 0);
        for (unsigned i = 0; i < sizeof values / sizeof values[0] && d.regs; ++i) {
            t.put(' ');
            t.put(names[i]);
            t.put('=');
            t.putHex(values[i]);
            if (i) rt.put('/');
            rt.put(names[i]);
            rt.put(':');
            rt.putHex(values[i]);
        }
        log("step", 0, pairs);
    }
    if (!keys) return;
    char prefix[kLogKeyMax + 1];
    engineKey(prefix, sizeof prefix, e.name, mode);
    const char *suffix[] = {"-seqno-want", "-seqno-start", "-seqno-now", "-guc-state", "-guc-id", "-lrc-ggtt",
                            "-irq-delta"};
    const int64_t number[] = {d.lrc_seqno, d.lrc_start_seqno, d.lrc_seqno_now, d.guc_state, d.guc_id, d.lrc_ggtt,
                              irqDelta};
    for (unsigned i = 0; i < sizeof number / sizeof number[0]; ++i) {
        char key[kLogKeyMax + 1];
        Text kt(key, sizeof key);
        kt.put(prefix);
        kt.put(suffix[i]);
        record(key, number[i]);
    }
    char key[kLogKeyMax + 1];
    Text kt(key, sizeof key);
    kt.put(prefix);
    kt.put("-regs");
    recordStr(key, d.regs ? regs : "unread");
}

// `mode` names the store in lines and keys: "wc", "wb", or "retry-wc"/"retry-wb" for the stage-5 render retry.
int32_t StageRunner::storeOne(const bsxe_sx_engine &e, unsigned index, bool wc, const char *mode, bsxe_sx_store &r,
                              bool keys) {
    const uint32_t want = kStoreMagic | ((e.cls & 0xff) << 8) | (e.instance & 0xff);
    char pairs[kPairs];
    {
        Text t(pairs, sizeof pairs);
        t.put("what=store-begin engine=");
        t.put(e.name);
        t.put(" mode=");
        t.put(mode);
        log("step", 0, pairs);
    }
    uint64_t irq0 = 0, irq1 = 0;
    unsigned vectors = 0;
    const bool counters = h_.irqCounters(irq0, vectors);
    const int err = x_.store(index, wc, want, kFenceDeadlineMs, r);
    const bool counted = counters && h_.irqCounters(irq1, vectors);
    int32_t rc = callRc(err);
    if (err == 0 || r.timed_out) {
        if (r.timed_out) rc = kRcFenceTimeout;
        else if (r.fence_err) rc = kRcJobError;
        else if (r.got != want) rc = kRcReadback;
    }
    char key[kLogKeyMax + 1];
    engineKey(key, sizeof key, e.name, mode);
    if (keys) record(key, r.got);
    if (keys && rc != 0) {
        char ekey[kLogKeyMax + 1];
        Text kt(ekey, sizeof ekey);
        kt.put(key);
        kt.put("-err");
        record(ekey, err ? err : r.timed_out ? kRcFenceTimeout : r.fence_err ? r.fence_err : kRcReadback);
    }
    Text t(pairs, sizeof pairs);
    t.put("what=store engine=");
    t.put(e.name);
    t.put(" mode=");
    t.put(mode);
    t.put(" want=");
    t.putHex(want);
    t.put(" got=");
    t.putHex(r.got);
    t.put(" us=");
    t.putUnsigned(r.ns / 1000);
    t.put(" timed-out=");
    t.putUnsigned(r.timed_out ? 1 : 0);
    t.put(" fence-err=");
    t.putSigned(r.fence_err);
    t.put(" err=");
    t.putSigned(err);
    log("step", rc, pairs);
    if (r.diag.valid) storeDiag(e, mode, r, counted ? static_cast<int64_t>(irq1 - irq0) : -1, keys);
    return rc;
}

int32_t StageRunner::stage5() {
    k_.step(50);
    if (!s_.attached || !x_.present()) {
        log("step", -kEIO, "what=store-no-device");
        return -kEIO;
    }
    bsxe_sx_engine engines[kStageEnginesMax];
    int32_t rcEngines = 0;
    const unsigned n = listEngines(engines, kStageEnginesMax, rcEngines);
    // A55 (hardware b9: rcs0, the first engine run, timed out; every other engine passed after it): the render
    // engines go last, so the others' results do not depend on what a render hang leaves behind.
    unsigned order[kStageEnginesMax];
    unsigned m = 0;
    for (int render = 0; render < 2; ++render)
        for (unsigned i = 0; i < n; ++i)
            if ((engines[i].cls == 0) == (render == 1)) order[m++] = i;  // DRM_XE_ENGINE_CLASS_RENDER
    int32_t rcStore = 0;
    unsigned ok = 0, timeouts = 0, tested = 0;
    int retryEngine = -1;  // the render engine whose store timed out: retried once after the late wait
    bool retryWc = true;
    struct Parked {
        unsigned engine;
        const char *mode;
        int slot;
    } parked[kStoreTimeoutsMax];
    unsigned nParked = 0;
    // X13R3-s56 F6: a timed-out engine gets no second BO, and after kStoreTimeoutsMax timeouts nothing more is
    // submitted (a stuck GuC fails the stage with -1020 instead of overrunning into a quarantine).
    for (unsigned k = 0; k < m && timeouts < kStoreTimeoutsMax; ++k) {
        const unsigned i = order[k];
        k_.step(51 + k);
        ++tested;
        for (int pass = 0; pass < 2; ++pass) {
            bsxe_sx_store r;
            const int32_t rc = storeOne(engines[i], i, pass == 0, pass == 0 ? "wc" : "wb", r, true);
            if (rc == 0) ++ok;
            else if (rcStore == 0) rcStore = rc;
            if (rc == kRcFenceTimeout) {
                ++timeouts;
                if (nParked < kStoreTimeoutsMax) parked[nParked++] = {i, pass == 0 ? "wc" : "wb", r.park_slot};
                if (engines[i].cls == 0 && engines[i].instance == 0) {
                    retryEngine = static_cast<int>(i);
                    retryWc = pass == 0;
                }
                break;
            }
        }
    }
    if (tested < m) {
        record("stores-stopped", tested);
        log("step", kRcFenceTimeout, "what=store-stopped reason=fence-timeouts");
    }

    // A55: what became of the parked stores (xe's own job timeout is 5 s), then one retry on the render engine.
    if (timeouts) {
        k_.step(80);
        char pairs[kPairs];
        {
            Text t(pairs, sizeof pairs);
            t.put("what=store-late-begin timeouts=");
            t.putUnsigned(timeouts);
            t.put(" wait-ms=");
            t.putUnsigned(kLateWaitMs);
            log("step", 0, pairs);
        }
        bsxe_sx_late late[BSXE_SX_PARK_MAX];
        unsigned count = 0;
        int wedged = 0;
        const unsigned pending = x_.lateWait(kLateWaitMs, late, BSXE_SX_PARK_MAX, count, wedged);
        for (unsigned j = 0; j < nParked; ++j) {
            const Parked &p = parked[j];
            const bool known = p.slot >= 0 && static_cast<unsigned>(p.slot) < count &&
                               static_cast<unsigned>(p.slot) < BSXE_SX_PARK_MAX;
            const bsxe_sx_late l = known ? late[p.slot] : bsxe_sx_late{0, 0, 0};
            const int64_t ms = l.signalled ? static_cast<int64_t>(l.ms) : -1;
            char key[kLogKeyMax + 1], prefix[kLogKeyMax + 1];
            engineKey(prefix, sizeof prefix, engines[p.engine].name, p.mode);
            {
                Text kt(key, sizeof key);
                kt.put(prefix);
                kt.put("-late-ms");
                record(key, ms);
            }
            {
                Text kt(key, sizeof key);
                kt.put(prefix);
                kt.put("-late-err");
                record(key, l.error);
            }
            Text t(pairs, sizeof pairs);
            t.put("what=store-late engine=");
            t.put(engines[p.engine].name);
            t.put(" mode=");
            t.put(p.mode);
            t.put(" slot=");
            t.putSigned(p.slot);
            t.put(" signalled=");
            t.putUnsigned(l.signalled ? 1 : 0);
            t.put(" late-ms=");
            t.putSigned(ms);
            t.put(" late-err=");
            t.putSigned(l.error);
            t.put(" wedged=");
            t.putSigned(wedged);
            log("step", l.signalled && l.error == 0 && !wedged ? 0 : kRcFenceTimeout, pairs);
        }
        record("wedged", wedged);
        record("late-pending", pending);

        if (retryEngine >= 0 && timeouts < kStoreTimeoutsMax) {
            k_.step(81);
            bsxe_sx_store r;
            const unsigned i = static_cast<unsigned>(retryEngine);
            if (storeOne(engines[i], i, retryWc, retryWc ? "retry-wc" : "retry-wb", r, true) == kRcFenceTimeout)
                ++timeouts;
        }
    }
    record("engines-tested", tested);
    record("stores-ok", ok);
    record("store-timeouts", timeouts);
    uint64_t delivered = 0;
    unsigned vectors = 0;
    record("irqs", h_.irqCounters(delivered, vectors) ? static_cast<int64_t>(delivered) : -1);
    k_.step(90);
    const int32_t rcPat = patCheck();
    const int32_t rcScan = h_.probeScanoutCheck(5);
    // The retry is evidence only: the first failure in submission order stays the stage result.
    const int32_t rcs[] = {rcScan, rcStore, rcEngines, rcPat};
    return firstFailure(rcs, sizeof rcs / sizeof rcs[0]);
}

// ---- R: RC6 (glue-plan section 6.3) ------------------------------------------------------------------------

int32_t StageRunner::rc6() {
    char pairs[kPairs];
    k_.step(1);
    if (!s_.attached || !x_.present()) {
        log("step", -kEIO, "what=rc6-no-device");
        return -kEIO;
    }
    bsxe_sx_engine engines[kStageEnginesMax];
    int32_t rcEngines = 0;
    const unsigned n = listEngines(engines, kStageEnginesMax, rcEngines);
    // A55: the pings go to bcs0 (RC6 covers GT0 whichever GT0 engine wakes it), not rcs0, whose store timed out
    // on hardware b9.
    unsigned ping = n;
    for (unsigned i = 0; i < n; ++i)
        if (engines[i].cls == 1 && engines[i].instance == 0) { ping = i; break; }  // DRM_XE_ENGINE_CLASS_COPY
    if (ping == n) {
        log("step", kRcXeProbe, "what=rc6 bcs0=missing");
        return rcEngines ? rcEngines : kRcXeProbe;
    }
    recordStr("ping-engine", engines[ping].name);

    // #109: from GPU power level 2 the GuC owns RC6 and no hold exists: R only observes (no hold, no RC_CONTROL).
    const bool gucRc = x_.powerLevel() >= 2;
    int relErr = 0, enErr = 0;
    if (gucRc) {
        log("step", 0, "what=rc6-observe owner=guc");
        record("forcewake-release", -1);
        record("c6-enable", -1);
    } else {
        // 1. release the forcewake-all hold; 2. C6 on both GTs under XE_FW_GT.
        log("step", 0, "what=rc6-forcewake-release");
        relErr = x_.hold(false);
        record("forcewake-release", relErr);
        log("step", 0, "what=rc6-c6-enable-begin");
        enErr = x_.c6(true);
        record("c6-enable", enErr);
    }
    uint64_t rc6Before = 0, mc6Before = 0;
    const int r0 = x_.residency(0, rc6Before);
    const int m0 = x_.residency(1, mc6Before);
    record("rc6-before", r0 ? -1 : static_cast<int64_t>(rc6Before));
    record("mc6-before", m0 ? -1 : static_cast<int64_t>(mc6Before));
    {
        Text t(pairs, sizeof pairs);
        t.put("what=rc6-c6-enable err=");
        t.putSigned(enErr);
        t.put(" rc6=");
        t.putUnsigned(rc6Before);
        t.put(" mc6=");
        t.putUnsigned(mc6Before);
        log("step", callRc(enErr), pairs);
    }

    // 3. every kRc6PingMs, kRc6Pings times: one store-dword on bcs0 (WB) and the residency counter.
    int32_t rcPing = 0;
    unsigned pingsOk = 0, pings = 0;
    uint64_t rc6Now = rc6Before;
    for (unsigned i = 0; i < kRc6Pings; ++i) {
        k_.step(10 + i);
        h_.sleepMs(kRc6PingMs);
        bsxe_sx_store r;
        const int32_t rc = storeOne(engines[ping], ping, false, "wb", r, false);
        ++pings;
        if (rc == 0) ++pingsOk;
        else if (rcPing == 0) rcPing = rc;
        x_.residency(0, rc6Now);
        const uint64_t ns = r.ns;
        Text t(pairs, sizeof pairs);
        t.put("what=rc6-ping i=");
        t.putUnsigned(i);
        t.put(" engine=");
        t.put(engines[ping].name);
        t.put(" rc6=");
        t.putUnsigned(rc6Now);
        t.put(" us=");
        t.putUnsigned(ns / 1000);
        log("step", rc, pairs);
        if (rc == kRcFenceTimeout) break;  // a parked job: stop submitting to a stuck engine
    }

    // 4. C6 off again and retake the hold.
    k_.step(30);
    uint64_t rc6After = 0, mc6After = 0;
    const int r1 = x_.residency(0, rc6After);
    const int m1 = x_.residency(1, mc6After);
    const int disErr = gucRc ? 0 : x_.c6(false);
    const int holdErr = gucRc ? 0 : x_.hold(true);
    record("rc6-after", r1 ? -1 : static_cast<int64_t>(rc6After));
    record("mc6-after", m1 ? -1 : static_cast<int64_t>(mc6After));
    record("pings", pings);
    record("pings-ok", pingsOk);
    // The counter is 32 bits (GT_GFX_RC6); advanced = a non-zero difference modulo 2^32.
    const bool advanced = r0 == 0 && r1 == 0 && ((rc6After - rc6Before) & 0xffffffffull) != 0;
    record("rc6-advanced", advanced ? 1 : 0);
    record("c6-disable", gucRc ? -1 : disErr);
    record("forcewake-hold", !gucRc && holdErr == 0 ? 1 : 0);
    {
        Text t(pairs, sizeof pairs);
        t.put("what=rc6-done engine=");
        t.put(engines[ping].name);
        t.put(" pings-ok=");
        t.putUnsigned(pingsOk);
        t.put(" rc6-before=");
        t.putUnsigned(rc6Before);
        t.put(" rc6-after=");
        t.putUnsigned(rc6After);
        t.put(" mc6-after=");
        t.putUnsigned(mc6After);
        t.put(" release-err=");
        t.putSigned(relErr);
        t.put(" c6-disable-err=");
        t.putSigned(disErr);
        t.put(" hold-err=");
        t.putSigned(holdErr);
        log("step", 0, pairs);
    }

    k_.step(40);
    const int32_t rcPat = patCheck();
    const int32_t rcScan = h_.probeScanoutCheck(kStageR);
    const int32_t rcs[] = {rcScan, rcPing, advanced ? 0 : kRcRc6Residency, callRc(enErr), callRc(disErr),
                           callRc(holdErr), callRc(relErr), rcPat};
    return firstFailure(rcs, sizeof rcs / sizeof rcs[0]);
}

// ---- sub-stage U: the D2 window's DRM device -----------------------------------------------------------------

int32_t StageRunner::uapiOpen() {
    char pairs[kPairs];
    k_.step(1);
    if (!s_.attached || !x_.present()) {
        log("step", kRcDrmRegister, "what=uapi-open-no-device");
        record("drm-register", -kEIO);
        return kRcDrmRegister;
    }
    k_.step(2);
    unsigned nodes = 0;
    const int err = x_.uapiRegister(nodes);
    record("drm-register", err);
    record("nodes", err == 0 ? nodes : 0);
#if BSXE_UAPI
    record("accel", err == 0 ? uapiAccelPrepare() : 0);  // K3: attached (1) or -errno; registered when the gate opens
#else
    record("accel", 0);
#endif
    {
        Text t(pairs, sizeof pairs);
        t.put("what=uapi-drm-register err=");
        t.putSigned(err);
        t.put(" nodes=");
        t.putUnsigned(err == 0 ? nodes : 0);
        log("step", err ? kRcDrmRegister : 0, pairs);
    }
    k_.step(3);
    const int32_t rcScan = h_.probeScanoutCheck(kStageU);
    // A registered device without its nodes is no window: the render and primary nodes are the transport.
    const int32_t rcReg = err ? kRcDrmRegister : nodes == 0 ? kRcDrmRegister : 0;
    if (rcScan == 0 && rcReg == 0) {
        // Last: /dev/dri appears only for a window that will open (agy D2 review F-03: a node that cannot be
        // published fails U instead of an open window without its transport).
        k_.step(4);
        const int pub = x_.uapiPublish();
        if (pub) {
            Text t(pairs, sizeof pairs);
            t.put("what=uapi-node-publish err=");
            t.putSigned(pub);
            log("step", kRcDrmRegister, pairs);
            return kRcDrmRegister;
        }
    }
    const int32_t rcs[] = {rcScan, rcReg};
    return firstFailure(rcs, sizeof rcs / sizeof rcs[0]);
}

int32_t StageRunner::uapiClose() {
    char pairs[kPairs];
    k_.step(11);
    if (!x_.present()) {
        log("step", kRcDrmUnregister, "what=uapi-close-no-device");
        record("drm-unregister", -kEIO);
        return kRcDrmUnregister;
    }
    const int err = x_.uapiUnregister();
    record("drm-unregister", err);
    {
        Text t(pairs, sizeof pairs);
        t.put("what=uapi-drm-unregister err=");
        t.putSigned(err);
        log("step", err ? kRcDrmUnregister : 0, pairs);
    }
    k_.step(12);
    const int32_t rcPat = patCheck();
    const int32_t rcScan = h_.probeScanoutCheck(kStageU);
    record("close-scanout-rc", rcScan);
    const int32_t rcs[] = {rcScan, err ? kRcDrmUnregister : 0, rcPat};
    return firstFailure(rcs, sizeof rcs / sizeof rcs[0]);
}

// ---- stage 6 / abort: glue-plan section 7.3 ----------------------------------------------------------------

int32_t StageRunner::handback(const char *why) {
    char pairs[kPairs];
    k_.step(60);
    const bool wasAttached = s_.attached;
    const bool probeLive = h_.probeActive();
    {
        Text t(pairs, sizeof pairs);
        t.put("what=teardown why=");
        t.put(why);
        t.put(" attached=");
        t.putUnsigned(wasAttached ? 1 : 0);
        t.put(" probe=");
        t.putUnsigned(probeLive ? 1 : 0);
        t.put(" xe-touched-ggtt=");
        t.putUnsigned(s_.stage3Began ? 1 : 0);
        log("handback", 0, pairs);
    }

    // 1. quiesce: no stage work is queued behind us; work whose fence missed its deadline gets 2 s more.
    const bool live = wasAttached && x_.present();
    bsxe_sx_drain_report drained;
    byteZero(&drained, sizeof drained);
    const unsigned pending = live ? x_.drain(kDrainMs, drained) : 0;
    record("jobs-pending", pending);
    if (live) {
        // A55: each drained fence's error (a ban or reset shows here) and whether xe declared the device wedged.
        char errs[kPairs];
        Text e(errs, sizeof errs);
        const unsigned shown = drained.drained < BSXE_SX_PARK_MAX ? drained.drained : BSXE_SX_PARK_MAX;
        for (unsigned i = 0; i < shown; ++i) {
            if (i) e.put('/');
            e.putSigned(drained.errors[i]);
        }
        record("jobs-drained", drained.drained);
        recordStr("drained-errs", shown ? errs : "none");
        record("wedged", drained.wedged);
        Text t(pairs, sizeof pairs);
        t.put("what=drained jobs=");
        t.putUnsigned(drained.drained);
        t.put(" errs=");
        t.put(shown ? errs : "none");
        t.put(" pending=");
        t.putUnsigned(pending);
        t.put(" wedged=");
        t.putSigned(drained.wedged);
        log("handback", 0, pairs);
    }
    if (pending || drained.wedged) {
        // The GPU may still write the parked BOs: detaching would free them under it. A wedged xe (A55) has
        // stopped its schedulers without completing their jobs, so the same holds. Keep everything (GFX0 open,
        // xe attached, guard set) like a quarantine; the next boot starts clean.
        Text t(pairs, sizeof pairs);
        t.put("what=gpu-busy why=");
        t.put(pending ? "jobs-pending" : "wedged");
        t.put(" jobs-pending=");
        t.putUnsigned(pending);
        t.put(" wedged=");
        t.putSigned(drained.wedged);
        log("handback", kRcHandbackLive, pairs);
        return kRcHandbackLive;
    }

    // 2. release the glue's forcewake-all hold.
    k_.step(61);
    if (wasAttached && x_.present()) record("forcewake-release", x_.hold(false));

    // 3. unbind through the shim: xe_pci_remove and the devres unwind (FLR suppressed, E-FLR-1..3).
    k_.step(62);
    uint64_t before = 0;
    unsigned vectors = 0;
    const bool counters = h_.irqCounters(before, vectors);
    record("irqs-before", counters ? static_cast<int64_t>(before) : -1);
    if (wasAttached) {
        log("handback", 0, "what=detach-begin");
        h_.detach();
        s_.attached = false;
        log("handback", 0, "what=detach-done");
    }
    record("detached", wasAttached ? 1 : 0);
    // 4. the balloons left with xe's drmm release (bsxe_ggtt_release) during the unwind.
    // X13R3-s56 F2: that release also clears bsxe_xe_device(). Still set = the drm_device kept a reference, so
    // drm_dev_init's pci_dev reference was never put: linux_pci_detach_device returned EBUSY (or the probe-fail
    // put_device was not the last), xe's workqueues and GuC objects live on, and neither nmx_port_detach nor the
    // failed attach can say so. Keep GFX0 open and everything else held, as for pending jobs: -1016, quarantine.
    const bool xeLeft = x_.present();
    record("xe-released", xeLeft ? 0 : 1);
    if (xeLeft) {
        log("handback", kRcHandbackLive, "what=xe-not-released");
        return kRcHandbackLive;
    }

    // 5.1-5.3, 6, 7: the probe's verification, GGTT scrub, balloon hash and scanout check.
    k_.step(63);
    HandbackOptions opt;
    opt.xeTouchedGgtt = s_.stage3Began;
    HandbackReport rep;
    byteZero(&rep, sizeof rep);
    const int32_t rcProbe = h_.probeHandback(opt, rep);

    // 5.4: MSI deliveries stop (unchanged for 500 ms after the vectors were torn down).
    k_.step(64);
    int32_t rcIrq = 0;
    if (wasAttached || probeLive) {
        uint64_t d0 = 0, d1 = 0;
        unsigned v0 = 0, v1 = 0;
        const bool c0 = h_.irqCounters(d0, v0);
        h_.sleepMs(kIrqQuietMs);
        const bool c1 = h_.irqCounters(d1, v1);
        const bool stopped = c0 && c1 && d0 == d1 && v1 == 0;
        record("irqs-after-detach", c0 ? static_cast<int64_t>(d0) : -1);
        record("irqs-quiet", c1 ? static_cast<int64_t>(d1) : -1);
        record("irq-stopped", c0 && c1 ? (stopped ? 1 : 0) : -1);
        if (!stopped) rcIrq = kRcHandbackLive;
        Text t(pairs, sizeof pairs);
        t.put("what=irq-quiet counters=");
        t.putUnsigned(c0 && c1 ? 1 : 0);
        t.put(" before=");
        t.putUnsigned(d0);
        t.put(" after=");
        t.putUnsigned(d1);
        t.put(" vectors=");
        t.putUnsigned(v1);
        log("handback", rcIrq, pairs);
    }

    // 8. unmap, refuse DMA, unbind, close GFX0 (always: closing is the safe direction even after a failed check).
    k_.step(65);
    h_.probeRelease();
    s_.reset();
    const int32_t rcs[] = {rcProbe, rcIrq};
    return firstFailure(rcs, sizeof rcs / sizeof rcs[0]);
}

}  // namespace bsxe
