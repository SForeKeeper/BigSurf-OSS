// SPDX-License-Identifier: MIT
// Pinned Intel DMC/DSB/display registers; source notices in LICENSE.md.
#include "DisplayExclusion.hpp"
namespace BigSurfDisplay {
namespace {
Status read(Registers &r,uint32_t address,uint32_t &out) {
    auto status=r.read32(address,out);return status==Status::Ok && out==UINT32_MAX?Status::IO:status;
}
Status handlers(Registers &r,uint32_t base) {
    for(unsigned i=0;i<8;++i) {
        uint32_t value=0;auto status=read(r,base+0x34+i*4,value);
        if(status!=Status::Ok)return status;
        if(value&0x80000000U)return Status::Unqualified;
    }
    return Status::Ok;
}
}
Status checkUnusedDisplayFirmware(DisplayCoreOwner &core) {
    auto &r=core.registers();uint32_t value=0;Status status;
    if((status=read(r,0x45250,value))!=Status::Ok)return status;
    if(value&0x1111)return Status::Unqualified;
    if((status=handlers(r,0x8f000))!=Status::Ok)return status;
    for(unsigned pipe=0;pipe<4;++pipe)if(core.pipes()&(1U<<pipe)) {
        const auto dmc=0x5f000+pipe*0x400,trans=pipe*0x1000;
        if((status=handlers(r,dmc))!=Status::Ok)return status;
        if((status=read(r,dmc+0x98,value))!=Status::Ok)return status;
        if(value&0x80000000U)return Status::Busy;
        for(unsigned engine=0;engine<3;++engine) {
            if((status=read(r,0x70b08+trans+engine*0x100,value))!=Status::Ok)return status;
            if(value&0x80000001U)return Status::Busy;
        }
    }
    return Status::Ok;
}
Status checkNativeDisplayIsolation(DisplayCoreOwner &core,uint8_t selected,C10Port port) {
    if(selected>1 || (port!=C10Port::A && port!=C10Port::B))return Status::Unsupported;
    if(!(core.pipes()&(1U<<selected)))return Status::NotReady;
    // Only A/B feature banks are qualified for the initial native path.
    if(core.pipes()&~3U)return Status::Unsupported;
    auto status=checkUnusedDisplayFirmware(core);if(status!=Status::Ok)return status;
    auto &r=core.registers();uint32_t caps=0,value=0;
    if((status=read(r,0x41100,caps))!=Status::Ok)return status;
    if(((caps>>28)&3) || ((caps>>26)&3)>1)return Status::Unsupported;
    for(unsigned pipe=0;pipe<4;++pipe)if(core.pipes()&(1U<<pipe)) {
        const auto trans=pipe*0x1000;
        if((status=read(r,0x60400+trans,value))!=Status::Ok)return status;
        if((value&0x80000000U) && pipe!=selected && ((value>>27)&15)==uint32_t(port)+1)
            return Status::Ownership;
        const uint32_t addresses[]={0x60404+trans,0x60800+trans,0x60840+trans,0x60900+trans,0x60940+trans,
            0x600a0+trans,0x60420+trans,0x43208+pipe*0x40,0x78000+pipe*0x200,0x78004+pipe*0x200,
            0x68180+pipe*0x800,0x68280+pipe*0x800};
        const uint32_t masks[]={0x18,0x80000000,0xe0000000,0x80000000,0xf0000000,0xc4000000,0xb8000000,
            0x80000000,0xf8f00000,0xc0008000,0x80000000,0x80000000};
        for(unsigned i=0;i<12;++i) {
            if(i==11 && ((caps>>26)&3)==1)continue;
            if((status=read(r,addresses[i],value))!=Status::Ok)return status;
            if(value&masks[i])return Status::Unsupported;
        }
    }
    return Status::Ok;
}
Status checkPipeInactive(DisplayCoreOwner &core,uint8_t pipe) {
    if(pipe>1 || !(core.pipes()&(1U<<pipe)))return Status::NotReady;
    const auto step=uint32_t(pipe)*0x1000;auto &r=core.registers();uint32_t value=0;Status status;
    if((status=read(r,0x70008+step,value))!=Status::Ok)return status;
    if(value&0xc0000000U)return Status::Busy;
    if((status=read(r,0x60400+step,value))!=Status::Ok)return status;
    if(value&0x80000000U)return Status::Busy;
    return checkPlanesInactive(core,pipe);
}
Status checkPlanesInactive(DisplayCoreOwner &core,uint8_t pipe) {
    if(pipe>1 || !(core.pipes()&(1U<<pipe)))return Status::NotReady;
    const auto step=uint32_t(pipe)*0x1000;auto &r=core.registers();uint32_t value=0;Status status;
    for(unsigned plane=0;plane<5;++plane) {
        if((status=read(r,0x70180+step+plane*0x100,value))!=Status::Ok)return status;
        if(value&0x80000000U)return Status::Busy;
    }
    if((status=read(r,0x70080+step,value))!=Status::Ok)return status;
    return value&0x3f?Status::Busy:Status::Ok;
}
}
