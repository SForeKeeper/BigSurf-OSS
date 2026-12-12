// SPDX-License-Identifier: MIT
#include "LunarClocks.hpp"

namespace BigSurfDisplay {
namespace {
// GMD_ID_DISPLAY, DSSM, DE_PLL_ENABLE, CDCLK_CTL, SQUASH_CTL, MBUS_CTL,
// then the four physical DBUF slice controls (not a linear register array).
constexpr uint32_t addresses[]={0x510a0,0x51004,0x46070,0x46000,0x46008,
                                0x4438c,0x45008,0x44fe8,0x44300,0x44304};
constexpr unsigned count=sizeof(addresses)/sizeof(addresses[0]);
unsigned population(uint16_t bits) {
    unsigned result=0;
    for(;bits;bits>>=1) result+=bits&1;
    return result;
}
}
struct ClockEntry {uint32_t frequency;uint16_t waveform;uint8_t ratio;};
// xe2lpd_cdclk_table, not the older MTL or discrete Xe2 table.
constexpr ClockEntry clockTable[]={
    {153600,0xaaaa,16},{172800,0xad5a,16},{192000,0xb6b6,16},
    {211200,0xdbb6,16},{230400,0xeeee,16},{249600,0xf7de,16},
    {268800,0xfefe,16},{288000,0xfffe,16},{307200,0xffff,16},
    {330000,0xdbb6,25},{360000,0xeeee,25},{390000,0xf7de,25},
    {420000,0xfefe,25},{450000,0xfffe,25},{480000,0xffff,25},
    {487200,0xfefe,29},{522000,0xfffe,29},{556800,0xffff,29},
    {571200,0xfefe,34},{612000,0xfffe,34},{652800,0xffff,34}
};
Status chooseLunarClock(uint32_t minimumKHz,bool joined,uint8_t slices,LunarClocks &out) {
    if(!minimumKHz || !slices || (slices&~15U))return Status::Invalid;
    for(const auto &entry:clockTable)if(entry.frequency>=minimumKHz) {
        LunarClocks result{};
        result.referenceKHz=38400;result.vcoKHz=38400U*entry.ratio;
        result.cdclkKHz=entry.frequency;result.pllRatio=entry.ratio;
        result.cdclkDivider=2;result.squashLength=16;result.squashWaveform=entry.waveform;
        result.mdclkCdclkRatio=uint8_t((result.vcoKHz+result.cdclkKHz-1)/result.cdclkKHz);
        result.joinedMbus=joined;result.dbufSliceMask=slices;
        uint32_t voltage=0;
        if(qualifyLunarClockVoltage(result,voltage)!=Status::Ok)continue;
        out=result;return Status::Ok;
    }
    return Status::Unqualified;
}
Status qualifyLunarClockVoltage(const LunarClocks &clock,uint32_t &out) {
    if(clock.referenceKHz!=38400 || clock.cdclkDivider!=2 ||
       clock.vcoKHz!=38400U*clock.pllRatio) return Status::Unqualified;
    bool found=false;
    for(const auto &entry:clockTable) if(clock.cdclkKHz==entry.frequency && clock.pllRatio==entry.ratio) {
        // Disabled squashing is equivalent only to a full waveform. Ignore
        // dormant waveform bits when disabled, as the hardware readout does.
        found=(!clock.squashLength && entry.waveform==0xffff) ||
            (clock.squashLength==16 && clock.squashWaveform==entry.waveform);
        break;
    }
    if(!found) return Status::Unqualified;
    const auto ratio=(clock.vcoKHz+clock.cdclkKHz-1)/clock.cdclkKHz;
    if(clock.mdclkCdclkRatio!=ratio || ratio*(clock.joinedMbus?2:1)>8)return Status::Unqualified;
    // Display20 uses rplu_calc_voltage_level, not TGL's 326.4MHz level-1 cap.
    out=clock.cdclkKHz<=312000?0:clock.cdclkKHz<=480000?1:clock.cdclkKHz<=556800?2:3;
    return Status::Ok;
}
bool sameLunarClocks(const LunarClocks &a,const LunarClocks &b) {
    return a.referenceKHz==b.referenceKHz && a.vcoKHz==b.vcoKHz && a.cdclkKHz==b.cdclkKHz &&
        a.mdclkCdclkRatio==b.mdclkCdclkRatio && a.dbufSliceMask==b.dbufSliceMask &&
        a.joinedMbus==b.joinedMbus && a.pllRatio==b.pllRatio && a.cdclkDivider==b.cdclkDivider &&
        a.squashLength==b.squashLength && a.squashWaveform==b.squashWaveform;
}
Status readLunarClocks(Registers &registers,const InheritedPower &power,LunarClocks &out) {
    uint32_t words[2][count]{};
    for(unsigned pass=0;pass<2;++pass) {
        auto status=power.ready();
        if(status!=Status::Ok) return status;
        for(unsigned i=0;i<count;++i) {
            status=registers.read32(addresses[i],words[pass][i]);
            if(status!=Status::Ok) return status;
            // Inaccessible MMIO must not decode as a valid high frequency or
            // powered DBUF. Zero is legitimate for some control registers.
            if(words[pass][i]==0xffffffffU) return Status::IO;
            // Check the generation before touching generation-specific fields.
            if(i==0 && (words[pass][0]>>14)!= (20U<<8)) return Status::Unsupported;
        }
    }
    for(unsigned i=0;i<count;++i) if(words[0][i]!=words[1][i]) return busyCheck("clocks-unstable");
    auto status=power.ready();
    if(status!=Status::Ok) return status;
    const auto *w=words[0];
    LunarClocks result{};
    switch((w[1]>>29)&7) {
        case 0: result.referenceKHz=24000;break;
        case 1: result.referenceKHz=19200;break;
        case 2: result.referenceKHz=38400;break;
        default: return Status::Unsupported;
    }
    if((w[2]&0xc0000000U)!=0xc0000000U) return Status::NotReady;
    if(w[2]&0x00c00000U) return busyCheck("cdclk-ack"); // frequency request or ACK
    if(!(w[2]&0xff)) return Status::Unqualified;
    // Normal LNL MDCLK is sourced from the PLL. CD2XCLK is also selected
    // temporarily around PLL disable (Wa_13012396614); do not adopt that path.
    if(!(w[3]&(1U<<25))) return Status::Unsupported;
    result.vcoKHz=result.referenceKHz*(w[2]&0xff);
    result.pllRatio=uint8_t(w[2]);
    constexpr unsigned dividers[]={2,3,4,8};
    unsigned denominator=dividers[(w[3]>>22)&3],pulses=1;
    result.cdclkDivider=uint8_t(denominator);
    if(w[4]&0x80000000U) {
        const unsigned length=((w[4]>>24)&15)+1;
        result.squashLength=uint8_t(length);result.squashWaveform=uint16_t(w[4]);
        pulses=population(uint16_t(w[4])>>(16-length));
        if(!pulses) return Status::Unqualified;
        denominator*=length;
    }
    // Bounds: VCO <= 255*38400 kHz, pulse count <=16, denominator <=128.
    result.cdclkKHz=(result.vcoKHz*pulses+denominator/2)/denominator;
    const auto ratio=(result.vcoKHz+result.cdclkKHz-1)/result.cdclkKHz;
    result.joinedMbus=(w[5]&0x80000000U)!=0;
    const auto tracker=ratio*(result.joinedMbus?2:1);
    // Both LNL fields encode ratio-1 in three bits. Never truncate an
    // unrepresentable ratio or accept the wider Xe3 field on LNL.
    if(ratio>8 || tracker>8 || ((w[5]>>13)&7)+1!=ratio) return Status::Unqualified;
    result.mdclkCdclkRatio=uint8_t(ratio);
    for(unsigned slice=0;slice<4;++slice) {
        const auto control=w[6+slice],powerBits=control>>30;
        if(powerBits==1 || powerBits==2) return busyCheck("dbuf-power-transition");
        if(powerBits==3) {
            if(((control>>16)&7)+1!=tracker) return Status::Unqualified;
            result.dbufSliceMask|=uint8_t(1U<<slice);
        }
    }
    if(!result.dbufSliceMask) return Status::NotReady;
    out=result;
    return Status::Ok;
}
}
