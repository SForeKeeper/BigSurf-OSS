#pragma once
#include <stdint.h>
#include "Telemetry.hpp"
// SMC keys for Stats: key table, value encodings and the
// refresh policy of the per-core temperature cache. Pure; SMCPlugin.hpp holds the VirtualSMC side.
namespace bsp { namespace smc {
// VirtualSMCSDK/AppleSmc.h SMC_MAKE_IDENTIFIER outside EFI: the four characters in memory order.
constexpr uint32_t key(const char (&s)[5]) {
    return uint32_t(uint8_t(s[0]))|uint32_t(uint8_t(s[1]))<<8|uint32_t(uint8_t(s[2]))<<16|uint32_t(uint8_t(s[3]))<<24;
}
constexpr uint32_t Sp78=key("sp78"), Sp96=key("sp96");
// VirtualSMCKeyValue::compare (kern_keyvalue.hpp): order of the byte-swapped key, i.e. by name.
inline uint32_t order(uint32_t k) {return __builtin_bswap32(k);}
// VirtualSMCAPI::encodeIntSp/encodeSp (VirtualSMC kern_vsmcapi.cpp): sign and magnitude with
// 15 - integral fraction bits, big endian in the key's data bytes.
inline void putSp(uint8_t out[2],bool negative,uint64_t magnitudeScaled) {
    const uint16_t bits=uint16_t((magnitudeScaled>0x7fff?0x7fff:magnitudeScaled)|(negative?0x8000:0));
    out[0]=uint8_t(bits>>8);out[1]=uint8_t(bits);
}
// sp78: whole degrees C.
inline void sp78(int celsius,uint8_t out[2]) {
    const bool negative=celsius<0;const uint64_t magnitude=uint64_t(negative?-int64_t(celsius):int64_t(celsius));
    putSp(out,negative,magnitude<<8);
}
// sp96: watts with 6 fraction bits, truncated like encodeSp's integer conversion.
inline void sp96(uint64_t milliwatts,uint8_t out[2]) {
    putSp(out,false,milliwatts>UINT64_MAX/64?UINT64_MAX:milliwatts*64/1000);
}
enum class Source : uint8_t { PackageTemp, CoreTemp, PackagePower, CoresPower, GraphicsPower };
struct Key { uint32_t name; uint32_t type; Source source; uint8_t index; };
constexpr unsigned MaxCores = 8, MaxKeys = 20;
// Package temperature as Stats' CPU module reads it (TC0D, then TC0E, TC0F, TC0P) and TCAD;
// core n in BigSurfPower CPU order (0-3 P, 4-7 E); package power PCPC/PCPR; PC0C and PCPG only
// when MSR_PP0/PP1_ENERGY_STATUS read non-zero. Returned sorted, as VirtualSMC requires.
inline unsigned buildKeys(Key *out,unsigned cores,bool pp0,bool pp1) {
    unsigned n=0;
    const uint32_t package[]={key("TC0D"),key("TC0E"),key("TC0F"),key("TC0P"),key("TCAD")};
    for (auto name:package) out[n++]=Key{name,Sp78,Source::PackageTemp,0};
    if (cores>MaxCores) cores=MaxCores;
    for (unsigned i=0;i<cores;++i) {
        const char name[5]={'T','C',char('0'+i),'C',0};
        out[n++]=Key{key(name),Sp78,Source::CoreTemp,uint8_t(i)};
    }
    out[n++]=Key{key("PCPC"),Sp96,Source::PackagePower,0};
    out[n++]=Key{key("PCPR"),Sp96,Source::PackagePower,0};
    if (pp0) out[n++]=Key{key("PC0C"),Sp96,Source::CoresPower,1};
    if (pp1) out[n++]=Key{key("PCPG"),Sp96,Source::GraphicsPower,2};
    for (unsigned i=1;i<n;++i) for (unsigned j=i;j && order(out[j-1].name)>order(out[j].name);--j) {
        const Key t=out[j-1];out[j-1]=out[j];out[j]=t;
    }
    return n;
}
// Per-core cache refresh: a read arms one refresh; the refresh re-arms itself
// once a second while any key was read in the last 5 s, then stops. No reads, no timer.
constexpr uint64_t RefreshNS = 1000000000ULL, ActiveNS = 5000000000ULL, PowerNS = 250000000ULL;
constexpr uint64_t NoCall = UINT64_MAX;
struct CacheClock { uint64_t lastRead {}, lastRefresh {}; uint32_t armed {}; };
// On a key read (any context): the delay until the refresh should run, or NoCall if one is armed.
inline uint64_t noteRead(CacheClock &c,uint64_t now) {
    __atomic_store_n(&c.lastRead,now,__ATOMIC_RELAXED);
    uint32_t idle=0;
    if (!__atomic_compare_exchange_n(&c.armed,&idle,1,false,__ATOMIC_ACQ_REL,__ATOMIC_RELAXED)) return NoCall;
    const uint64_t last=__atomic_load_n(&c.lastRefresh,__ATOMIC_RELAXED);
    return last && now>last && now-last<RefreshNS?RefreshNS-(now-last):0;
}
// When the refresh ran at now: true = run it again in RefreshNS; false = disarmed.
inline bool afterRefresh(CacheClock &c,uint64_t now) {
    __atomic_store_n(&c.lastRefresh,now,__ATOMIC_RELAXED);
    auto active=[&]{const uint64_t r=__atomic_load_n(&c.lastRead,__ATOMIC_RELAXED);return r>=now || now-r<ActiveNS;};
    if (active()) return true;
    __atomic_store_n(&c.armed,0,__ATOMIC_RELEASE);
    // A read that saw armed=1 just before the store above: take the refresh back.
    uint32_t idle=0;
    return active() && __atomic_compare_exchange_n(&c.armed,&idle,1,false,__ATOMIC_ACQ_REL,__ATOMIC_RELAXED);
}
// Energy counter to watts, recomputed only when at least PowerNS passed since the last sample, so
// that back-to-back reads (Stats reads PCPC and PCPR together) never divide by microseconds.
struct Energy { uint32_t raw {}; uint64_t timeNS {}, milliwatts {}; bool primed {}; };
inline bool energyDue(const Energy &e,uint64_t now) {return !e.primed || now<e.timeNS || now-e.timeNS>=PowerNS;}
inline void energyStep(Energy &e,uint32_t raw,uint64_t now,uint64_t unit) {
    if (e.primed && now>e.timeNS) e.milliwatts=packageMilliwatts(unit,e.raw,raw,now-e.timeNS);
    e.raw=raw;e.timeNS=now;e.primed=true;
}
constexpr uint32_t TargetMSR=0x1a2, PackageThermMSR=0x1b1, CoreThermMSR=0x19c, UnitMSR=0x606;
constexpr uint32_t EnergyMSR[3]={0x611,0x639,0x641};   // package, PP0 (cores), PP1 (graphics)
constexpr unsigned MaxCPUs = 64;
struct Shared {
    uint64_t target {}, unit {};          // read once at start (Linux coretemp get_tjmax at probe)
    uint64_t therm[MaxCPUs] {};           // IA32_THERM_STATUS per CPU: the cache
    CacheClock clock {};
    Energy energy[3] {};
    uint32_t energyBusy[3] {};
    uint64_t reads {};
};
// A key read (VirtualSMCValue::readAccess, possibly inside VirtualSMC's IOSimpleLock): no blocking,
// no cross-call. Package temperature: 1 MSR read on this CPU; core temperature: none, from the
// cache, arming its refresh through schedule(delayNS); power: at most 1 MSR read, none while
// another reader holds the counter or less than PowerNS passed. An invalid reading leaves data.
template<class IO,class Schedule> void read(const Key &k,Shared &s,IO &io,uint64_t now,uint8_t data[2],Schedule schedule) {
    __atomic_fetch_add(&s.reads,UINT64_C(1),__ATOMIC_RELAXED);
    uint64_t raw=0;
    if (k.source==Source::PackageTemp) {
        if (!io.read(PackageThermMSR,raw)) return;
        const auto t=thermal(s.target,raw,false);
        if (t.valid) sp78(t.celsius,data);
        return;
    }
    if (k.source==Source::CoreTemp) {
        const uint64_t delay=noteRead(s.clock,now);
        if (delay!=NoCall) schedule(delay);
        const auto t=thermal(s.target,__atomic_load_n(&s.therm[k.index%MaxCPUs],__ATOMIC_RELAXED),true);
        if (t.valid) sp78(t.celsius,data);
        return;
    }
    const unsigned i=k.index<3?k.index:0;auto &e=s.energy[i];uint32_t idle=0;
    if (__atomic_compare_exchange_n(&s.energyBusy[i],&idle,1,false,__ATOMIC_ACQUIRE,__ATOMIC_RELAXED)) {
        if (energyDue(e,now) && io.read(EnergyMSR[i],raw)) energyStep(e,uint32_t(raw),now,s.unit);
        __atomic_store_n(&s.energyBusy[i],0,__ATOMIC_RELEASE);
    }
    sp96(__atomic_load_n(&e.milliwatts,__ATOMIC_RELAXED),data);
}
// The per-CPU refresh, run on CPU n by the cross-call: one MSR read.
template<class IO> void refreshCore(Shared &s,IO &io,unsigned n) {
    uint64_t value=0;
    if (n<MaxCPUs && io.read(CoreThermMSR,value)) __atomic_store_n(&s.therm[n],value,__ATOMIC_RELAXED);
}
}}
