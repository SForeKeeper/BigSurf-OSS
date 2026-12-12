// SPDX-License-Identifier: MIT
#include "DisplayProbe.hpp"

namespace BigSurfDisplay {
Status runDisplayProbe(DisplayCoreOwner &core,const Scanout &geometry,bool vtdActive,DisplayProbeFindings &out) {
    out={};
    auto status=out.power=core.observe();
    if(status==Status::Ok)status=out.plane=probeInheritedScanout(core,geometry,out.probe);
    if(status!=Status::Ok)core.freezeTrace(); // the trace ends at the refusing check
    if(status==Status::Ok) {
        // A stalled counter refuses (flipPolicyTable "frame-counter"), after the
        // policy preview has still been evaluated and recorded.
        auto &r=core.registers();const uint32_t frame=0x70040+uint32_t(out.probe.pipe)*0x1000;
        out.frames=r.read32(frame,out.frameStart);
        if(out.frames==Status::Ok) {core.delay().sleepUs(frameWindowUs);out.frames=r.read32(frame,out.frameEnd);}
        if(out.frames==Status::Ok && out.frameEnd==out.frameStart)out.frames=Status::Timeout;
    }
    if(status==Status::Ok) {
        auto policy=new InheritedPolicy(core,out.probe.profiles[0],out.probe.profiles[1],vtdActive,
                                          InheritedWatermarkUse::PreservedFlip);
        if(!policy)status=Status::Overflow;
        else {
            status=out.policy=policy->preview();
            if(status!=Status::Ok)core.freezeTrace(); // before close() re-runs the C10 guards
            out.checks=policy->checks();
            out.timing=policy->resources().timings[out.probe.pipe];
            if(status==Status::Ok) {
                out.inherited=policy->inherited();out.wouldRequest=policy->requested();
                out.retirementBudgetUs=retirementBudgetUs(out.timing,retirementFloorUs);
            }
            const auto closed=policy->close();
            if(closed==Status::Ok)delete policy;
            else {out.retained=true;return status==Status::Ok?closed:status;}
        }
    }
    const auto closed=core.close();
    if(closed!=Status::Ok) {out.retained=true;return status==Status::Ok?closed:status;}
    if(status==Status::Ok && out.frames!=Status::Ok)return out.frames;
    return status;
}
}

namespace BigSurfDisplay {
namespace {
struct Text {
    char *out;size_t bytes,used=0;bool full=false;
    void put(char c){if(used+1<bytes)out[used++]=c;else full=true;}
    void puts(const char *s){for(;s && *s;++s)put(*s);}
    void number(uint32_t v,bool hex=false) {
        char digits[12];unsigned n=0;
        if(!hex){do{digits[n++]=char('0'+v%10);v/=10;}while(v);}
        else {do{const unsigned d=v&15;digits[n++]=char(d<10?'0'+d:'a'+d-10);v>>=4;}while(v);digits[n++]='x';digits[n++]='0';}
        while(n)put(digits[--n]);
    }
};
}
unsigned formatPolicyChecks(const PolicyChecks &checks,PolicyCheckKind kind,char *out,size_t bytes) {
    if(!out || !bytes)return 0;
    Text t{out,bytes};unsigned written=0;
    for(unsigned i=0;i<checks.count && i<PolicyChecks::capacity;++i) {
        const auto &c=checks.entries[i];
        if(c.kind!=kind)continue;
        const auto mark=t.used;
        if(written)t.puts("; ");
        t.puts(c.name?c.name:"?");t.put('[');t.number(c.pipe);t.put(']');
        if(kind==PolicyCheckKind::Failed){t.put(' ');t.puts(statusName(c.status));}
        if(c.count)t.put(':');
        const char *label=c.labels?c.labels:"";
        for(unsigned v=0;v<c.count;++v) {
            t.put(' ');
            const bool hex=*label=='%';
            if(hex)++label;
            while(*label && *label!=',')t.put(*label++);
            if(*label==',')++label;
            t.put('=');t.number(c.values[v],hex);
        }
        if(t.full){t.used=mark;break;} // drop a truncated entry whole
        ++written;
    }
    if(checks.dropped && kind==PolicyCheckKind::Failed && !t.full) {
        const auto mark=t.used;
        t.puts(written?"; dropped=":"dropped=");t.number(checks.dropped);
        if(t.full)t.used=mark;
    }
    out[t.used<bytes?t.used:bytes-1]=0;
    return written;
}
}
