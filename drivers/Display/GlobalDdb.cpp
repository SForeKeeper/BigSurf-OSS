// SPDX-License-Identifier: MIT
#include "GlobalDdb.hpp"

namespace BigSurfDisplay {
namespace {
struct Capture {
    PoweredPipes pipes{};
    uint32_t mbus=0,dbuf[4]{},pipe[4][13]{};
};
Status read(Registers &registers,uint32_t address,uint32_t &out) {
    auto status=registers.read32(address,out);
    return status==Status::Ok && out==0xffffffffU?Status::IO:status;
}
Status capture(Registers &registers,const InheritedPower &power,Capture &out) {
    auto status=power.ready();
    if(status!=Status::Ok) return status;
    status=readPoweredPipes(registers,out.pipes);
    if(status!=Status::Ok) return status;
    if(out.pipes.powered&~power.pipes()) return Status::Ownership;
    if((status=read(registers,0x4438c,out.mbus))!=Status::Ok) return status;
    constexpr uint32_t dbuf[]={0x45008,0x44fe8,0x44300,0x44304};
    for(unsigned i=0;i<4;++i) if((status=read(registers,dbuf[i],out.dbuf[i]))!=Status::Ok) return status;
    constexpr uint32_t offsets[]={0x70008,0x70180,0x70280,0x70380,0x70480,0x70580,0x70080,
        0x7027c,0x7037c,0x7047c,0x7057c,0x7067c,0x7017c};
    for(unsigned pipe=0;pipe<4;++pipe) {
        if(!(out.pipes.powered&(1U<<pipe))) continue;
        for(unsigned i=0;i<13;++i) {
            status=read(registers,offsets[i]+pipe*0x1000,out.pipe[pipe][i]);
            if(status!=Status::Ok) return status;
        }
    }
    return Status::Ok;
}
bool same(const Capture &a,const Capture &b) {
    if(a.pipes.present!=b.pipes.present || a.pipes.powered!=b.pipes.powered || a.mbus!=b.mbus) return false;
    for(unsigned i=0;i<4;++i) {
        if(a.dbuf[i]!=b.dbuf[i]) return false;
        for(unsigned j=0;j<13;++j) if(a.pipe[i][j]!=b.pipe[i][j]) return false;
    }
    return true;
}
Status allocation(uint32_t raw,bool enabled,unsigned offset,unsigned limit,DdbAllocation &out) {
    if(raw&~0x0fff0fffU) return Status::Unsupported; // LNL's 12-bit fields
    DdbAllocation result{};result.enabled=enabled;
    result.relativeStart=uint16_t(raw&4095);result.relativeEnd=uint16_t((raw>>16)&4095);
    if(!result.relativeEnd) {
        if(result.relativeStart || enabled) return Status::Unqualified;
        out=result;return Status::Ok;
    }
    ++result.relativeEnd;
    if(result.relativeStart>=result.relativeEnd || result.relativeEnd>limit) return Status::Unqualified;
    result.physicalStart=uint16_t(offset+result.relativeStart);
    result.physicalEnd=uint16_t(offset+result.relativeEnd);
    out=result;return Status::Ok;
}
}
Status readGlobalDdb(Registers &registers,const InheritedPower &power,GlobalDdb &out) {
    Capture first{},second{};
    auto status=capture(registers,power,first);
    if(status!=Status::Ok) return status;
    status=capture(registers,power,second);
    if(status!=Status::Ok) return status;
    if(!same(first,second)) return busyCheck("ddb-unstable");
    // Recheck both retained power and the set of unowned/off pipes before
    // publishing. A newly powered pipe must not be mistaken for empty DBUF.
    status=power.ready();
    if(status!=Status::Ok) return status;
    PoweredPipes last{};
    status=readPoweredPipes(registers,last);
    if(status!=Status::Ok) return status;
    if(last.present!=first.pipes.present || last.powered!=first.pipes.powered) return busyCheck("ddb-pipes-changed");
    GlobalDdb result{};
    result.presentPipes=first.pipes.present;result.poweredPipes=first.pipes.powered;
    result.mbusControl=first.mbus;result.joined=(first.mbus&0x80000000U)!=0;
    if(bool(first.mbus&0x40000000U)!=result.joined) return Status::Unsupported;
    for(unsigned slice=0;slice<4;++slice) {
        const auto bits=first.dbuf[slice]>>30;
        if(bits==1 || bits==2) return busyCheck("ddb-slice-transition");
        if(bits==3) result.poweredSlices|=uint8_t(1U<<slice);
    }
    for(unsigned pipe=0;pipe<4;++pipe) {
        if(!(result.poweredPipes&(1U<<pipe))) continue;
        const auto bits=first.pipe[pipe][0]>>30;
        if(bits==1 || bits==2) return busyCheck("ddb-pipe-transition");
        if(bits==3) result.activePipes|=uint8_t(1U<<pipe);
    }
    if(!result.activePipes) return Status::NotReady;
    // LNL uses the ADL-P topology: joined buses serve a single A or B pipe.
    // Without joining A/D address S0-S1; B/C address S2-S3, relative to zero.
    if(result.joined) {
        if(result.activePipes!=1 && result.activePipes!=2) return Status::Unsupported;
        const auto selected=(first.mbus>>26)&7;
        if(selected!=7 && selected!=(result.activePipes==1?0U:1U)) return Status::Ownership;
    }
    for(unsigned pipe=0;pipe<4;++pipe) {
        if(!(result.activePipes&(1U<<pipe))) continue;
        const unsigned offset=!result.joined && (pipe==1 || pipe==2)?2048:0;
        const unsigned limit=result.joined?4096:2048;
        for(unsigned plane=0;plane<6;++plane) {
            const bool enabled=plane==5?(first.pipe[pipe][6]&0x27)!=0:(first.pipe[pipe][1+plane]&0x80000000U)!=0;
            auto &current=result.allocations[pipe][plane];
            status=allocation(first.pipe[pipe][7+plane],enabled,offset,limit,current);
            if(status!=Status::Ok) return status;
            if(!current.physicalEnd) continue;
            for(unsigned slice=current.physicalStart/1024;slice<=(current.physicalEnd-1U)/1024;++slice)
                result.usedSlices|=uint8_t(1U<<slice);
            // Check every prior reservation, including disabled plane ranges on
            // active pipes, rather than hiding a possible linked-plane overlap.
            for(unsigned otherPipe=0;otherPipe<=pipe;++otherPipe)
                for(unsigned other=0;other<6;++other) {
                    if(otherPipe==pipe && other>=plane) break;
                    const auto &previous=result.allocations[otherPipe][other];
                    if(previous.physicalEnd && current.physicalStart<previous.physicalEnd &&
                       previous.physicalStart<current.physicalEnd) return Status::Ownership;
                }
        }
    }
    if(result.usedSlices&~result.poweredSlices) return Status::NotReady;
    out=result;return Status::Ok;
}
}
