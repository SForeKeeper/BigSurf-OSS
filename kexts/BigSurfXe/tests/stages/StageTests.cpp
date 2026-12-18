// SPDX-License-Identifier: MIT
// Host suite for glue/stages (PLAN.md X13): stage bodies 2 (orchestration), G2/G3 checks, 4, 5, R, 6 and the
// shutdown quiesce, driven through StageRunner with a fake xe (FakeXe: the bsxe_stage_xe.h calls), a fake host
// (FakeHost: the bsxe_probe.hpp API, the shim attach that runs the gates the way xe_pci_probe does, the service's
// current work item, the platform MSI counters) and a sink that applies the service's rules (core StageRecord
// for keys, core LogLine with bsxe_log_v1's unknown-event fallback for lines).
//
// Oracles are literals from the plan and issue #97 (store values 0xB5E00000 | uabi class << 8 | instance, result
// codes, the teardown order of glue-plan section 7.3), not values recomputed by the code under test.
#include "../core/Check.hpp"

#include "../../glue/core/LogLine.hpp"
#include "../../glue/core/StageMachine.hpp"
#include "../../glue/core/Watchdog.hpp"
#include "../../glue/include/bsxe_pat_policy.h"
#include "../../glue/stages/StageCore.hpp"

#include <cstdlib>
#include <cstring>
#include <fstream>
#include <functional>
#include <map>
#include <sstream>
#include <string>
#include <vector>

using namespace bsxe;

namespace {

std::vector<std::string> trace;  // calls into the fakes, in order (the teardown-order oracle)

// ---- sink -------------------------------------------------------------------------------------------------------

class RecordingSink final : public ProbeSink {
public:
    int stage = 2;
    std::map<int, StageRecord> records;
    std::vector<std::string> out;
    unsigned recordErrors = 0, dropped = 0;
    std::vector<unsigned> steps;
    bool onWorker = true;  // stageQuiesce runs off the worker: serviceRecord* returns kEINVAL there

    void begin(int s) {
        stage = s;
        records[s].reset();
    }
    int number(const char *key, int64_t value) override {
        if (!onWorker) return kEINVAL;
        const int rc = records[stage].addNumber(key, value);
        if (rc) { ++recordErrors; std::fprintf(stderr, "record error stage=%d key=%s rc=%d\n", stage, key, rc); }
        return rc;
    }
    int string(const char *key, const char *value) override {
        if (!onWorker) return kEINVAL;
        const int rc = records[stage].addString(key, value);
        if (rc) { ++recordErrors; std::fprintf(stderr, "record error stage=%d key=%s rc=%d\n", stage, key, rc); }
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
    bool logged(const char *needle) const {
        for (auto &l : out)
            if (l.find(needle) != std::string::npos) return true;
        return false;
    }

private:
    uint64_t seq = 0;
};

// ---- fake xe ------------------------------------------------------------------------------------------------------

struct StoreScript {
    bool timeout = false;
    int fenceErr = 0;
    int err = 0;
    bool wrongValue = false;
};

class FakeXe final : public StageXe {
public:
    bool live = false;  // bsxe_xe_device() set (from xe_ggtt_init_early until the drmm release)
    bsxe_sx_info inf{2004, 2000, 46, 1, 2, 0xfee00000ull, 1};
    bsxe_sx_uc ucs[2] = {{10, 70, 72, 1, 1, 1, 1, 1, 0xf0f0, 0, 0, 0, 0, 0},
                         {10, 70, 72, 1, 1, 1, 1, 1, 0xf0f0, 0, 0, 0, 0, 0}};
    bsxe_sx_pat pats[2] = {{32, 0, 0, 0, 0}, {32, 0, 0, 0, 0}};
    int patErr[2] = {0, 0};
    unsigned patFailed = 0;  // bsxe_pat_failures: E-PAT-1 checks that failed inside xe_pci_probe
    std::vector<bsxe_sx_engine> engineList;
    int holdErr = 0;
    bool holding = false;
    unsigned holds = 0;
    bsxe_sx_clear clearResult{};
    int clearErr = 0;
    bool clearTimeout = false;
    std::function<void()> onClear;  // runs inside the clear (e.g. the stage watchdog fires meanwhile)
    int tlbErr[2] = {0, 0};
    std::map<std::string, StoreScript> storeScript;  // "<engine>-wc" / "<engine>-wb": every call
    std::map<std::string, std::vector<StoreScript>> storeCalls;  // per call, in order; then storeScript
    std::map<std::string, unsigned> storeCount;
    std::function<void()> onStore;   // runs inside every store (e.g. MSI deliveries meanwhile)
    std::map<int, bsxe_sx_late> lateScript;  // park slot -> outcome of the late wait (absent: still pending)
    int lateWedged = 0;
    unsigned lateWaits = 0;
    std::vector<int> drainErrors;    // fence->error of the fences a draining drain frees
    int drainWedged = 0;
    std::vector<uint32_t> storedValues;
    int c6Err = 0;
    bool c6On = false;
    uint64_t rc6 = 1000, mc6 = 500;
    bool rc6Advances = true;
    int level = 0;              // #109 bsxe_gpu_power_level
    int fallback[2] = {0, 0};   // #109 bsxe_guc_pc_fallback per GT
    bool gucRc6 = false;        // the GuC parks the GT between pings (levels 2/3)
    unsigned parked = 0;
    bool drainClears = false;
    unsigned quiesced = 0;
    int enginesErr = 0;

    FakeXe() {
        add("rcs0", 0, 0, 0);
        add("bcs0", 1, 0, 0);
        add("ccs0", 4, 0, 0);
        add("vcs0", 2, 0, 1);
        add("vcs1", 2, 1, 1);
        add("vecs0", 3, 0, 1);
        clearResult.bytes = kClearBytes;
        clearResult.ns = 1500000;
    }
    void add(const char *name, unsigned cls, unsigned inst, unsigned gt) {
        bsxe_sx_engine e{};
        std::snprintf(e.name, sizeof e.name, "%s", name);
        e.cls = cls;
        e.instance = inst;
        e.gt = gt;
        engineList.push_back(e);
    }

    bool present() override { return live; }
    int info(bsxe_sx_info &out) override {
        trace.push_back("xe.info");
        if (!live) return -19;
        out = inf;
        return 0;
    }
    // #112 K1: the media GT as xe_pci_probe leaves it. Its xe_gt_init_hwconfig (after G2) makes the HuC LOADABLE
    // (xe_huc.c:97); its xe_gt_init (xe_uc_init_hw: HuC DMA, GuC upload, authentication) runs after G3, which
    // parks after GT0 only (fork edit G3). scriptProbe clears mediaUp at G2 and sets it on the resume from G3.
    bool mediaUp = true;
    bsxe_sx_uc mediaBeforeInit{10, 70, 72, 1, 1, 1, 7, -1, 0xf0f0, 0, 9, 4, 13, 0x500000};
    int uc(unsigned gt, bsxe_sx_uc &out) override {
        trace.push_back("xe.uc" + std::to_string(gt));
        if (!live || gt > 1) return -19;
        out = gt == 1 && !mediaUp ? mediaBeforeInit : ucs[gt];
        return 0;
    }
    int pat(unsigned gt, bsxe_sx_pat &out) override {
        trace.push_back("xe.pat" + std::to_string(gt));
        if (!live || gt > 1) return -19;
        out = pats[gt];
        return patErr[gt];
    }
    unsigned patFailures() override { return patFailed; }
    int engines(bsxe_sx_engine *out, unsigned cap, unsigned &count) override {
        trace.push_back("xe.engines");
        count = static_cast<unsigned>(engineList.size());
        for (unsigned i = 0; i < count && i < cap; ++i) out[i] = engineList[i];
        return live ? enginesErr : -19;
    }
    int hold(bool on) override {
        trace.push_back(on ? "xe.hold1" : "xe.hold0");
        if (!on) { holding = false; return 0; }
        if (holding) return -16;
        if (holdErr) return holdErr;
        holding = true;
        ++holds;
        return 0;
    }
    int migrateClear(uint32_t bytes, uint32_t timeoutMs, bsxe_sx_clear &out) override {
        trace.push_back("xe.clear");
        CHECK_EQ(bytes, 2u << 20);       // issue #97: one 2 MiB system BO
        CHECK_EQ(timeoutMs, 2000u);      // 2 s fence deadline
        out = clearResult;
        if (clearTimeout) { out.timed_out = 1; ++parked; }
        if (onClear) onClear();
        return clearErr;
    }
    int tlbGgtt(unsigned gt) override {
        trace.push_back("xe.tlb" + std::to_string(gt));
        return gt < 2 ? tlbErr[gt] : -34;
    }
    int store(unsigned engine, bool wc, uint32_t value, uint32_t timeoutMs, bsxe_sx_store &out) override {
        CHECK(engine < engineList.size());
        CHECK_EQ(timeoutMs, 2000u);
        const std::string key = std::string(engineList[engine].name) + (wc ? "-wc" : "-wb");
        trace.push_back("xe.store:" + key);
        storedValues.push_back(value);
        byteZero(&out, sizeof out);
        out.want = value;
        out.ns = 40000 + engine * 1000;
        const unsigned call = storeCount[key]++;
        StoreScript s = storeCalls.count(key) && call < storeCalls[key].size() ? storeCalls[key][call]
                        : storeScript.count(key) ? storeScript[key] : StoreScript{};
        out.park_slot = -1;
        if (onStore) onStore();
        if (s.err) return s.err;
        if (s.timeout) {
            // bsxe_sx_run_store's A55 snapshot: the ring never started the batch (start seqno one behind).
            out.timed_out = 1;
            out.park_slot = static_cast<int>(parked++);
            out.ns = 2000000000ull + engine * 1000;
            bsxe_sx_store_diag &d = out.diag;
            d.valid = 1;
            d.regs = holding ? 1 : 0;
            d.lrc_seqno = 0xffffff82u + call;
            d.lrc_start_seqno = d.lrc_seqno_now = d.lrc_seqno - 1;
            d.guc_state = 0x3;
            d.guc_id = 2 + engine;
            d.lrc_ggtt = 0xfef000u + engine * 0x5000u;
            if (d.regs) {
                d.ring_head = 0x18;
                d.ring_tail = 0x60;
                d.ring_start = 0xfef3000u + engine * 0x5000u;
                d.ring_ctl = 0x3001;
                d.acthd = 0xfef3018u + engine * 0x5000u;
                d.ipehr = 0x18800101;
                d.mi_mode = 0x200;
                d.bbaddr = 0x0;
                d.execlist_lo = 0x1;
                d.guc_status = 0x8002f0ec;
            }
            return 0;
        }
        out.fence_err = s.fenceErr;
        out.got = s.wrongValue ? 0 : value;
        if (!c6On && !gucRc6) return 0;
        if (rc6Advances) rc6 += 3000;
        return 0;
    }
    int powerLevel() override { return level; }
    int pcFallback(unsigned gt) override { return gt < 2 ? fallback[gt] : 0; }
    int c6(bool enable) override {
        trace.push_back(enable ? "xe.c6-on" : "xe.c6-off");
        if (c6Err) return c6Err;
        c6On = enable;
        return 0;
    }
    int residency(unsigned gt, uint64_t &out) override {
        out = gt == 0 ? rc6 : mc6;
        return gt < 2 ? 0 : -34;
    }
    unsigned drain(uint32_t timeoutMs, bsxe_sx_drain_report &out) override {
        trace.push_back("xe.drain");
        CHECK_EQ(timeoutMs, 2000u);
        byteZero(&out, sizeof out);
        if (drainClears) {
            out.drained = parked;
            for (unsigned i = 0; i < parked && i < BSXE_SX_PARK_MAX; ++i)
                out.errors[i] = i < drainErrors.size() ? drainErrors[i] : 0;
            parked = 0;
        }
        out.wedged = drainWedged;
        out.pending = parked;
        return parked;
    }
    unsigned lateWait(uint32_t timeoutMs, bsxe_sx_late *out, unsigned cap, unsigned &count, int &wedged) override {
        trace.push_back("xe.late-wait");
        CHECK_EQ(timeoutMs, 16000u);  // A55: one wait, 16 s, for every parked fence
        ++lateWaits;
        count = parked;
        wedged = lateWedged;
        unsigned pending = 0;
        for (unsigned i = 0; i < parked && i < cap; ++i) {
            out[i] = lateScript.count(static_cast<int>(i)) ? lateScript[static_cast<int>(i)] : bsxe_sx_late{0, 0, 0};
            pending += out[i].signalled ? 0 : 1;
        }
        return pending;
    }
    int quiesce() override {
        trace.push_back("xe.quiesce");
        ++quiesced;
        holding = false;
        return 0;
    }
    // D2 sub-stage U
    int registerErr = 0, unregisterErr = 0;
    unsigned registerNodes = 2;
    bool registered = false;
    int uapiRegister(unsigned &nodes) override {
        trace.push_back("xe.drm-register");
        nodes = 0;
        if (!live) return -19;
        if (registerErr) return registerErr;
        registered = true;
        nodes = registerNodes;
        return 0;
    }
    int uapiUnregister() override {
        trace.push_back("xe.drm-unregister");
        if (!live) return -19;
        if (unregisterErr) return unregisterErr;
        registered = false;
        return 0;
    }
    int publishErr = 0;
    bool published = false;  // the nodes are in /dev (the real one leaves none behind on an error)
    int uapiPublish() override {
        trace.push_back("xe.publish");
        if (publishErr) return publishErr;
        published = true;
        return 0;
    }
};

// ---- fake host: probe API, shim attach running the gates, service work item, MSI counters ---------------------

class FakeHost final : public StageHost {
public:
    FakeXe &xe;
    RecordingSink &sink;
    int32_t rc2a = 0, rcGate2 = 0, rcHandback = 0;
    int patXeMatch = -1;           // >= 0: stage 2a records pat-index 0 and this pat-xe-match (A53 scenarios)
    std::map<int, int32_t> rcScanout;
    bool active = false, scanFull = false;
    bool counters = true;
    bool overrun = false;          // the stage watchdog fired while the probe ran
    uint64_t delivered = 3;
    unsigned vectors = 0;
    uint64_t irqPerSleep = 0;      // deliveries that keep arriving (a live interrupt source)
    WorkItem current;
    HandbackOptions lastOpt{false};
    unsigned handbacks = 0, releases = 0, detaches = 0, sleptMs = 0;
    bool detachKeepsXe = false;    // X13R3-s56 F2: the drm_device kept a reference through the detach
    // What xe_pci_probe does inside the attach: returns whether a driver attached.
    std::function<bool()> probe;

    FakeHost(FakeXe &x, RecordingSink &s) : xe(x), sink(s) {}

    int32_t probeStage2a(bool full) override {
        trace.push_back(full ? "probe.2a(full)" : "probe.2a");
        if (rc2a == 0) active = true;
        if (patXeMatch >= 0) {
            sink.number("pat-index", 0);
            sink.number("pat-xe-match", patXeMatch);
        }
        return rc2a;
    }
    int32_t probeGateCheck2(const XeInfoObserved &x) override {
        trace.push_back("probe.gate2");
        CHECK_EQ(x.graphicsVerx100, xe.inf.graphics_verx100);
        CHECK_EQ(x.mediaVerx100, xe.inf.media_verx100);
        CHECK_EQ(x.dmaBits, xe.inf.dma_bits);
        CHECK_EQ(x.gts, xe.inf.gts);
        CHECK_EQ(x.ggttBytes, xe.inf.ggtt_bytes);
        sink.number("scanout-rc", rcGate2);
        return rcGate2;
    }
    int32_t probeScanoutCheck(int afterStage) override {
        trace.push_back("probe.scanout" + std::to_string(afterStage));
        const int32_t rc = rcScanout.count(afterStage) ? rcScanout[afterStage] : 0;
        sink.string("scanout", rc ? "pte-changed" : "ok");
        sink.number("scanout-rc", rc);
        return rc;
    }
    int32_t probeHandback(const HandbackOptions &opt, HandbackReport &out) override {
        trace.push_back(opt.xeTouchedGgtt ? "probe.handback(touched)" : "probe.handback");
        lastOpt = opt;
        ++handbacks;
        out.ran = active;
        out.rc = rcHandback;
        sink.number("probe-handback-ran", active ? 1 : 0);
        return active ? rcHandback : 0;
    }
    int32_t probeRelease() override {
        trace.push_back("probe.release");
        ++releases;
        active = false;
        return 0;
    }
    bool probeActive() override { return active; }
    bool scanFullRequested() override { return scanFull; }
    bool attach() override {
        trace.push_back("shim.attach");
        bool attached = probe ? probe() : false;
        trace.push_back(attached ? "shim.attach-returned(dev)" : "shim.attach-returned(null)");
        return attached;
    }
    void detach() override {
        trace.push_back("shim.detach");
        ++detaches;
        xe.live = detachKeepsXe;   // drmm release cleared bsxe_xe_device() (unless F2)
        vectors = 0;       // irq_uninstall freed the vector
    }
    WorkItem currentWork() override { return current; }
    bool stageOverrun() override { return overrun; }
    bool irqCounters(uint64_t &d, unsigned &v) override {
        if (!counters) return false;
        d = delivered;
        v = vectors;
        return true;
    }
    void sleepMs(unsigned ms) override {
        sleptMs += ms;
        delivered += irqPerSleep;
    }
};

// ---- fixture ------------------------------------------------------------------------------------------------------

WorkItem item(Work w, int stage) {
    WorkItem i;
    i.work = w;
    i.stage = stage;
    i.epoch = static_cast<uint64_t>(stage);
    return i;
}

struct Fixture {
    RecordingSink sink;
    FakeXe xe;
    FakeHost host{xe, sink};
    StageSession session{};

    Fixture() {
        session.reset();
        trace.clear();
    }
    StageRunner runner() { return StageRunner(session, xe, host, sink); }
    int32_t gate(const WorkItem &w, int g) { return runner().gateCheck(w, g); }
    int32_t run(const WorkItem &w) {
        sink.begin(w.stage == 99 ? 6 : w.stage);
        return runner().run(w);
    }
    // xe_pci_probe as the service sees it: xe_ggtt_init_early sets bsxe_xe_device(), G2 runs the stage-2 check
    // and parks; the next request resumes (stage 3), G3 runs the stage-3 check and parks; resume (stage 4), the
    // rest of the probe, return. `stopAt`: 2 or 3 = an abort (99) arrives while parked there; 0 = no abort.
    // `failIn`: 2 = probe fails before G2, 3 = between G2 and G3, 4 = after G3.
    void scriptProbe(int stopAt = 0, int failIn = 0, int32_t *g2 = nullptr, int32_t *g3 = nullptr) {
        host.probe = [this, stopAt, failIn, g2, g3]() {
            if (failIn == 2) return false;
            xe.live = true;
            xe.mediaUp = false;
            host.vectors = 0;
            const int32_t rc2 = gate(item(Work::ProbeStart, 2), 2);
            if (g2) *g2 = rc2;
            if (stopAt == 2 || rc2 != 0) {
                host.current = item(Work::AbortAtGate, 6);
                sink.begin(6);
                xe.live = false;
                return false;
            }
            host.current = item(Work::ResumeGate2, 3);
            sink.begin(3);
            if (failIn == 3) { xe.live = false; return false; }
            host.vectors = 1;      // xe_irq_install: one MSI vector
            host.delivered += 40;  // CT traffic and the default-LRC jobs
            const int32_t rc3 = gate(item(Work::ResumeGate2, 3), 3);
            if (g3) *g3 = rc3;
            if (stopAt == 3 || rc3 != 0) {
                host.current = item(Work::AbortAtGate, 6);
                sink.begin(6);
                xe.live = false;
                host.vectors = 0;
                return false;
            }
            host.current = item(Work::ResumeGate3, 4);
            sink.begin(4);
            xe.mediaUp = true;  // GT1's xe_gt_init, after G3
            if (failIn == 4) { xe.live = false; host.vectors = 0; return false; }
            return true;
        };
        host.current = item(Work::ProbeStart, 2);
    }
};

void scenario(const std::string &, Fixture &f, std::initializer_list<int>) {
    CHECK_EQ(f.sink.dropped, 0u);  // every pair fits a v1 line (no fixed-key collision, no overflow)
    f.sink.out.clear();
}

// ---- scenarios ----------------------------------------------------------------------------------------------------

void testFullPass() {
    Fixture f;
    int32_t g2 = 99, g3 = 99;
    f.scriptProbe(0, 0, &g2, &g3);
    const int32_t rc4 = f.run(item(Work::ProbeStart, 2));
    CHECK_EQ(g2, 0);
    CHECK_EQ(g3, 0);
    CHECK_EQ(rc4, 0);
    CHECK(f.session.attached && f.session.reachedG3 && f.session.stage3Began);
    CHECK(f.xe.holding);  // the hold is taken in the stage-4 tail, after probe returned
    CHECK_EQ(f.sink.get(2, "irqs-at-g2"), std::string("3"));
    CHECK_EQ(f.sink.get(3, "guc-version"), std::string("70.72.1"));
    CHECK_EQ(f.sink.get(3, "irqs"), std::string("43"));
    CHECK_EQ(f.sink.get(4, "engines"), std::string("rcs0:0:0:0/bcs0:1:0:0/ccs0:4:0:0/vcs0:2:0:1/vcs1:2:1:1/vecs0:3:0:1"));
    CHECK_EQ(f.sink.get(4, "clear-nonzero"), std::string("0"));
    CHECK_EQ(f.sink.get(4, "tlb-gt"), std::string("0"));
    CHECK_EQ(f.sink.get(4, "tlb-media"), std::string("0"));

    f.host.current = item(Work::Stage5, 5);
    CHECK_EQ(f.run(item(Work::Stage5, 5)), 0);
    // Independent oracle: the issue's literal values for each uabi engine (class << 8 | instance), in the A55
    // submission order: every other engine first, the render engine (rcs0) last.
    const uint32_t want[] = {0xB5E00100u, 0xB5E00400u, 0xB5E00200u, 0xB5E00201u, 0xB5E00300u, 0xB5E00000u};
    CHECK_EQ(f.xe.storedValues.size(), 12u);
    for (unsigned i = 0; i < 6; ++i) {
        CHECK_EQ(f.xe.storedValues[2 * i], want[i]);      // WC first
        CHECK_EQ(f.xe.storedValues[2 * i + 1], want[i]);  // then WB
    }
    CHECK_EQ(f.sink.get(5, "rcs0-wc"), std::to_string(0xB5E00000u));
    CHECK_EQ(f.sink.get(5, "vcs1-wb"), std::to_string(0xB5E00201u));
    CHECK_EQ(f.sink.get(5, "stores-ok"), std::string("12"));
    CHECK(!f.sink.has(5, "rcs0-wc-err"));
    CHECK_EQ(f.sink.get(5, "store-timeouts"), std::string("0"));
    CHECK(!f.sink.has(5, "wedged"));  // no timeout: no late wait
    CHECK_EQ(f.xe.lateWaits, 0u);

    f.host.current = item(Work::Rc6, kStageR);
    CHECK_EQ(f.run(item(Work::Rc6, kStageR)), 0);
    CHECK_EQ(f.sink.get(kStageR, "ping-engine"), std::string("bcs0"));
    CHECK_EQ(f.host.sleptMs, 64000u);  // glue-plan section 6.3 (X13R3-s56 F1): 8 pings, every 8 s
    CHECK_EQ(f.sink.get(kStageR, "pings-ok"), std::string("8"));
    CHECK_EQ(f.sink.get(kStageR, "rc6-advanced"), std::string("1"));
    CHECK(f.xe.holding && !f.xe.c6On);  // hold retaken, C6 off again

    f.host.current = item(Work::Handback, 6);
    f.host.sleptMs = 0;
    CHECK_EQ(f.run(item(Work::Handback, 6)), 0);
    CHECK_EQ(f.host.sleptMs, 500u);
    CHECK(f.host.lastOpt.xeTouchedGgtt);
    CHECK_EQ(f.host.detaches, 1u);
    CHECK_EQ(f.host.releases, 1u);
    CHECK(!f.xe.holding);
    CHECK_EQ(f.sink.get(6, "irq-stopped"), std::string("1"));
    CHECK_EQ(f.sink.get(6, "jobs-drained"), std::string("0"));
    CHECK_EQ(f.sink.get(6, "drained-errs"), std::string("none"));
    CHECK_EQ(f.sink.get(6, "wedged"), std::string("0"));
    CHECK_EQ(f.sink.recordErrors, 0u);
    CHECK_EQ(f.sink.dropped, 0u);
    for (int s : {2, 3, 4, 5, kStageR, 6}) CHECK(f.sink.records[s].valueCount <= kRecordValues - 4);
    // glue-plan section 7.3 order: drain, hold off, detach, probe handback, MSI quiet, release.
    std::string order;
    for (auto &c : trace)
        if (c == "xe.drain" || c == "xe.hold0" || c == "shim.detach" || c == "probe.handback(touched)" ||
            c == "probe.release")
            order += c + ",";
    CHECK_EQ(order.substr(order.rfind("xe.drain")),
             std::string("xe.drain,xe.hold0,shim.detach,probe.handback(touched),probe.release,"));
    scenario("full-pass", f, {2, 3, 4, 5, kStageR, 6});
}

void testScanFullAndProbeFail() {
    Fixture f;
    f.host.scanFull = true;
    f.host.rc2a = kRcOwner;
    f.scriptProbe();
    CHECK_EQ(f.run(item(Work::ProbeStart, 2)), kRcOwner);
    CHECK_EQ(trace.size(), 1u);
    CHECK_EQ(trace[0], std::string("probe.2a(full)"));
    scenario("probe-2a-fails", f, {2});
}

// The probe came back after the stage-2 watchdog quarantined the session: xe is not attached, nothing is
// released (the quarantine keeps what the probe holds), and the late rc is the watchdog's.
void testProbeAfterWatchdog() {
    Fixture f;
    f.scriptProbe();
    f.host.overrun = true;
    CHECK_EQ(f.run(item(Work::ProbeStart, 2)), kRcWatchdog);
    CHECK_EQ(trace.size(), 1u);
    CHECK_EQ(trace[0], std::string("probe.2a"));
    CHECK(!f.session.attached);
    CHECK(f.host.active);
    CHECK_EQ(f.host.releases, 0u);
    CHECK_EQ(f.host.detaches, 0u);
    scenario("probe-after-watchdog", f, {2});
}

// xe_pci_probe returned after the stage-4 watchdog fired (GT1 init after G3 overran): the tail starts nothing
// (no forcewake hold, no clear, no TLB invalidation) and nothing is released; the late rc is the watchdog's.
// The same holds when the watchdog fires during the tail: the steps after it are skipped.
void testStage4AfterWatchdog() {
    {
        Fixture f;
        f.scriptProbe();
        auto inner = f.host.probe;
        f.host.probe = [&f, inner]() { const bool r = inner(); f.host.overrun = true; return r; };
        CHECK_EQ(f.run(item(Work::ProbeStart, 2)), kRcWatchdog);
        CHECK(f.session.attached);
        CHECK_EQ(f.xe.holds, 0u);
        CHECK(!f.xe.holding);
        for (auto &s : trace) CHECK(s.rfind("xe.hold", 0) != 0 && s != "xe.clear" && s.rfind("xe.tlb", 0) != 0);
        CHECK_EQ(f.host.releases, 0u);
        CHECK_EQ(f.host.detaches, 0u);
        CHECK(f.sink.logged("what=stage4-tail-skipped reason=watchdog at=before-tail"));
        scenario("stage4-after-watchdog", f, {4});
    }
    {
        Fixture f;
        f.scriptProbe();
        f.xe.onClear = [&f]() { f.host.overrun = true; };  // the watchdog fires while the clear waits
        CHECK_EQ(f.run(item(Work::ProbeStart, 2)), kRcWatchdog);
        for (auto &s : trace) CHECK(s.rfind("xe.tlb", 0) != 0);
        CHECK(f.xe.holding);  // kept, like every quarantine
        CHECK(f.sink.logged("at=tlb-ggtt"));
        scenario("stage4-watchdog-mid-tail", f, {4});
    }
}

// #112 K1: the HuC keys describe the media GT after its xe_gt_init, which runs after G3 (scriptProbe: the gate
// order of xe_pci_probe). BigSurfXe-173 read them at G3 and reported LOADABLE (7) whatever followed.
void testHuc() {
    struct Case {
        const char *name;
        int status;
        unsigned major, minor, patch, loadInfo;
        const char *ver, *loadInfoKey, *query, *line;
    };
    const Case cases[] = {
        {"running", 10, 9, 4, 13, 0x500001, "9.4.13", "5242881", "0",
         "what=huc gt=1 status=10 version=9.4.13 load-info=0x500001 query=0"},
        // the GuC refused, or no HUC_LOAD_SUCCESSFUL after the wait (xe_huc.c: LOAD_FAIL): reported, never a failure
        {"load-fail", 9, 9, 4, 13, 0x500000, "9.4.13", "5242880", "-19",
         "what=huc gt=1 status=9 version=9.4.13 load-info=0x500000 query=-19"},
        // switch off, or the blob missing from the kext: HuC disabled (xe_uc_fw.c:693-697)
        {"disabled", 1, 0, 0, 0, 0x500000, "0.0.0", "5242880", "-19",
         "what=huc gt=1 status=1 version=0.0.0 load-info=0x500000 query=-19"},
    };
    for (const Case &c : cases) {
        Fixture f;
        bsxe_sx_uc &m = f.xe.ucs[1];
        m.huc_status = c.status;
        m.huc_major = c.major;
        m.huc_minor = c.minor;
        m.huc_patch = c.patch;
        m.huc_load_info = c.loadInfo;
        int32_t g3 = 99;
        f.scriptProbe(0, 0, nullptr, &g3);
        CHECK_EQ(f.run(item(Work::ProbeStart, 2)), 0);
        CHECK_EQ(g3, 0);
        CHECK(!f.sink.has(3, "huc-media-status"));
        CHECK_EQ(f.sink.get(4, "huc-media-status"), std::to_string(c.status));
        CHECK_EQ(f.sink.get(4, "huc-version"), std::string(c.ver));
        CHECK_EQ(f.sink.get(4, "huc-load-info"), std::string(c.loadInfoKey));
        CHECK_EQ(f.sink.get(4, "huc-query"), std::string(c.query));
        CHECK(f.sink.logged(c.line));
        CHECK(!f.sink.logged("what=huc gt=1 status=7"));
        scenario(std::string("huc-") + c.name, f, {2, 3, 4});
    }
    {
        // the HuC DMA never finishes: xe_uc_init_hw fails GT1's xe_gt_init after G3 (xe_uc.c:189-191), the probe
        // fails and nothing reports HuC
        Fixture f;
        f.scriptProbe(0, 4);
        CHECK_EQ(f.run(item(Work::ProbeStart, 2)), kRcXeProbe);
        CHECK(!f.sink.has(3, "huc-media-status") && !f.sink.has(4, "huc-media-status"));
        scenario("huc-dma-stuck", f, {2, 3, 4});
    }
}

void testXeProbeFails() {
    for (int failIn : {2, 3, 4}) {
        Fixture f;
        f.scriptProbe(0, failIn);
        CHECK_EQ(f.run(item(Work::ProbeStart, 2)), kRcXeProbe);
        CHECK_EQ(f.sink.get(failIn, "xe-probe-failed"), std::to_string(failIn));
        CHECK(!f.session.attached);
        CHECK(!f.xe.holding);
        CHECK_EQ(f.session.stage3Began, failIn >= 3);
        // then 99: Work::AbortRelease hands back what the probe holds; no detach (nothing attached)
        f.host.current = item(Work::AbortRelease, 6);
        CHECK_EQ(f.run(item(Work::AbortRelease, 6)), 0);
        CHECK_EQ(f.host.detaches, 0u);
        CHECK_EQ(f.host.releases, 1u);
        CHECK_EQ(f.host.lastOpt.xeTouchedGgtt, failIn >= 3);
        scenario("xe-probe-fails-in-" + std::to_string(failIn), f, {failIn, 6});
    }
}

// A53 (hardware b7): E-PAT-1 checks only that the stage-2a baseline is not stale before xe_pat_init and that the
// register reads back as xe's table afterwards. Oracles: the b7 values (firmware PAT 0 at index 0, xe2 table 0xc).
void testPatPolicy() {
    CHECK_EQ(bsxe_pat_decide(0x0, 0x0, 0xc, 0), 1);   // pre-write, LNL observed: baseline fresh, xe reprograms
    CHECK_EQ(bsxe_pat_decide(0x0, 0x3c, 0xc, 0), 0);  // pre-write: register moved since stage 2a (stale)
    CHECK_EQ(bsxe_pat_decide(0xc, 0x0, 0xc, 0), 0);   // pre-write: stale even when fw equals the table
    CHECK_EQ(bsxe_pat_decide(0x0, 0xc, 0xc, 1), 1);   // post-write: reads back xe's value
    CHECK_EQ(bsxe_pat_decide(0x0, 0x0, 0xc, 1), 0);   // post-write: still the firmware value, write lost
    CHECK_EQ(bsxe_pat_decide(0x3c, 0x3c, 0x3c, 1), 1);
    {
        // A precheck or verify failed inside xe_gt_init_hwconfig (between G2 and G3): the PAT rc, not -1023.
        Fixture f;
        f.scriptProbe(0, 3);
        f.xe.patFailed = 1;
        CHECK_EQ(f.run(item(Work::ProbeStart, 2)), kRcPatMismatch);
        CHECK_EQ(f.sink.get(3, "xe-probe-failed"), std::string("3"));
        CHECK(f.sink.logged("pat-failures=1"));
        scenario("xe-probe-fails-pat", f, {3});
    }
    {
        // LNL observed: stage 2a finds the firmware PAT at reset (pat-xe-match=0); xe programs its table and the
        // G3 readback matches it, so stage 3 passes.
        Fixture f;
        f.host.patXeMatch = 0;
        int32_t g2 = -1, g3 = -1;
        f.scriptProbe(0, 0, &g2, &g3);
        CHECK_EQ(f.run(item(Work::ProbeStart, 2)), 0);
        CHECK_EQ(g2, 0);
        CHECK_EQ(g3, 0);
        CHECK_EQ(f.sink.get(2, "pat-xe-match"), std::string("0"));
        CHECK_EQ(f.sink.get(3, "pat-gt-mismatches"), std::string("0"));
        CHECK_EQ(f.sink.get(3, "pat-media-mismatches"), std::string("0"));
        scenario("lnl-pat-reset-stage3-pass", f, {2, 3});
    }
}

void testGate2() {
    {
        Fixture f;
        CHECK_EQ(f.gate(item(Work::ProbeStart, 2), 2), kRcProbeXeInfo);  // no xe device
        CHECK_EQ(f.sink.get(2, "xe-present"), std::string("0"));
        scenario("gate2-no-xe", f, {2});
    }
    {
        Fixture f;
        f.xe.live = true;
        f.host.rcGate2 = kRcProbeXeInfo;
        f.host.counters = false;
        CHECK_EQ(f.gate(item(Work::ProbeStart, 2), 2), kRcProbeXeInfo);
        CHECK_EQ(f.sink.get(2, "irqs-at-g2"), std::string("-1"));
        CHECK(!f.session.irqBaseline);
        scenario("gate2-probe-check-fails", f, {2});
    }
    {
        Fixture f;  // a gate outside its stage: the core's protocol failure, nothing checked here
        f.xe.live = true;
        CHECK_EQ(f.gate(item(Work::ResumeGate2, 3), 2), 0);
        CHECK_EQ(f.gate(item(Work::ProbeStart, 2), 3), 0);
        CHECK(trace.empty());
        CHECK(f.sink.logged("what=gate-check-skipped gate=2 item-stage=3"));
        scenario("gate-outside-stage", f, {});
    }
}

// G3 with one fault each; returns the rc.
int32_t gate3With(const std::string &name, const std::function<void(Fixture &)> &fault, Fixture &f) {
    f.xe.live = true;
    f.sink.begin(2);
    CHECK_EQ(f.gate(item(Work::ProbeStart, 2), 2), 0);
    f.sink.begin(3);
    f.host.vectors = 1;
    f.host.delivered += 40;
    fault(f);
    const int32_t rc = f.gate(item(Work::ResumeGate2, 3), 3);
    scenario("gate3-" + name, f, {3});
    return rc;
}

void testGate3() {
    {
        Fixture f;
        CHECK_EQ(gate3With("pass", [](Fixture &) {}, f), 0);
        CHECK_EQ(f.sink.get(3, "pat-gt-entries"), std::string("32"));
        CHECK_EQ(f.sink.get(3, "pat-media-mismatches"), std::string("0"));
        CHECK_EQ(f.sink.get(3, "irq-vectors"), std::string("1"));
    }
    {
        Fixture f;
        CHECK_EQ(gate3With("guc-not-running", [](Fixture &x) { x.xe.ucs[0].guc_status = 8; }, f), kRcGucNotRunning);
    }
    {
        Fixture f;
        CHECK_EQ(gate3With("ct-off", [](Fixture &x) { x.xe.ucs[0].ct = 0; }, f), kRcGucNotRunning);
    }
    {
        Fixture f;
        CHECK_EQ(gate3With("wedged", [](Fixture &x) { x.xe.ucs[0].wedged = 1; x.xe.ucs[0].submission = 0; }, f),
                 kRcWedged);
    }
    {
        Fixture f;
        CHECK_EQ(gate3With("no-msi-delivered", [](Fixture &x) { x.host.delivered -= 40; }, f), kRcNoMsi);
    }
    {
        Fixture f;
        CHECK_EQ(gate3With("no-msi-vector", [](Fixture &x) { x.host.vectors = 0; }, f), kRcNoMsi);
    }
    {
        Fixture f;
        CHECK_EQ(gate3With("no-irq-counters", [](Fixture &x) { x.host.counters = false; }, f), kRcNoMsi);
        CHECK_EQ(f.sink.get(3, "irqs"), std::string("-1"));
    }
    {
        Fixture f;
        CHECK_EQ(gate3With("pat-mismatch-media",
                           [](Fixture &x) { x.xe.pats[1] = bsxe_sx_pat{32, 2, 3, 0x0c, 0x3c}; }, f),
                 kRcPatMismatch);
        CHECK_EQ(f.sink.get(3, "pat-media-first-bad"), std::string("3"));
        CHECK_EQ(f.sink.get(3, "pat-media-got"), std::string("12"));
        CHECK_EQ(f.sink.get(3, "pat-media-want"), std::string("60"));
    }
    {
        Fixture f;
        CHECK_EQ(gate3With("pat-unreadable", [](Fixture &x) { x.xe.patErr[0] = -5; }, f), kRcPatMismatch);
        CHECK_EQ(f.sink.get(3, "pat-gt-err"), std::string("-5"));
    }
    {
        Fixture f;  // every check fails: the scanout rc wins (desktop damage first)
        CHECK_EQ(gate3With("scanout-wins",
                           [](Fixture &x) {
                               x.host.rcScanout[3] = kRcPteHash;
                               x.xe.ucs[0].wedged = 1;
                               x.xe.ucs[0].guc_status = 8;
                               x.host.vectors = 0;
                               x.xe.pats[0].mismatches = 1;
                           },
                           f),
                 kRcPteHash);
    }
    {
        Fixture f;
        CHECK_EQ(gate3With("no-xe", [](Fixture &x) { x.xe.live = false; }, f), kRcGucNotRunning);
    }
}

void testAbortAtGates() {
    for (int at : {2, 3}) {
        Fixture f;
        f.scriptProbe(at);
        f.host.current = item(Work::ProbeStart, 2);
        CHECK_EQ(f.run(item(Work::ProbeStart, 2)), 0);
        // the handback ran inside stageRun(ProbeStart) as the stage-6 result
        CHECK_EQ(f.host.handbacks, 1u);
        CHECK_EQ(f.host.releases, 1u);
        CHECK_EQ(f.host.detaches, 0u);  // xe unwound inside the attach; nothing is attached
        CHECK_EQ(f.host.lastOpt.xeTouchedGgtt, at == 3);
        CHECK_EQ(f.sink.get(6, "detached"), std::string("0"));
        scenario("abort-at-g" + std::to_string(at), f, {6});
    }
    {
        Fixture f;  // a failed G2 check parks; 99 unwinds (the script models it as an abort at the gate)
        int32_t g2 = 0;
        f.xe.live = true;
        f.host.rcGate2 = kRcPlaneRegs;
        f.scriptProbe(0, 0, &g2);
        CHECK_EQ(f.run(item(Work::ProbeStart, 2)), 0);
        CHECK_EQ(g2, kRcPlaneRegs);
        CHECK(!f.host.lastOpt.xeTouchedGgtt);
        scenario("gate2-fails-then-abort", f, {2, 6});
    }
    {
        Fixture f;  // the session ended at the gate (sleep release): nothing touched after the attach
        f.host.probe = [&f]() {
            f.xe.live = true;
            f.gate(item(Work::ProbeStart, 2), 2);
            f.host.current = WorkItem{};
            f.xe.live = false;
            return false;
        };
        f.host.current = item(Work::ProbeStart, 2);
        CHECK_EQ(f.run(item(Work::ProbeStart, 2)), 0);
        CHECK_EQ(f.host.handbacks, 0u);
        CHECK_EQ(f.host.releases, 0u);
        CHECK(f.host.active);  // a later 99 (Work::AbortRelease) hands it back
        scenario("session-ended-at-gate", f, {2});
    }
}

// Stage 4 with a fault after a clean G2/G3.
int32_t stage4With(const std::string &name, const std::function<void(Fixture &)> &fault, Fixture &f) {
    f.scriptProbe();
    fault(f);
    const int32_t rc = f.run(item(Work::ProbeStart, 2));
    scenario("stage4-" + name, f, {4});
    return rc;
}

void testStage4() {
    {
        Fixture f;
        CHECK_EQ(stage4With("clear-timeout", [](Fixture &x) { x.xe.clearTimeout = true; }, f), kRcFenceTimeout);
        // stage 6 then finds the parked clear still pending after 2 s more: keep everything, fail -1016
        f.host.current = item(Work::AbortRelease, 6);
        CHECK_EQ(f.run(item(Work::AbortRelease, 6)), kRcHandbackLive);
        CHECK_EQ(f.host.detaches, 0u);
        CHECK_EQ(f.host.releases, 0u);
        CHECK_EQ(f.host.handbacks, 0u);
        CHECK_EQ(f.sink.get(6, "jobs-pending"), std::string("1"));
        CHECK(f.xe.holding);  // untouched: like a quarantine
        scenario("stage6-gpu-busy", f, {6});
    }
    {
        Fixture f;
        CHECK_EQ(stage4With("clear-timeout-then-drains", [](Fixture &x) { x.xe.clearTimeout = true; }, f),
                 kRcFenceTimeout);
        f.xe.drainClears = true;
        f.host.current = item(Work::AbortRelease, 6);
        CHECK_EQ(f.run(item(Work::AbortRelease, 6)), 0);
        CHECK_EQ(f.host.detaches, 1u);
        scenario("stage6-after-drain", f, {6});
    }
    {
        Fixture f;
        CHECK_EQ(stage4With("clear-not-zero", [](Fixture &x) { x.xe.clearResult.nonzero = 7; x.xe.clearResult.first_nonzero = 0x1000; }, f),
                 kRcReadback);
        CHECK_EQ(f.sink.get(4, "clear-nonzero"), std::string("7"));
    }
    {
        Fixture f;
        CHECK_EQ(stage4With("clear-job-error", [](Fixture &x) { x.xe.clearResult.fence_err = -62; }, f), kRcJobError);
    }
    {
        Fixture f;
        CHECK_EQ(stage4With("clear-call-fails", [](Fixture &x) { x.xe.clearErr = -12; }, f), -kEIO);
        CHECK_EQ(f.sink.get(4, "clear-err"), std::string("-12"));
    }
    {
        // Hardware b8 (A54): the clear BO's create failed in xe_bo_vmap (-EINVAL, a non-contiguous BO) before any
        // job: no time, no fence. Stage 4 records it, still runs both TLB invalidations and the scanout check.
        Fixture f;
        CHECK_EQ(stage4With("clear-bo-einval", [](Fixture &x) { x.xe.clearErr = -22; x.xe.clearResult.ns = 0; }, f),
                 -kEIO);
        CHECK_EQ(f.sink.get(4, "clear-err"), std::string("-22"));
        CHECK_EQ(f.sink.get(4, "clear-ns"), std::string("0"));
        CHECK_EQ(f.sink.get(4, "tlb-gt"), std::string("0"));
        CHECK_EQ(f.sink.get(4, "tlb-media"), std::string("0"));
        CHECK_EQ(f.sink.get(4, "scanout"), std::string("ok"));
        bool tlb = false, scan = false;
        for (const std::string &s : trace) tlb |= s == "xe.tlb1", scan |= s == "probe.scanout4";
        CHECK(tlb && scan);
    }
    {
        Fixture f;
        CHECK_EQ(stage4With("tlb-media-fails", [](Fixture &x) { x.xe.tlbErr[1] = -60; }, f), kRcTlbInval);
        CHECK_EQ(f.sink.get(4, "tlb-media"), std::string("-60"));
    }
    {
        Fixture f;
        CHECK_EQ(stage4With("hold-fails", [](Fixture &x) { x.xe.holdErr = -5; }, f), -kEIO);
        CHECK_EQ(f.sink.get(4, "forcewake-hold"), std::string("0"));
    }
    {
        Fixture f;
        CHECK_EQ(stage4With("no-engines", [](Fixture &x) { x.xe.engineList.clear(); }, f), kRcXeProbe);
        CHECK_EQ(f.sink.get(4, "engines"), std::string("none"));
    }
    {
        Fixture f;  // AUDIT-OV F-22: the stage rc stays -EIO, the v1 line carries xe's own errno
        f.scriptProbe();
        f.xe.enginesErr = -16;
        CHECK_EQ(f.run(item(Work::ProbeStart, 2)), -kEIO);
        CHECK(f.sink.logged("ev=step rc=-5 what=engines-err err=-16"));
        scenario("stage4-engines-fail", f, {4});
    }
    {
        Fixture f;
        CHECK_EQ(stage4With("scanout-wins", [](Fixture &x) { x.host.rcScanout[4] = kRcFrameStopped; x.xe.tlbErr[0] = -5; }, f),
                 kRcFrameStopped);
    }
}

void testStage5() {
    {
        Fixture f;
        f.scriptProbe();
        CHECK_EQ(f.run(item(Work::ProbeStart, 2)), 0);
        f.xe.storeScript["vecs0-wc"].wrongValue = true;
        f.xe.storeScript["bcs0-wb"].timeout = true;
        f.xe.storeScript["ccs0-wc"].fenceErr = -125;
        f.host.current = item(Work::Stage5, 5);
        // first failure in submission order (bcs0 wc/wb, ccs0 ..., rcs0 last): the bcs0 WB timeout
        CHECK_EQ(f.run(item(Work::Stage5, 5)), kRcFenceTimeout);
        CHECK_EQ(f.sink.get(5, "bcs0-wb-err"), std::to_string(kRcFenceTimeout));
        CHECK_EQ(f.sink.get(5, "ccs0-wc-err"), std::string("-125"));
        CHECK_EQ(f.sink.get(5, "vecs0-wc"), std::string("0"));
        CHECK_EQ(f.sink.get(5, "vecs0-wc-err"), std::to_string(kRcReadback));
        CHECK_EQ(f.sink.get(5, "stores-ok"), std::string("9"));
        CHECK_EQ(f.sink.get(5, "bcs0-wb-late-ms"), std::string("-1"));  // still pending after the late wait
        CHECK_EQ(f.xe.storeCount["rcs0-wc"], 1u);  // a copy-engine timeout is not retried
        CHECK_EQ(f.sink.recordErrors, 0u);
        scenario("stage5-faults", f, {5});
    }
    {
        Fixture f;  // stage 5 without a device (never queued after a failed stage 4; defensive)
        CHECK_EQ(f.run(item(Work::Stage5, 5)), -kEIO);
        scenario("stage5-no-device", f, {5});
    }
}

// A55 (hardware b9): rcs0 runs last; its timeout is snapshotted, the parked fences get one late wait and rcs0 one
// retry on a fresh queue. The stage result stays the first failure.
void testStage5Diag() {
    {
        Fixture f;
        f.scriptProbe();
        CHECK_EQ(f.run(item(Work::ProbeStart, 2)), 0);
        f.xe.storeCalls["rcs0-wc"] = {StoreScript{true}, StoreScript{}};
        f.xe.lateScript[0] = bsxe_sx_late{1, 15012, -62};  // banned by xe's TDR, -ETIME
        f.xe.onStore = [&f]() { f.host.delivered += 2; };
        trace.clear();
        f.host.current = item(Work::Stage5, 5);
        CHECK_EQ(f.run(item(Work::Stage5, 5)), kRcFenceTimeout);
        std::vector<std::string> stores;
        for (auto &c : trace)
            if (c.rfind("xe.store:", 0) == 0 || c == "xe.late-wait" || c == "probe.scanout5") stores.push_back(c);
        CHECK(stores == (std::vector<std::string>{
                            "xe.store:bcs0-wc", "xe.store:bcs0-wb", "xe.store:ccs0-wc", "xe.store:ccs0-wb",
                            "xe.store:vcs0-wc", "xe.store:vcs0-wb", "xe.store:vcs1-wc", "xe.store:vcs1-wb",
                            "xe.store:vecs0-wc", "xe.store:vecs0-wb", "xe.store:rcs0-wc", "xe.late-wait",
                            "xe.store:rcs0-wc", "probe.scanout5"}));
        CHECK_EQ(f.sink.get(5, "rcs0-wc-err"), std::to_string(kRcFenceTimeout));
        CHECK_EQ(f.sink.get(5, "rcs0-wc-seqno-want"), std::to_string(0xffffff82u));
        CHECK_EQ(f.sink.get(5, "rcs0-wc-seqno-start"), std::to_string(0xffffff81u));
        CHECK_EQ(f.sink.get(5, "rcs0-wc-irq-delta"), std::string("2"));
        CHECK_EQ(f.sink.get(5, "rcs0-wc-regs"),
                 std::string("head:0x18/tail:0x60/start:0xfef3000/ctl:0x3001/acthd:0xfef3018/ipehr:0x18800101/"
                             "eir:0x0/esr:0x0/mi-mode:0x200/bbaddr:0x0/execlist-lo:0x1/guc-status:0x8002f0ec"));
        CHECK_EQ(f.sink.get(5, "rcs0-wc-late-ms"), std::string("15012"));
        CHECK_EQ(f.sink.get(5, "rcs0-wc-late-err"), std::string("-62"));
        CHECK_EQ(f.sink.get(5, "wedged"), std::string("0"));
        CHECK_EQ(f.sink.get(5, "late-pending"), std::string("0"));
        CHECK_EQ(f.sink.get(5, "rcs0-retry-wc"), std::to_string(0xB5E00000u));
        CHECK(!f.sink.has(5, "rcs0-retry-wc-err"));
        CHECK_EQ(f.sink.get(5, "store-timeouts"), std::string("1"));
        CHECK_EQ(f.sink.get(5, "stores-ok"), std::string("10"));  // the retry is not counted as a stage store
        CHECK(!f.sink.has(5, "stores-stopped"));
        CHECK(f.sink.logged("what=store-diag engine=rcs0 mode=wc got=0x0 seqno-want=0xffffff82"));
        CHECK(f.sink.logged("what=store-diag-regs engine=rcs0 mode=wc fw=1 head=0x18 tail=0x60"));
        CHECK(f.sink.logged("what=store-late engine=rcs0 mode=wc slot=0 signalled=1 late-ms=15012 late-err=-62 wedged=0"));
        CHECK(f.sink.logged("what=store engine=rcs0 mode=retry-wc want=0xb5e00000 got=0xb5e00000"));
        CHECK_EQ(f.sink.recordErrors, 0u);
        scenario("stage5-rcs0-timeout-retry-passes", f, {5});
    }
    {
        Fixture f;
        f.scriptProbe();
        CHECK_EQ(f.run(item(Work::ProbeStart, 2)), 0);
        f.xe.storeCalls["rcs0-wc"] = {StoreScript{true}, StoreScript{true}};
        trace.clear();
        f.host.current = item(Work::Stage5, 5);
        CHECK_EQ(f.run(item(Work::Stage5, 5)), kRcFenceTimeout);
        CHECK_EQ(f.xe.storeCount["rcs0-wc"], 2u);  // the first store and one retry, nothing after the second timeout
        CHECK_EQ(f.xe.storeCount["rcs0-wb"], 0u);
        CHECK_EQ(f.xe.lateWaits, 1u);
        CHECK_EQ(f.sink.get(5, "store-timeouts"), std::string("2"));
        CHECK_EQ(f.sink.get(5, "engines-tested"), std::string("6"));
        CHECK(!f.sink.has(5, "stores-stopped"));
        CHECK_EQ(f.sink.get(5, "rcs0-wc-late-ms"), std::string("-1"));
        CHECK_EQ(f.sink.get(5, "late-pending"), std::string("1"));
        CHECK_EQ(f.sink.get(5, "rcs0-retry-wc-err"), std::to_string(kRcFenceTimeout));
        CHECK_EQ(f.sink.get(5, "rcs0-retry-wc-seqno-want"), std::to_string(0xffffff83u));
        CHECK(f.sink.has(5, "rcs0-retry-wc-regs"));
        CHECK(f.sink.has(5, "scanout"));  // the stage ends cleanly: scanout check, records, no watchdog
        CHECK(f.sink.records[5].valueCount <= kRecordValues - 4);
        CHECK(f.sink.records[5].poolUsed <= kRecordPool - 128);
        CHECK_EQ(f.sink.recordErrors, 0u);
        scenario("stage5-rcs0-timeout-retry-times-out", f, {5});
        // Stage 6 then finds both rcs0 jobs still parked after 2 s more: refuse, keep everything.
        f.host.current = item(Work::Handback, 6);
        CHECK_EQ(f.run(item(Work::Handback, 6)), kRcHandbackLive);
        CHECK_EQ(f.sink.get(6, "jobs-pending"), std::string("2"));
        CHECK(f.sink.logged("what=gpu-busy why=jobs-pending jobs-pending=2 wedged=0"));
        CHECK_EQ(f.host.detaches, 0u);
        scenario("stage6-after-rcs0-timeouts", f, {6});
    }
    {
        Fixture f;  // the late wait finds xe wedged: recorded, the retry still runs (evidence only)
        f.scriptProbe();
        CHECK_EQ(f.run(item(Work::ProbeStart, 2)), 0);
        f.xe.storeCalls["rcs0-wc"] = {StoreScript{true}, StoreScript{}};
        f.xe.lateScript[0] = bsxe_sx_late{1, 5004, -125};
        f.xe.lateWedged = 1;
        CHECK_EQ(f.run(item(Work::Stage5, 5)), kRcFenceTimeout);
        CHECK_EQ(f.sink.get(5, "wedged"), std::string("1"));
        CHECK(f.sink.logged("what=store-late engine=rcs0 mode=wc slot=0 signalled=1 late-ms=5004 late-err=-125 wedged=1"));
        CHECK_EQ(f.xe.storeCount["rcs0-wc"], 2u);
    }
    // Budget: stores at their full deadline on every engine, the late wait and the retry fit the stage-5 watchdog.
    CHECK_EQ(kLateWaitMs, 16000u);
    CHECK_EQ(kFenceDeadlineMs, 2000u);  // never at or above xe's 5 s job timeout
    CHECK_EQ(kStage5WorstMs, 2u * 6u * 2000u + 16000u + 2000u);
    CHECK(kStage5WorstMs < watchdogDefaultSeconds(5) * 1000u);
    CHECK_EQ(watchdogDefaultSeconds(5), 60u);
    {
        Fixture f;  // the host fake's engine list is the budget's engine count
        CHECK(f.xe.engineList.size() <= kStage5BudgetEngines);
    }
}

// #102 C-2: the whole-table PAT check of G3 also closes stages 4, 5, R and U; a table rewritten after stage 3 (a GT
// reset re-runs xe_pat_init) fails the stage with -1018.
void testPatHold() {
    Fixture f;
    f.scriptProbe();
    CHECK_EQ(f.run(item(Work::ProbeStart, 2)), 0);
    CHECK_EQ(f.sink.get(4, "pat-gt-mismatches"), std::string("0"));
    CHECK_EQ(f.sink.get(4, "pat-media-entries"), std::string("32"));
    f.xe.pats[1] = bsxe_sx_pat{32, 1, 3, 0x0, 0x3c};
    f.host.current = item(Work::Stage5, 5);
    CHECK_EQ(f.run(item(Work::Stage5, 5)), kRcPatMismatch);
    CHECK_EQ(f.sink.get(5, "stores-ok"), std::string("12"));
    CHECK_EQ(f.sink.get(5, "pat-media-first-bad"), std::string("3"));
    CHECK_EQ(f.sink.get(5, "pat-media-got"), std::string("0"));
    scenario("stage5-pat-changed", f, {4, 5});
}

void testRc6() {
    {
        Fixture f;
        f.scriptProbe();
        CHECK_EQ(f.run(item(Work::ProbeStart, 2)), 0);
        f.xe.rc6Advances = false;
        CHECK_EQ(f.run(item(Work::Rc6, kStageR)), kRcRc6Residency);
        CHECK_EQ(f.sink.get(kStageR, "rc6-advanced"), std::string("0"));
        CHECK(f.xe.holding && !f.xe.c6On);
        scenario("rc6-no-residency", f, {kStageR});
    }
    {
        Fixture f;
        f.scriptProbe();
        CHECK_EQ(f.run(item(Work::ProbeStart, 2)), 0);
        f.xe.storeScript["bcs0-wb"].timeout = true;
        CHECK_EQ(f.run(item(Work::Rc6, kStageR)), kRcFenceTimeout);
        CHECK(f.sink.logged("what=store-diag engine=bcs0 mode=wb"));  // R's timeout gets the snapshot too
        CHECK(!f.sink.has(kStageR, "bcs0-wb-regs"));                   // ... in its lines only
        CHECK_EQ(f.sink.get(kStageR, "pings"), std::string("1"));  // stops pinging a stuck engine
        CHECK(!f.xe.c6On);
        scenario("rc6-ping-timeout", f, {kStageR});
    }
    {
        Fixture f;  // A55: R pings bcs0 only, even with rcs0 broken; the engine is in its lines and record
        f.scriptProbe();
        CHECK_EQ(f.run(item(Work::ProbeStart, 2)), 0);
        f.xe.storeScript["rcs0-wb"].timeout = true;
        f.xe.storeScript["rcs0-wc"].timeout = true;
        trace.clear();
        CHECK_EQ(f.run(item(Work::Rc6, kStageR)), 0);
        for (auto &c : trace)
            if (c.rfind("xe.store:", 0) == 0) CHECK_EQ(c, std::string("xe.store:bcs0-wb"));
        CHECK_EQ(f.xe.storeCount["bcs0-wb"], kRc6Pings);
        CHECK_EQ(f.sink.get(kStageR, "ping-engine"), std::string("bcs0"));
        CHECK(f.sink.logged("what=rc6-ping i=0 engine=bcs0 "));
        CHECK(f.sink.logged("what=rc6-done engine=bcs0 pings-ok=8"));
        scenario("rc6-on-bcs0", f, {kStageR});
    }
    {
        Fixture f;  // no bcs0: R refuses before touching the hold
        f.scriptProbe();
        CHECK_EQ(f.run(item(Work::ProbeStart, 2)), 0);
        f.xe.engineList.erase(f.xe.engineList.begin() + 1);
        trace.clear();
        CHECK_EQ(f.run(item(Work::Rc6, kStageR)), kRcXeProbe);
        CHECK(f.xe.holding);
        CHECK(f.sink.logged("what=rc6 bcs0=missing"));
    }
}

// #109 (PLAN-gpu-power.md 3.3): the hold by level, the S4 power keys, R in observe mode from level 2.
void testGpuPower() {
    for (int level = 0; level <= 3; ++level) {
        Fixture f;
        f.xe.level = level;
        f.xe.fallback[1] = level ? -62 : 0;  // the media GT's QUERY timed out (-ETIME)
        f.scriptProbe();
        trace.clear();
        CHECK_EQ(f.run(item(Work::ProbeStart, 2)), 0);
        const bool held = level < 2;
        CHECK_EQ(f.xe.holding, held);
        CHECK_EQ(f.xe.holds, held ? 1u : 0u);
        CHECK_EQ(f.sink.get(4, "forcewake-hold"), std::string(held ? "1" : "0"));
        CHECK_EQ(f.sink.get(4, "gpu-power"), std::to_string(level));
        CHECK_EQ(f.sink.get(4, "guc-pc-fallback-gt"), std::string("0"));
        CHECK_EQ(f.sink.get(4, "guc-pc-fallback-media"), std::string(level ? "-62" : "0"));
        for (auto &c : trace) CHECK(held || c != "xe.hold1");
    }
    {
        Fixture f;  // level 2: R observes; neither hold nor c6, passes on an advancing counter
        f.xe.level = 2;
        f.xe.gucRc6 = true;
        f.scriptProbe();
        CHECK_EQ(f.run(item(Work::ProbeStart, 2)), 0);
        trace.clear();
        CHECK_EQ(f.run(item(Work::Rc6, kStageR)), 0);
        for (auto &c : trace) CHECK(c != "xe.hold0" && c != "xe.hold1" && c != "xe.c6-on" && c != "xe.c6-off");
        CHECK_EQ(f.xe.storeCount["bcs0-wb"], kRc6Pings);
        CHECK_EQ(f.sink.get(kStageR, "c6-enable"), std::string("-1"));
        CHECK_EQ(f.sink.get(kStageR, "c6-disable"), std::string("-1"));
        CHECK_EQ(f.sink.get(kStageR, "forcewake-hold"), std::string("0"));
        CHECK_EQ(f.sink.get(kStageR, "rc6-advanced"), std::string("1"));
        CHECK(!f.xe.holding && !f.xe.c6On);
    }
    {
        Fixture f;  // level 3, counter still: R fails on residency
        f.xe.level = 3;
        f.xe.gucRc6 = true;
        f.xe.rc6Advances = false;
        f.scriptProbe();
        CHECK_EQ(f.run(item(Work::ProbeStart, 2)), 0);
        trace.clear();
        CHECK_EQ(f.run(item(Work::Rc6, kStageR)), kRcRc6Residency);
        CHECK_EQ(f.sink.get(kStageR, "rc6-advanced"), std::string("0"));
        for (auto &c : trace) CHECK(c != "xe.c6-on" && c != "xe.hold0");
    }
    {
        Fixture f;  // level 1: R as before (release, host C6 on, off, retake)
        f.xe.level = 1;
        f.scriptProbe();
        CHECK_EQ(f.run(item(Work::ProbeStart, 2)), 0);
        trace.clear();
        CHECK_EQ(f.run(item(Work::Rc6, kStageR)), 0);
        CHECK(std::find(trace.begin(), trace.end(), "xe.c6-on") != trace.end());
        CHECK(f.xe.holding && !f.xe.c6On);
        CHECK_EQ(f.sink.get(kStageR, "c6-enable"), std::string("0"));
    }
}

void testHandback() {
    {
        Fixture f;
        f.scriptProbe();
        CHECK_EQ(f.run(item(Work::ProbeStart, 2)), 0);
        f.host.irqPerSleep = 2;  // a source still interrupting after the detach
        f.host.vectors = 1;
        CHECK_EQ(f.run(item(Work::Handback, 6)), kRcHandbackLive);
        CHECK_EQ(f.sink.get(6, "irq-stopped"), std::string("0"));
        CHECK_EQ(f.host.releases, 1u);  // GFX0 is closed anyway
        scenario("handback-irq-live", f, {6});
    }
    {
        Fixture f;
        f.scriptProbe();
        CHECK_EQ(f.run(item(Work::ProbeStart, 2)), 0);
        f.host.counters = false;
        CHECK_EQ(f.run(item(Work::Handback, 6)), kRcHandbackLive);
        CHECK_EQ(f.sink.get(6, "irq-stopped"), std::string("-1"));
        scenario("handback-no-counters", f, {6});
    }
    {
        Fixture f;
        f.scriptProbe();
        CHECK_EQ(f.run(item(Work::ProbeStart, 2)), 0);
        f.host.rcHandback = kRcHandbackLive;
        CHECK_EQ(f.run(item(Work::Handback, 6)), kRcHandbackLive);
        scenario("handback-probe-fails", f, {6});
    }
    {
        Fixture f;  // A55: the parked work drained, but xe declared the device wedged: refuse, keep everything
        f.scriptProbe();
        CHECK_EQ(f.run(item(Work::ProbeStart, 2)), 0);
        f.xe.storeCalls["rcs0-wc"] = {StoreScript{true}, StoreScript{}};
        CHECK_EQ(f.run(item(Work::Stage5, 5)), kRcFenceTimeout);
        f.xe.drainClears = true;
        f.xe.drainErrors = {-62};
        f.xe.drainWedged = 1;
        trace.clear();
        f.host.current = item(Work::Handback, 6);
        CHECK_EQ(f.run(item(Work::Handback, 6)), kRcHandbackLive);
        CHECK_EQ(f.sink.get(6, "jobs-pending"), std::string("0"));
        CHECK_EQ(f.sink.get(6, "jobs-drained"), std::string("1"));
        CHECK_EQ(f.sink.get(6, "drained-errs"), std::string("-62"));
        CHECK_EQ(f.sink.get(6, "wedged"), std::string("1"));
        CHECK(f.sink.logged("what=drained jobs=1 errs=-62 pending=0 wedged=1"));
        CHECK(f.sink.logged("what=gpu-busy why=wedged jobs-pending=0 wedged=1"));
        CHECK_EQ(f.host.detaches, 0u);
        CHECK_EQ(f.host.releases, 0u);
        CHECK_EQ(f.host.handbacks, 0u);
        CHECK(f.xe.holding);  // untouched: like a quarantine
        CHECK(trace == (std::vector<std::string>{"xe.drain"}));
        scenario("handback-refused-wedged", f, {6});
    }
    {
        Fixture f;  // drained fences with errors, not wedged: the handback proceeds and records them
        f.scriptProbe();
        CHECK_EQ(f.run(item(Work::ProbeStart, 2)), 0);
        f.xe.storeCalls["rcs0-wc"] = {StoreScript{true}, StoreScript{true}};
        CHECK_EQ(f.run(item(Work::Stage5, 5)), kRcFenceTimeout);
        f.xe.drainClears = true;
        f.xe.drainErrors = {-62, -125};
        CHECK_EQ(f.run(item(Work::Handback, 6)), 0);
        CHECK_EQ(f.sink.get(6, "drained-errs"), std::string("-62/-125"));
        CHECK_EQ(f.host.detaches, 1u);
        scenario("handback-drained-errors", f, {6});
    }
    {
        Fixture f;  // nothing live (stage-1 failure then 99): returns 0 without touching anything
        CHECK_EQ(f.run(item(Work::AbortRelease, 6)), 0);
        CHECK_EQ(f.host.detaches, 0u);
        CHECK(!f.sink.has(6, "irq-stopped"));
        scenario("handback-nothing-live", f, {6});
    }
}

void testQuiesceAndProtocol() {
    {
        Fixture f;
        f.scriptProbe();
        CHECK_EQ(f.run(item(Work::ProbeStart, 2)), 0);
        f.sink.onWorker = false;
        f.runner().quiesce(true);
        CHECK_EQ(f.xe.quiesced, 1u);
        CHECK(!f.xe.holding);
        f.runner().quiesce(false);
        CHECK_EQ(f.xe.quiesced, 2u);
        CHECK_EQ(f.sink.recordErrors, 0u);
        scenario("quiesce-live", f, {});
    }
    {
        Fixture f;
        f.runner().quiesce(false);
        CHECK_EQ(f.xe.quiesced, 0u);
        scenario("quiesce-idle", f, {});
    }
    {
        Fixture f;
        for (Work w : {Work::ResumeGate2, Work::ResumeGate3, Work::AbortAtGate, Work::Stage1, Work::None})
            CHECK_EQ(f.run(item(w, 3)), kRcGateProtocol);
        CHECK(trace.empty());
        scenario("unexpected-work", f, {});
    }
    CHECK_EQ(std::string(workName(Work::AbortAtGate)), std::string("abort-at-gate"));
    const int32_t a[] = {0, 0, -3, -4};
    CHECK_EQ(firstFailure(a, 4), -3);
    CHECK_EQ(firstFailure(a, 2), 0);
}

// X13R3-s56 F2/F6/F1.
void testX13R3() {
    {
        Fixture f;  // F2: nmx_port_detach returned, but bsxe_xe_device() is still set (drm_device not released)
        f.scriptProbe();
        CHECK_EQ(f.run(item(Work::ProbeStart, 2)), 0);
        f.host.detachKeepsXe = true;
        CHECK_EQ(f.run(item(Work::Handback, 6)), kRcHandbackLive);
        CHECK_EQ(f.sink.get(6, "xe-released"), std::string("0"));
        CHECK_EQ(f.host.handbacks, 0u);  // no probe verification and no scrub under a live xe
        CHECK_EQ(f.host.releases, 0u);   // GFX0 stays open: the stage-6 failure quarantines
        scenario("handback-xe-not-released", f, {6});
    }
    {
        Fixture f;  // F2: 99 at G2, xe_pci_probe's unwind returned but left the drm_device
        f.host.probe = [&f]() {
            f.xe.live = true;
            f.gate(item(Work::ProbeStart, 2), 2);
            f.host.current = item(Work::AbortAtGate, 6);
            f.sink.begin(6);
            return false;  // xe.live stays true
        };
        f.host.current = item(Work::ProbeStart, 2);
        CHECK_EQ(f.run(item(Work::ProbeStart, 2)), kRcHandbackLive);
        CHECK_EQ(f.host.releases, 0u);
        scenario("abort-unwind-xe-not-released", f, {6});
    }
    {
        Fixture f;  // F6: two engines time out: no second BO on either, nothing submitted after them
        f.scriptProbe();
        CHECK_EQ(f.run(item(Work::ProbeStart, 2)), 0);
        f.xe.storeScript["bcs0-wc"].timeout = true;
        f.xe.storeScript["ccs0-wc"].timeout = true;
        trace.clear();
        CHECK_EQ(f.run(item(Work::Stage5, 5)), kRcFenceTimeout);
        unsigned stores = 0;
        for (auto &c : trace) stores += c.rfind("xe.store:", 0) == 0;
        CHECK_EQ(stores, 2u);
        CHECK_EQ(f.sink.get(5, "engines-tested"), std::string("2"));
        CHECK_EQ(f.sink.get(5, "stores-stopped"), std::string("2"));
        CHECK_EQ(f.sink.get(5, "store-timeouts"), std::string("2"));
        CHECK_EQ(f.xe.lateWaits, 1u);
        scenario("stage5-stops-after-timeouts", f, {5});
    }
    {
        Fixture f;  // F1: every idle gap of R exceeds the 5 s RC6 idle hysteresis
        f.scriptProbe();
        CHECK_EQ(f.run(item(Work::ProbeStart, 2)), 0);
        f.host.sleptMs = 0;
        CHECK_EQ(f.run(item(Work::Rc6, kStageR)), 0);
        CHECK_EQ(f.host.sleptMs, kRc6Pings * kRc6PingMs);
        CHECK(kRc6PingMs > 5000u + kFenceDeadlineMs);
        CHECK(kRc6Pings * (kRc6PingMs + kFenceDeadlineMs) < 150000u);
        scenario("rc6-gap-exceeds-hysteresis", f, {kStageR});
    }
}

// D2 sub-stage U: the window's DRM device registration and its removal.
void testUapi() {
    {
        Fixture f;
        f.scriptProbe();
        CHECK_EQ(f.run(item(Work::ProbeStart, 2)), 0);
        f.host.current = item(Work::Stage5, 5);
        CHECK_EQ(f.run(item(Work::Stage5, 5)), 0);
        trace.clear();
        f.host.current = item(Work::UapiOpen, kStageU);
        CHECK_EQ(f.run(item(Work::UapiOpen, kStageU)), 0);
        CHECK(f.xe.registered);
        CHECK_EQ(f.sink.get(kStageU, "drm-register"), std::string("0"));
        CHECK_EQ(f.sink.get(kStageU, "nodes"), std::string("2"));
        CHECK_EQ(f.sink.get(kStageU, "accel"), std::string("0"));
        CHECK_EQ(f.sink.get(kStageU, "scanout"), std::string("ok"));
        CHECK(trace == (std::vector<std::string>{"xe.drm-register", "probe.scanout8", "xe.publish"}));
        CHECK(f.xe.published);
        // The close item continues U's record (the service does not reset it): call the runner directly.
        f.host.current = item(Work::UapiClose, kStageU);
        f.sink.records[kStageU].reset();
        CHECK_EQ(f.runner().run(item(Work::UapiClose, kStageU)), 0);
        CHECK(!f.xe.registered);
        CHECK_EQ(f.sink.get(kStageU, "drm-unregister"), std::string("0"));
        CHECK_EQ(f.sink.get(kStageU, "close-scanout-rc"), std::string("0"));
        CHECK(f.xe.holding);  // U leaves the stage-4 forcewake hold alone; stage 6 releases it
        CHECK_EQ(f.host.detaches, 0u);
        CHECK_EQ(f.sink.recordErrors, 0u);
        scenario("uapi-open-close", f, {kStageU});
    }
    // Open and close share one U record: existing open value survives, close gets its own key.
    for (int32_t closeRc : {0,kRcPteHash}) {
        Fixture f; f.scriptProbe(); CHECK_EQ(f.run(item(Work::ProbeStart,2)),0);
        f.host.current=item(Work::Stage5,5); CHECK_EQ(f.run(item(Work::Stage5,5)),0);
        f.host.current=item(Work::UapiOpen,kStageU); CHECK_EQ(f.run(item(Work::UapiOpen,kStageU)),0);
        CHECK_EQ(f.sink.get(kStageU,"scanout-rc"),std::string("0"));
        f.host.rcScanout[kStageU]=closeRc; f.host.current=item(Work::UapiClose,kStageU);
        CHECK_EQ(f.runner().run(item(Work::UapiClose,kStageU)),closeRc);
        CHECK_EQ(f.sink.get(kStageU,"scanout-rc"),std::string("0"));
        CHECK_EQ(f.sink.get(kStageU,"close-scanout-rc"),std::to_string(closeRc));
    }
    {
        Fixture f;
        f.scriptProbe();
        CHECK_EQ(f.run(item(Work::ProbeStart, 2)), 0);
        f.xe.registerErr = -12;
        CHECK_EQ(f.run(item(Work::UapiOpen, kStageU)), kRcDrmRegister);
        CHECK_EQ(f.sink.get(kStageU, "drm-register"), std::string("-12"));
        CHECK_EQ(f.sink.get(kStageU, "nodes"), std::string("0"));
        scenario("uapi-register-fails", f, {kStageU});
    }
    {
        Fixture f;  // drm_dev_register passed but no minor got a node (the transport is the nodes)
        f.scriptProbe();
        CHECK_EQ(f.run(item(Work::ProbeStart, 2)), 0);
        f.xe.registerNodes = 0;
        CHECK_EQ(f.run(item(Work::UapiOpen, kStageU)), kRcDrmRegister);
        scenario("uapi-register-no-nodes", f, {kStageU});
    }
    {
        Fixture f;  // agy D2 review F-03: a node that cannot be published fails U (no window without its transport)
        f.scriptProbe();
        CHECK_EQ(f.run(item(Work::ProbeStart, 2)), 0);
        trace.clear();
        f.xe.publishErr = -6;
        CHECK_EQ(f.run(item(Work::UapiOpen, kStageU)), kRcDrmRegister);
        CHECK(trace == (std::vector<std::string>{"xe.drm-register", "probe.scanout8", "xe.publish"}));
        CHECK(!f.xe.published);
        CHECK(f.xe.registered);  // as after a failed scanout check: the handback (drm_dev_unplug) removes it
        CHECK_EQ(f.sink.get(kStageU, "nodes"), std::string("2"));
        scenario("uapi-publish-fails", f, {kStageU});
    }
    {
        Fixture f;  // no xe (never attached): no xe call at all
        CHECK_EQ(f.run(item(Work::UapiOpen, kStageU)), kRcDrmRegister);
        CHECK(trace.empty());
        CHECK_EQ(f.sink.get(kStageU, "drm-register"), std::string("-5"));
        CHECK_EQ(f.run(item(Work::UapiClose, kStageU)), kRcDrmUnregister);
        CHECK(trace.empty());
        scenario("uapi-no-device", f, {kStageU});
    }
    {
        Fixture f;  // the scanout check after registration failed: the window does not open
        f.scriptProbe();
        CHECK_EQ(f.run(item(Work::ProbeStart, 2)), 0);
        f.host.rcScanout[kStageU] = kRcPteHash;
        CHECK_EQ(f.run(item(Work::UapiOpen, kStageU)), kRcPteHash);
        CHECK(f.xe.registered);  // registered: the close or the handback (drm_dev_unplug) removes it
        CHECK(!f.xe.published);  // nothing reaches /dev for a window that will not open
        f.sink.records[kStageU].reset();
        f.xe.unregisterErr = -16;
        CHECK_EQ(f.runner().run(item(Work::UapiClose, kStageU)), kRcPteHash);
        CHECK_EQ(f.sink.get(kStageU, "drm-unregister"), std::string("-16"));
        scenario("uapi-scanout-changed", f, {kStageU});
    }
    CHECK_EQ(std::string(workName(Work::UapiOpen)), std::string("uapi-open"));
    CHECK_EQ(std::string(workName(Work::UapiClose)), std::string("uapi-close"));
}

}  // namespace

int main() {
    testFullPass();
    testScanFullAndProbeFail();
    testProbeAfterWatchdog();
    testStage4AfterWatchdog();
    testXeProbeFails();
    testHuc();
    testPatPolicy();
    testGate2();
    testGate3();
    testAbortAtGates();
    testStage4();
    testStage5();
    testStage5Diag();
    testRc6();
    testGpuPower();
    testPatHold();
    testHandback();
    testQuiesceAndProtocol();
    testX13R3();
    testUapi();

    return finishSuite("stages");
}
