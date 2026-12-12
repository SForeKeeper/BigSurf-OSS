// SPDX-License-Identifier: MIT
#pragma once
#include "DisplayCore.hpp"

namespace BigSurfDisplay {
// How the inherited watermark/DDB values are judged (#36 RAM scanout).
// Formula: Linux's computation (skl_compute_plane_wm, LNL prefill) must be met
// by every enabled level, SAGV and transition WM; any path that changes the
// plane geometry uses this. PreservedFlip: the RAM flip changes only
// PLANE_SURF (size, format, stride, tiling and scaler stay the firmware's), so
// WM0..WM5, SAGV, the transition WMs and the DDB allocation the firmware
// already scans out with are inherited observed state, never reprogrammed;
// formula shortfalls are recorded, not refused. Which checks stay refusals
// is flipPolicyTable below. The flip's underrun check remains the safety net.
enum class InheritedWatermarkUse : uint8_t {Formula,PreservedFlip};

// One evaluated policy check. Failed refuses; Inherited records a value the
// flip-only path accepts as preserved firmware state.
enum class PolicyCheckKind : uint8_t {Failed,Inherited};
struct PolicyCheck {
    const char *name=nullptr;   // static strings
    const char *labels=nullptr; // comma-separated names of values[0..count); "%name" prints hex
    Status status=Status::Ok;
    PolicyCheckKind kind=PolicyCheckKind::Failed;
    uint8_t pipe=0,count=0;
    uint32_t values[6]{};
};
// Collector for one policy preview: lets the preview evaluate every remaining
// check and publish all refusals with their values in one pass.
struct PolicyChecks {
    static constexpr unsigned capacity=24;
    PolicyCheck entries[capacity]{};
    unsigned count=0,dropped=0,failed=0;
    Status first=Status::Ok; // the first refusal in evaluation order
    void add(PolicyCheckKind kind,const char *name,const char *labels,Status status,uint8_t pipe,
             uint8_t n,uint32_t a,uint32_t b,uint32_t c,uint32_t d,uint32_t e,uint32_t f) {
        if(kind==PolicyCheckKind::Failed){if(!failed++)first=status;}
        if(count==capacity){++dropped;return;}
        auto &x=entries[count++];
        x.name=name;x.labels=labels;x.status=status;x.kind=kind;x.pipe=pipe;x.count=n>6?6:n;
        const uint32_t v[6]={a,b,c,d,e,f};for(unsigned i=0;i<6;++i)x.values[i]=v[i];
    }
};
// Collect-or-stop helpers. Without a collector (nullptr) every check stops at
// its refusal, exactly as before. softRefusal: the inputs are valid, so with a
// collector the refusal is recorded and evaluation continues (returns false);
// a caller given a collector returns Ok when evaluation completed and the
// collector holds the refusals. hardRefusal: recorded, always stops.
inline bool softRefusal(PolicyChecks *c,Status s,const char *name,const char *labels,uint8_t pipe,uint8_t n=0,
                        uint32_t a=0,uint32_t b=0,uint32_t d=0,uint32_t e=0,uint32_t f=0,uint32_t g=0) {
    if(!c)return true;
    c->add(PolicyCheckKind::Failed,name,labels,s,pipe,n,a,b,d,e,f,g);return false;
}
inline Status hardRefusal(PolicyChecks *c,Status s,const char *name,const char *labels,uint8_t pipe,uint8_t n=0,
                          uint32_t a=0,uint32_t b=0,uint32_t d=0,uint32_t e=0,uint32_t f=0,uint32_t g=0) {
    if(c)c->add(PolicyCheckKind::Failed,name,labels,s,pipe,n,a,b,d,e,f,g);
    return s;
}
inline void inheritedValue(PolicyChecks *c,const char *name,const char *labels,uint8_t pipe,uint8_t n=0,
                           uint32_t a=0,uint32_t b=0,uint32_t d=0,uint32_t e=0,uint32_t f=0,uint32_t g=0) {
    if(c)c->add(PolicyCheckKind::Inherited,name,labels,Status::Ok,pipe,n,a,b,d,e,f,g);
}
// #36 flip-only policy: the RAM flip writes PLANE_SURF only. A check that
// qualifies something a programming path would write (link rate and margin,
// link training/decoding, CDCLK, voltage, PMDemand, DDB, watermarks, prefill,
// bandwidth) is Observe on the flip-only path (InheritedWatermarkUse::
// PreservedFlip): recorded as Inherited and published, never a refusal, since
// the firmware already runs exactly that configuration. Refuse keeps what the
// flip depends on or could disturb: the plane (enabled, linear, format,
// PIPESRC, stride, 4K surface), the inherited PTEs, PAT, DMA and GGTT window,
// an advancing frame counter, PSR/panel self-refresh, a DMC/firmware handler,
// any state meaning the pipe is not running, and capture integrity. Every
// programming path (Formula) refuses on every row. Names not in the table
// refuse (fail closed). Rows marked outside are checks made outside the
// policy collector (probe, plane, GPU memory service), listed for the table.
enum class FlipRule : uint8_t {Refuse,Observe};
struct FlipPolicyRow {const char *name;FlipRule rule;bool outside;const char *reason;};
// The table; count receives its row count. Constant-initialized.
inline const FlipPolicyRow *flipPolicyTable(unsigned &count) {
    static constexpr FlipPolicyRow rows[]={
    // Observe: qualifications of state a programming path would write.
    {"link-rate",FlipRule::Observe,false,"link rate/margin: the firmware link already carries the mode"},
    {"link-decode",FlipRule::Observe,false,"C10 PLL/port/lane decoding qualifies link programming"},
    {"cdclk-voltage",FlipRule::Observe,false,"CDCLK/voltage table: never reprogrammed"},
    {"cdclk",FlipRule::Observe,false,"CDCLK minimum: never reprogrammed"},
    {"bandwidth",FlipRule::Observe,false,"memory bandwidth/QGV: no PMDemand request is posted"},
    {"pmdemand-encode",FlipRule::Observe,false,"the would-request is not posted"},
    {"dbuf-topology",FlipRule::Observe,false,"DBUF slices/MBUS join: never reprogrammed"},
    {"joined-mbus",FlipRule::Observe,false,"MBUS join: never reprogrammed"},
    {"ddb-allocation",FlipRule::Observe,false,"DDB allocation: inherited"},
    {"ddb-other-plane",FlipRule::Observe,false,"DDB allocation: inherited"},
    {"ddb-encoding",FlipRule::Observe,false,"DDB register bits: inherited"},
    {"wm-encoding",FlipRule::Observe,false,"watermark register bits: inherited"},
    {"wm-ddb-margin",FlipRule::Observe,false,"watermark vs DDB margin: inherited"},
    {"wm0-disabled",FlipRule::Observe,false,"watermark levels: inherited"},
    {"wm-level",FlipRule::Observe,false,"Linux-formula watermark: inherited"},
    {"wm-level-order",FlipRule::Observe,false,"watermark levels: inherited"},
    {"wm-level-monotonic",FlipRule::Observe,false,"watermark levels: inherited"},
    {"wm-sagv",FlipRule::Observe,false,"SAGV watermark: inherited"},
    {"wm-transition",FlipRule::Observe,false,"transition watermarks: inherited"},
    {"prefill",FlipRule::Observe,false,"prefill vs vblank: inherited timing and watermarks"},
    {"wm-preserved",FlipRule::Observe,false,"record of the inherited WM/DDB values"},
    {"wm-preserved-levels",FlipRule::Observe,false,"record of the inherited WM1-5 values"},
    {"link-inherited",FlipRule::Observe,false,"record of the inherited link and CDCLK"},
    // Refuse: what the flip depends on or could disturb.
    {"wm-plane",FlipRule::Refuse,false,"plane enabled, linear, supported format, no offset/position"},
    {"wm-other-plane",FlipRule::Refuse,false,"only the GOP plane may be enabled on the pipe"},
    {"wm-plane-size",FlipRule::Refuse,false,"plane size matches PIPESRC"},
    {"ddb-disabled",FlipRule::Refuse,false,"an enabled plane without DDB does not fetch: not scanning"},
    {"ddb-interval",FlipRule::Refuse,false,"an empty DDB interval does not fetch: not scanning"},
    {"dbuf-slice-power",FlipRule::Refuse,false,"the plane's DBUF slice is unpowered: not scanning"},
    {"pipe-power",FlipRule::Refuse,false,"an active pipe that is not powered: not running"},
    {"active-pipes",FlipRule::Refuse,false,"no active pipe, or one outside A/B"},
    {"timing",FlipRule::Refuse,false,"the transcoder timing is invalid: not running a mode"},
    {"wm-capture-changed",FlipRule::Refuse,false,"display state changed during capture: another writer"},
    {"globals-changed",FlipRule::Refuse,false,"display state changed during capture: another writer"},
    {"c10-link-timing",FlipRule::Refuse,false,"link/timing readout failed: nothing to verify against"},
    {"c10-open",FlipRule::Refuse,false,"port ownership: a DMC/firmware handler or another owner"},
    {"global-ddb",FlipRule::Refuse,false,"DDB/pipe state unreadable"},
    {"pmdemand-read",FlipRule::Refuse,false,"PMDemand unreadable or mid-transaction: firmware is changing resources"},
    {"capture",FlipRule::Refuse,false,"power, C10 guard or I/O failure during capture"},
    {"plane-match",FlipRule::Refuse,true,"plane enabled, linear, format, PIPESRC, stride, 4K surface (probeInheritedScanout)"},
    {"inherited-features",FlipRule::Refuse,true,"PSR/panel self-refresh, port sync, DMC handler state (checkInheritedFeatures)"},
    {"power-well",FlipRule::Refuse,true,"a required power well is off: pipe not running"},
    {"inherited-pte",FlipRule::Refuse,true,"old surface PTEs DM|present at stolen+i*4K"},
    {"pat",FlipRule::Refuse,true,"PAT decision (reuse or program index 3), never overwrite"},
    {"dma",FlipRule::Refuse,true,"identity DMA (GSTS.TES=0) or a device mapper"},
    {"ggtt-window",FlipRule::Refuse,true,"a free GGTT window"},
    {"frame-counter",FlipRule::Refuse,true,"PIPE_FRMCOUNT advances"},
    };
    count=sizeof(rows)/sizeof(rows[0]);return rows;
}
inline bool samePolicyName(const char *a,const char *b) {
    if(!a || !b)return false;
    while(*a && *a==*b){++a;++b;}
    return *a==*b;
}
// Unknown names refuse.
inline FlipRule flipRule(const char *name) {
    unsigned count=0;const auto *rows=flipPolicyTable(count);
    for(unsigned i=0;i<count;++i)if(samePolicyName(rows[i].name,name))return rows[i].rule;
    return FlipRule::Refuse;
}
// One judged policy check. Formula (every programming path): soft() is
// softRefusal, hard() is hardRefusal. PreservedFlip and an Observe row: the
// values are recorded as Inherited and evaluation continues (soft() false,
// hard() Ok), with or without a collector.
struct PolicyJudge {
    PolicyChecks *checks;InheritedWatermarkUse use;uint8_t pipe;
    bool observes(const char *name) const {
        return use==InheritedWatermarkUse::PreservedFlip && flipRule(name)==FlipRule::Observe;
    }
    // True: stop and refuse with s.
    bool soft(Status s,const char *name,const char *labels,uint8_t n=0,uint32_t a=0,uint32_t b=0,
              uint32_t c=0,uint32_t d=0,uint32_t e=0,uint32_t f=0) const {
        if(observes(name)){inheritedValue(checks,name,labels,pipe,n,a,b,c,d,e,f);return false;}
        return softRefusal(checks,s,name,labels,pipe,n,a,b,c,d,e,f);
    }
    // Ok: observed, continue. Otherwise the refusal (recorded).
    Status hard(Status s,const char *name,const char *labels,uint8_t n=0,uint32_t a=0,uint32_t b=0,
                uint32_t c=0,uint32_t d=0,uint32_t e=0,uint32_t f=0) const {
        if(observes(name)){inheritedValue(checks,name,labels,pipe,n,a,b,c,d,e,f);return Status::Ok;}
        return hardRefusal(checks,s,name,labels,pipe,n,a,b,c,d,e,f);
    }
    PolicyJudge at(uint8_t p) const {return {checks,use,p};}
};
// "name[pipe] status: label=value ..." entries separated by "; ", of one kind.
// Values print in decimal; a label written "%name" (raw registers) prints hex.
// Always NUL-terminates; returns the entries written (truncation stops early).
unsigned formatPolicyChecks(const PolicyChecks &,PolicyCheckKind,char *out,size_t bytes);
}
