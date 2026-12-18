// SPDX-License-Identifier: MIT
// Kernel side of the D1 stage bodies (PLAN.md section 7.2 X13): the StageXe/StageHost/ProbeSink seams over
// bsxe_stage_xe.c, the stage-2a probe (bsxe_probe.hpp), the NullMoth shim port (nmx_port.h), the service
// (bsxe_service.hpp) and the platform layer, and the strong definitions of the service seams bsxe::stageRun,
// bsxe::stageGateCheck and bsxe::stageQuiesce, which replace the weak D0 defaults (ServiceDefaults.cpp).
//
// No IOKit virtual call is made here (T-ABI-COVER): GFX0 reaches the shim as the opaque pointer pciBound()
// returns, and everything else is a C or non-virtual C++ call.
//
// Bus lock contract (bsxe_service.hpp): nmx_port_attach takes the shim's exclusive topology lock and holds it
// while xe_pci_probe runs and parks at G2/G3; it is the only call here that can park. nmx_port_detach takes it
// again for the stage-6 unbind, which runs only from a stage body on the worker after the attach returned, so the
// worker never holds the lock while calling it. stageQuiesce runs on the power-message thread while the worker
// is idle (powerMessage waits for that) and calls no shim bus function.
#include <IOKit/IOLib.h>

#include "PmCore.hpp"
#include "StageCore.hpp"
#include "StandbyGt.hpp"
#include "bsxe_hooks.h"
#include "bsxe_platform.hpp"
#include "bsxe_probe.hpp"
#include "bsxe_service.hpp"
#include "bsxe_stage_xe.h"
#include "nmx_port.h"

/*
 * Platform MSI counters (proposed for glue/xnu/platform/bsxe_pci.cpp, X13 report): total deliveries since boot
 * over every vector this layer ever created (monotonic; a torn-down vector keeps its count) and the number of
 * live vectors. 0 on success. The platform layer does not define it yet; this weak default reports "no
 * counters" (-1), which makes every MSI check fail closed (G3 -1013, stage 6 -1016) rather than pass unseen.
 */
extern "C" __attribute__((weak)) int bsxe_irq_counters(unsigned long long *delivered, unsigned *vectors) {
    if (delivered) *delivered = 0;
    if (vectors) *vectors = 0;
    return -1;
}

namespace bsxe {

namespace {

// Plain data only (no static constructor, PLAN.md D27).
StageSession gStages;
void *gDevice;  // the shim's device record from nmx_port_attach (nmx_port_detach takes it back)

class KernelXe final : public StageXe {
public:
    bool present() override { return bsxe_sx_present() != 0; }
    int info(bsxe_sx_info &out) override { return bsxe_sx_read_info(&out); }
    int uc(unsigned gt, bsxe_sx_uc &out) override { return bsxe_sx_read_uc(gt, &out); }
    int pat(unsigned gt, bsxe_sx_pat &out) override { return bsxe_sx_read_pat(gt, &out); }
    unsigned patFailures() override { return bsxe_pat_failures(); }
    int engines(bsxe_sx_engine *out, unsigned cap, unsigned &count) override {
        return bsxe_sx_engines(out, cap, &count);
    }
    int hold(bool on) override { return bsxe_sx_hold(on ? 1 : 0); }
    int migrateClear(uint32_t bytes, uint32_t timeoutMs, bsxe_sx_clear &out) override {
        return bsxe_sx_migrate_clear(bytes, timeoutMs, &out);
    }
    int tlbGgtt(unsigned gt) override { return bsxe_sx_tlb_ggtt(gt); }
    int store(unsigned engine, bool wc, uint32_t value, uint32_t timeoutMs, bsxe_sx_store &out) override {
        return bsxe_sx_run_store(engine, wc ? 1 : 0, value, timeoutMs, &out);
    }
    int c6(bool enable) override { return bsxe_sx_c6(enable ? 1 : 0); }
    int powerLevel() override { return bsxe_gpu_power_level(); }
    int pcFallback(unsigned gt) override { return bsxe_guc_pc_fallback(gt); }
    int residency(unsigned gt, uint64_t &out) override {
        unsigned long long v = 0;
        const int err = bsxe_sx_residency(gt, &v);
        out = v;
        return err;
    }
    unsigned drain(uint32_t timeoutMs, bsxe_sx_drain_report &out) override { return bsxe_sx_drain(timeoutMs, &out); }
    unsigned lateWait(uint32_t timeoutMs, bsxe_sx_late *out, unsigned cap, unsigned &count, int &wedged) override {
        return bsxe_sx_late_wait(timeoutMs, out, cap, &count, &wedged);
    }
    int quiesce() override { return bsxe_sx_quiesce(); }
#if BSXE_UAPI
    int uapiRegister(unsigned &nodes) override { return bsxe_sx_uapi_register(&nodes); }
    int uapiUnregister() override { return bsxe_sx_uapi_unregister(); }
    int uapiPublish() override { return uapiNodesPublish(); }
#else
    // Profile d0/d1: no sub-stage U (StageConfig::uapi is false, so no UapiOpen/UapiClose item is ever made).
    int uapiRegister(unsigned &nodes) override { nodes = 0; return -BSXE_ENODEV; }
    int uapiUnregister() override { return -BSXE_ENODEV; }
    int uapiPublish() override { return -BSXE_ENODEV; }
#endif
};

class KernelHost final : public StageHost {
public:
    int32_t probeStage2a(bool scanFull) override {
        ProbeOptions opt;
        opt.scanFull = scanFull;
        return BSXE_DISPLAY_STAGE2(bsxe::probeStage2a(opt));
    }
    int32_t probeGateCheck2(const XeInfoObserved &xe) override { return bsxe::probeGateCheck2(xe); }
    int32_t probeScanoutCheck(int afterStage) override { return bsxe::probeScanoutCheck(afterStage); }
    int32_t probeHandback(const HandbackOptions &opt, HandbackReport &out) override {
        return bsxe::probeHandback(opt, out);
    }
    int32_t probeRelease() override { return bsxe::probeRelease(); }
    bool probeActive() override { return bsxe::probeActive(); }
    bool scanFullRequested() override { return serviceGgttScanFull(); }
    bool attach() override {
        IOPCIDevice *gfx = pciBound();
        if (!gfx) return false;
        gDevice = nmx_port_attach(gfx);
        return gDevice != nullptr;
    }
    void detach() override {
        void *dev = gDevice;
        gDevice = nullptr;
        nmx_port_detach(dev);
    }
    WorkItem currentWork() override { return serviceCurrentWork(); }
    bool stageOverrun() override { return serviceStageOverrun(); }
    bool irqCounters(uint64_t &delivered, unsigned &vectors) override {
        unsigned long long d = 0;
        unsigned v = 0;
        if (bsxe_irq_counters(&d, &v) != 0) return false;
        delivered = d;
        vectors = v;
        return true;
    }
    void sleepMs(unsigned ms) override { IOSleep(ms); }
};

class KernelSink final : public ProbeSink {
public:
    int number(const char *key, int64_t value) override { return serviceRecordNumber(key, value); }
    int string(const char *key, const char *value) override { return serviceRecordString(key, value); }
    void log(const char *ev, int32_t rc, const char *pairs) override { bsxe_log_v1(ev, rc, pairs); }
    void step(unsigned s) override { serviceStep(s); }
};

}  // namespace

int32_t stageRun(const WorkItem &item) {
    KernelXe xe;
    KernelHost host;
    KernelSink sink;
    return StageRunner(gStages, xe, host, sink).run(item);
}

int32_t stageGateCheck(const WorkItem &item, int gate) {
    KernelXe xe;
    KernelHost host;
    KernelSink sink;
    return StageRunner(gStages, xe, host, sink).gateCheck(item, gate);
}

void stagePowerText(Text &t) {
    t.put(" hold=");
    t.putUnsigned(bsxe_sx_holding() ? 1 : 0);
    for (unsigned gt = 0; gt < BSXE_GPU_POWER_GTS; ++gt) {
        struct bsxe_sx_power p;
        const int err = bsxe_sx_power(gt, &p);
        if (err == -kERANGE) break;
        t.put("\ngt=");
        t.putUnsigned(gt);
        if (err) {
            t.put(" err=");
            t.putSigned(err);
            continue;
        }
        t.put(p.media ? " media=1 slpc=" : " media=0 slpc=");
        t.putUnsigned(static_cast<unsigned>(p.slpc));
        t.put(" state=");
        t.putUnsigned(p.global_state);
        t.put(" ready=");
        t.putUnsigned(static_cast<unsigned>(p.freq_ready));
        t.put(" fallback=");
        t.putSigned(p.fallback);
        t.put(" min=");
        t.putUnsigned(p.min_mhz);
        t.put(" max=");
        t.putUnsigned(p.max_mhz);
        t.put(" act=");
        t.putUnsigned(p.act_mhz);
        t.put(" c=");
        t.put(p.c_state == 1 ? "c6" : p.c_state == 0 ? "c0" : "unknown");
        t.put(" rpn=");
        t.putUnsigned(p.rpn_mhz);
        t.put(" rpe=");
        t.putUnsigned(p.rpe_mhz);
        t.put(" rp0=");
        t.putUnsigned(p.rp0_mhz);
        t.put(" rpe-live=");
        t.putUnsigned(p.rpe_live_mhz);
        t.put(p.media ? " mc6=" : " rc6=");
        t.putUnsigned(p.residency);
        t.put(" limits=");
        t.putHex(p.limit_reasons);
    }
}

namespace {

class KernelStandbyGt final : public StandbyGtSeams {
public:
    int powerLevel() override { return bsxe_gpu_power_level(); }
    bool holding() override { return bsxe_sx_holding() != 0; }
    int hold(bool on) override { return bsxe_sx_hold(on ? 1 : 0); }
    int c6(bool enable) override { return bsxe_sx_standby_c6(enable ? 1 : 0); }
};

// Plain data, zero at load. Written only inside stageStandbyGt, which the service admits one call at a time
// (BigSurfXe::standbyBegin).
StandbyGtState gStandbyGt;

}  // namespace

int32_t stageStandbyGt(bool enter) {
    KernelStandbyGt x;
    return enter ? standbyGtEnter(gStandbyGt, x) : standbyGtExit(gStandbyGt, x);
}

void stageStandbyGtState(uint32_t &hold, uint32_t &released) {
    hold = bsxe_sx_holding() ? 1 : 0;
    released = gStandbyGt.released ? 1 : 0;
}

void stageQuiesce(bool sleep) {
    KernelXe xe;
    KernelHost host;
    KernelSink sink;
    StageRunner(gStages, xe, host, sink).quiesce(sleep);
}

// System PM runs on the power thread, one phase at a time.
namespace {

class KernelPm final : public PmSeams {
public:
    explicit KernelPm(PmTarget target) : target_(target) {}
    bsxe_sx_pm result{};
    uint64_t submitted = 0, done = 0;

#if BSXE_UAPI
    uint64_t gateSuspend(unsigned timeoutMs) override { return uapiGateSuspend(timeoutMs); }
    void gateResume() override { uapiGateResume(); }
#else
    uint64_t gateSuspend(unsigned) override { return 0; }  // d0/d1: no device node, nothing can enter
    void gateResume() override {}
#endif
    void pciSuspend() override { bsxe::pciSuspend(); }
    void pciResume() override { bsxe::pciResume(); }
    int xeSuspend(bool &recovered) override {
        const int rc = bsxe_sx_suspend(target_ == PmTarget::S0ix ? BSXE_SX_S0IX : BSXE_SX_S4, &result);
        recovered = result.unwind_rc == 0;
        jobCounts();
        return rc;
    }
    int xeResume() override {
        const int rc = bsxe_sx_resume(&result);
        jobCounts();
        return rc;
    }

private:
    void jobCounts() {
#if BSXE_UAPI
        if (target_ == PmTarget::S0ix) uapiJobCounts(submitted, done);
#endif
    }
    PmTarget target_;
};

// One v1 line per phase with the PM record, and after a resume one line per GT read as stage 4's G3 reads it
// (bsxe_sx_read_uc: GuC firmware state, submission, CT, GUC_STATUS, HuC and GSC firmware state, xe_device_wedged).
void logPm(PmTarget target, bool resume, int32_t rc, const KernelPm &pm) {
    char pairs[288];
    Text t(pairs, sizeof pairs);
    const bool s0ix = target == PmTarget::S0ix;
    t.put(s0ix ? "what=s0ix-" : "what=s4-");
    t.put(resume ? "xe-resume xe-rc=" : "xe-suspend xe-rc=");
    t.putSigned(pm.result.xe_rc);
    if (resume) {
        t.put(" fbs=");
        t.putUnsigned(pm.result.fbs);
        t.put(" fb-rc=");
        t.putSigned(pm.result.fb_rc);
        t.put(" guc-gts=");
        t.putHex(pm.result.guc_gts);
        t.put(" guc-rc=");
        t.putSigned(pm.result.guc_rc);
        t.put(" wedged=");
        t.putSigned(pm.result.wedged);
    }
    t.put(" held=");
    t.putSigned(pm.result.held);
    t.put(" boosted=");
    t.putSigned(pm.result.boosted);
    if (s0ix && !resume && pm.result.xe_rc != 0) {
        t.put(" unwind-rc=");
        t.putSigned(pm.result.unwind_rc);
    }
    if (s0ix && rc == 0) {
        t.put(" flips=");
        t.putUnsigned(pm.result.flips);
#if BSXE_UAPI
        t.put(" jobs-submitted=");
        t.putUnsigned(pm.submitted);
        t.put(" jobs-done=");
        t.putUnsigned(pm.done);
#endif
    }
    bsxe_log_v1("step", rc, pairs);
    if (!resume) return;
    bsxe_sx_info info;
    const unsigned gts = bsxe_sx_read_info(&info) == 0 ? info.gts : 1;
    for (unsigned gt = 0; gt < gts; ++gt) {
        bsxe_sx_uc uc;
        Text g(pairs, sizeof pairs);
        g.put(s0ix ? "what=s0ix-guc gt=" : "what=s4-guc gt=");
        g.putUnsigned(gt);
        if (bsxe_sx_read_uc(gt, &uc) != 0) {
            g.put(" readable=0");
            bsxe_log_v1("step", kRcGucNotRunning, pairs);
            continue;
        }
        g.put(" status=");
        g.putSigned(uc.guc_status);
        g.put(" submission=");
        g.putSigned(uc.submission);
        g.put(" ct=");
        g.putSigned(uc.ct);
        g.put(" hw-status=");
        g.putHex(uc.guc_hw_status);
        g.put(" huc=");
        g.putSigned(uc.huc_status);
        g.put(" gsc=");
        g.putSigned(uc.gsc_status);
        g.put(" wedged=");
        g.putSigned(uc.wedged);
        const bool running = uc.guc_status == kUcRunning && uc.submission && uc.ct;
        bsxe_log_v1("step", !running ? kRcGucNotRunning : uc.wedged ? kRcWedged : 0, pairs);
    }
}
}  // namespace

int32_t stagePmSuspend(PmTarget target) {
    KernelPm s(target);
    const int32_t rc = pmSuspend(s);
    logPm(target, false, rc, s);
    return rc;
}

int32_t stagePmResume(PmTarget target) {
    KernelPm s(target);
    const int32_t rc = pmResume(s);
    logPm(target, true, rc, s);
    return rc;
}

}  // namespace bsxe
