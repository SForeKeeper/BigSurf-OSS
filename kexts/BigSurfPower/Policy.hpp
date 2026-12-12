// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once
#include <stdint.h>
namespace bsp {
constexpr unsigned MaxCPUs = 64;
constexpr uint32_t Enable = 0x770, Capabilities = 0x771, Interrupt = 0x773, Request = 0x774;
constexpr uint64_t PackageControl = UINT64_C(1) << 42;
struct Bounds { unsigned minimum {}, maximum {}, epp {128}; bool eppSpecified {}; };
struct Options {
    Bounds p {}, e {};
    bool turbo {}, clearPackage {}, hwpSpecified {}, sampleSpecified {}, turboSpecified {}, capSpecified {};
    // Set by the engine (on unless bsp-engine=0) only: clear IA32_HWP_INTERRUPT before enabling, as Linux does.
    bool clearInterrupt {};
    unsigned sampleMS {1000};
    // Thermal cap (Engine.hpp), deg C; 0 in either turns the cap off. Release must stay below trip.
    unsigned capTrip {95}, capRelease {85};
    // Frame boost (Boost.hpp, bsp-boost=1): the window closes this long after the last mark.
    unsigned holdMS {50};
    bool holdSpecified {};
};
constexpr unsigned CapLimitC = 125;
inline bool validCap(unsigned trip,unsigned release) {
    return trip<=CapLimitC && release<=CapLimitC && (!trip || !release || release<trip);
}
inline bool equalKey(const char *s, unsigned n, const char *key) {
    unsigned i=0; while (key[i] && i<n && key[i]==s[i]) ++i;
    return i==n && !key[i];
}
// Strict boot grammar. Zero min/max selects the runtime capability boundary.
inline bool parseOptions(const char *s, Options &out) {
    if (!s || !*s) return false;
    Options value; uint32_t seen=0;
    while (*s) {
        const char *key=s; unsigned n=0;
        while (*s && *s!='=' && *s!=',') {++s; ++n;}
        if (!n || *s++!='=') return false;
        unsigned number=0, digits=0;
        while (*s>='0' && *s<='9') {
            if (number>100000) return false;
            number=number*10+unsigned(*s++-'0'); ++digits;
        }
        if (!digits || (*s && *s!=',')) return false;
        unsigned index=12;
        const char *keys[]={"pmin","pmax","pepp","emin","emax","eepp","turbo","package","sample","capc","capr","hold"};
        for (unsigned i=0;i<12;++i) if (equalKey(key,n,keys[i])) index=i;
        if (index==12 || (seen&(1U<<index))) return false;
        seen|=1U<<index;
        if (index<8) value.hwpSpecified=true; else if (index==8) value.sampleSpecified=true;
        else if (index==11) value.holdSpecified=true; else value.capSpecified=true;
        if (index<6 && number>255) return false;
        if ((index==9 || index==10) && number>CapLimitC) return false;
        switch(index) {
            case 0:value.p.minimum=number;break; case 1:value.p.maximum=number;break;
            case 2:value.p.epp=number;value.p.eppSpecified=true;break;
            case 3:value.e.minimum=number;break; case 4:value.e.maximum=number;break;
            case 5:value.e.epp=number;value.e.eppSpecified=true;break;
            case 6:if(number>1)return false;value.turbo=number;value.turboSpecified=true;break;
            case 7:if(number>1)return false;value.clearPackage=number;break;
            case 8:if(number<100 || number>60000)return false;value.sampleMS=number;break;
            case 9:value.capTrip=number;break; case 10:value.capRelease=number;break;
            case 11:if(number<10 || number>1000)return false;value.holdMS=number;break;
        }
        if (*s && !*++s) return false;
    }
    if ((value.p.maximum && value.p.minimum>value.p.maximum) ||
        (value.e.maximum && value.e.minimum>value.e.maximum) || !validCap(value.capTrip,value.capRelease)) return false;
    out=value; return true;
}
struct CPU {
    bool seen {}, valid {}, touched {}, applied {}, restored {}, capsKnown {}, requestKnown {};
    uint32_t apic {}, type {}, signature {}, features {}, mwait {}, hfiLeaf {};
    uint32_t monitorMin {}, monitorMax {}, monitorFlags {}, leaf1c {}, leaf1d {}, perfFeatures {};
    uint32_t baseMHz {}, packageID {}, coreID {};
    bool invariantTSC {}, topologyIDValid {}, coreRepresentative {}, packageRepresentative {};
    uint64_t enable {}, caps {}, original {}, proposed {}, readback {}, ownedMask {};
    unsigned error {};
};
inline bool policy(CPU &c, const Options &options) {
    const unsigned high=c.caps&255, guaranteed=(c.caps>>8)&255;
    const unsigned low=(c.caps>>24)&255;
    if (!c.valid || !c.capsKnown || !c.requestKnown || c.signature!=0xb06d1 || (c.type!=0x20 && c.type!=0x40) ||
        !(c.features&(1U<<7)))
        return false;
    const Bounds &b=c.type==0x40?options.p:options.e;
    const unsigned ceiling=options.turbo?high:guaranteed;
    const unsigned minimum=b.minimum?b.minimum:low, maximum=b.maximum?b.maximum:ceiling;
    // Linux intel_pstate.c:__intel_pstate_get_hwp_cap consumes guaranteed and
    // highest independently; efficient is informational, not a policy gate.
    // Validate the selected request interval, not a total order of all four
    // bytes. A zero highest level or maximum is an invalid capability read, not
    // a policy: it would pin the CPU at its lowest performance.
    if (!high || !maximum || minimum<low || maximum>ceiling || maximum>high || minimum>maximum) return false;
    if (b.eppSpecified && !(c.features&(1U<<10))) return false;
    if (c.requestKnown && (c.original&PackageControl) && (!options.clearPackage || !(c.features&(1U<<11)))) return false;
    c.ownedMask=UINT64_C(0xffffff); // min/max/desired: autonomous desired=0
    uint64_t fields=minimum|(uint64_t(maximum)<<8);
    if (c.features&(1U<<10)) {c.ownedMask|=UINT64_C(0xff000000); fields|=uint64_t(b.epp)<<24;}
    if (options.clearPackage) {
        if (!(c.features&(1U<<11))) return false;
        c.ownedMask|=PackageControl;
    }
    c.proposed=(c.original&~c.ownedMask)|fields;
    return true;
}
inline bool policy(CPU &c) { return policy(c,Options{}); }
// With HWP disabled, Lunar Lake faults on IA32_HWP_CAPABILITIES and REQUEST (Linux
// intel_pstate.c:intel_pstate_init_cpu enables via intel_pstate_hwp_enable
// before intel_pstate_get_cpu_pstates). Check what is visible now; apply()
// completes policy().
inline bool admissible(CPU &c, const Options &options) {
    if (c.capsKnown) return policy(c,options);
    const Bounds &b=c.type==0x40?options.p:options.e;
    return c.valid && !(c.enable&1) && c.signature==0xb06d1 && (c.type==0x20 || c.type==0x40) &&
        (c.features&(1U<<7)) && !(b.eppSpecified && !(c.features&(1U<<10))) &&
        !(options.clearPackage && !(c.features&(1U<<11)));
}
inline bool topologyIdentity(const CPU *cpus,unsigned count) {
    unsigned p=0,e=0,total=0;
    for (unsigned i=0;i<MaxCPUs;i++) if (cpus[i].seen) {
        ++total;
        if (cpus[i].signature!=0xb06d1 || (cpus[i].type!=0x40 && cpus[i].type!=0x20)) return false;
        p+=cpus[i].type==0x40;e+=cpus[i].type==0x20;
        for (unsigned j=0;j<i;j++) if (cpus[j].seen && cpus[j].apic==cpus[i].apic) return false;
    }
    return count==8 && total==count && p==4 && e==4;
}
inline bool topology(CPU *cpus,unsigned count,const Options &options) {
    if (!topologyIdentity(cpus,count)) return false;
    for (unsigned i=0;i<MaxCPUs;++i) if (cpus[i].seen && !admissible(cpus[i],options)) return false;
    return true;
}
inline bool topology(CPU *cpus,unsigned count) {return topology(cpus,count,Options{});}
// The one function that writes IA32_HWP_REQUEST: startup (apply), rollback (restore) and every
// engine commit (Engine.hpp commit) go through it.
template<class T> bool writeRequest(T &io,uint64_t value) {return io.write(Request,value);}
// Runs on the target CPU with interrupts disabled. Exact original requests survive rollback.
template<class T> void apply(CPU &c,T &io,const Options &options) {
    c.touched=true;
    // Linux intel_pstate_hwp_enable: clear the notification enables before IA32_PM_ENABLE when
    // CPUID.06H:EAX[8] is set; like Linux (wrmsrq_on_cpu), the write's result is not checked.
    if (options.clearInterrupt && (c.features&(1U<<8))) io.write(Interrupt,0);
    if (!io.write(Enable,c.enable|1) || !io.read(Enable,c.readback) || c.readback!=(c.enable|1)) {c.error=1;return;}
    // Registers readable only after enable: adopt the post-enable request as the
    // original (its unowned bits are kept), then complete the bounds check.
    if (!c.capsKnown) {
        if (!io.read(Capabilities,c.caps)) {c.error=6;return;}
        c.capsKnown=true;
    }
    if (!c.requestKnown) {
        if (!io.read(Request,c.original)) {c.error=4;return;}
        c.requestKnown=true;
    }
    if (!policy(c,options)) {c.error=7;return;}
    if (!writeRequest(io,c.proposed) || !io.read(Request,c.readback) || c.readback!=c.proposed) {c.error=2;return;}
    c.applied=true;
}
template<class T> void restore(CPU &c,T &io) {
    if (!c.touched) return;
    // Request is written only after its original is known.
    if (!c.requestKnown) {c.restored=true; return;}
    c.restored=writeRequest(io,c.original) && io.read(Request,c.readback) && c.readback==c.original;
    if (!c.restored) c.error=3;
    // HWP_ENABLE is sticky until reset; restoring a request is not complete rollback.
}
}
