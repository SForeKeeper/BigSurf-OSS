// SPDX-License-Identifier: MIT
#include "LinearWatermarks.hpp"

namespace BigSurfDisplay {
namespace {
uint64_t ceilDiv(uint64_t n,uint64_t d) { return n/d+(n%d!=0); }
uint64_t max(uint64_t a,uint64_t b) { return a>b?a:b; }
LinearWatermark compute(const Mode &mode,uint32_t width,uint32_t latency,uint16_t perLine,
                        uint32_t lineTime,const LinearWatermark &previous,uint16_t allocation) {
    LinearWatermark result{};
    if(!latency) return result;
    const uint64_t pixelKHz=mode.pixelClockHz/1000;
    uint64_t selectedBlocks=0,lines=0;
    if((uint64_t(mode.hTotal)*4<512 && uint64_t(width)*4<512) || latency>=lineTime) {
        lines=ceilDiv(uint64_t(latency)*pixelKHz,uint64_t(mode.hTotal)*1000);
        selectedBlocks=lines*perLine;
    } else {
        // Method 1: latency*pixel_kHz*cpp/(1000*512) + 1. Keeping the
        // rational numerator gives the same integer ceilings as upstream's
        // upward-rounded 16.16 intermediates, without 32-bit overflow.
        const auto numerator=uint64_t(latency)*pixelKHz*4+512000;
        selectedBlocks=ceilDiv(numerator,512000);
        lines=ceilDiv(numerator,uint64_t(512000)*perLine);
    }
    const auto blocks=max(max(selectedBlocks+1,perLine),previous.blocks);
    lines=max(lines,previous.lines);
    const auto minimum=blocks+ceilDiv(blocks,10)+1;
    // LNL has 255-line watermarks, 13-bit block fields, 4096 total DBUF blocks.
    // No truncated value or Xe3 automatic-minimum-allocation bit is emitted.
    if(lines>255 || blocks>8191 || minimum>65535) return result;
    result.blocks=uint16_t(blocks);result.lines=uint8_t(lines);
    result.minDdbBlocks=uint16_t(minimum);result.enabled=minimum<=allocation;
    return result;
}
}
Status readLunarLatencies(Registers &registers,const InheritedPower &power,LunarLatencies &out) {
    uint32_t captured[2][4]{};
    for(unsigned pass=0;pass<2;++pass) {
        auto result=power.ready();
        if(result!=Status::Ok) return result;
        for(unsigned i=0;i<4;++i) {
            result=registers.read32(0x45780+i*4,captured[pass][i]);
            if(result!=Status::Ok) return result;
            if(captured[pass][i]==0xffffffffU) return Status::IO;
        }
    }
    for(unsigned i=0;i<4;++i) if(captured[0][i]!=captured[1][i]) return busyCheck("latency-unstable");
    auto status=power.ready();
    if(status!=Status::Ok) return status;
    LunarLatencies result{};
    for(unsigned level=0;level<6;++level)
        result.microseconds[level]=(captured[0][level/2]>>(16*(level%2)))&0x1fff;
    result.sagvBlockUs=captured[0][3]&0x1fff;
    bool disabled=false;
    for(unsigned level=1;level<6;++level) {
        if(!result.microseconds[level]) disabled=true;
        result.microseconds[level]=disabled?0:uint16_t(max(result.microseconds[level],result.microseconds[level-1]));
    }
    if(!result.microseconds[0]) {
        result.microseconds[0]=6;
        for(unsigned level=1;level<6 && result.microseconds[level];++level)
            result.microseconds[level]+=6;
    }
    out=result;
    return Status::Ok;
}
Status computeLinearWatermarks(const Mode &mode,const LunarLatencies &latency,
                               uint16_t allocation,LinearWatermarks &out,uint32_t planeWidth) {
    auto result=validateMode(mode);
    if(result!=Status::Ok) return result;
    const uint32_t width=planeWidth?planeWidth:mode.width;
    if(width>mode.width) return Status::Invalid;
    if(!allocation || allocation>4096 || !latency.microseconds[0] ||
       latency.sagvBlockUs>8191 || mode.pixelClockHz%1000 || mode.pixelClockHz>2000000000ULL)
        return Status::Invalid;
    bool disabled=false;
    for(unsigned i=0;i<6;++i) {
        if(!latency.microseconds[i]) disabled=true;
        if(latency.microseconds[i]>8197 || (disabled && latency.microseconds[i]) ||
           (i && latency.microseconds[i] && latency.microseconds[i]<latency.microseconds[i-1]))
            return Status::Invalid;
    }
    const uint64_t perLine=ceilDiv(uint64_t(width)*4,512)+1;
    if(perLine>4096) return Status::Unsupported;
    LinearWatermarks plan{};
    plan.blocksPerLine=uint16_t(perLine);
    plan.lineTimeUs=uint32_t(ceilDiv(uint64_t(mode.hTotal)*1000,mode.pixelClockHz/1000));
    LinearWatermark previous{};
    disabled=false;
    for(unsigned level=0;level<6;++level) {
        plan.levels[level]=compute(mode,width,latency.microseconds[level],plan.blocksPerLine,plan.lineTimeUs,previous,allocation);
        if(!plan.levels[level].enabled) disabled=true;
        plan.levels[level].enabled&=!disabled;
        previous=plan.levels[level];
    }
    if(!plan.levels[0].enabled) return Status::Unqualified;
    if(latency.sagvBlockUs) {
        LinearWatermark zero{};
        plan.sagv=compute(mode,width,uint32_t(latency.microseconds[0])+latency.sagvBlockUs,
                          plan.blocksPerLine,plan.lineTimeUs,zero,allocation);
    }
    out=plan;
    return Status::Ok;
}
Status encodeLinearWatermark(const LinearWatermark &level,uint32_t &out) {
    if(!level.enabled) { out=0;return Status::Ok; }
    if(!level.blocks || level.blocks>8191 || !level.lines || level.minDdbBlocks<=level.blocks)
        return Status::Invalid;
    out=0x80000000U|(uint32_t(level.lines)<<14)|level.blocks;
    return Status::Ok;
}
}
