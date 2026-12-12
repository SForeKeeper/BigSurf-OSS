// SPDX-License-Identifier: MIT
#include "DisplayIo.hpp"
#include "../GPU/GpuRegisters.hpp"
#ifdef BIGSURF_DISPLAY_IO_HOST
#include "tests/HandoffPorts.hpp"
#else
#include "../GPU/GpuController.hpp"
#endif

namespace BigSurfDisplay {
namespace {
Status convert(BigSurfGpu::Result result) {
    using R=BigSurfGpu::Result;
    switch(result) {
        case R::Ok:return Status::Ok;
        case R::Invalid:return Status::Invalid;
        case R::Conflict:return Status::Ownership;
        case R::Busy:return Status::Busy;
        case R::NotReady:return Status::NotReady;
        default:return Status::IO;
    }
}
}
bool DisplayIo::permits(uint32_t offset) {
    if(offset&3) return false;
    // Display20 core/pipe/DMC block and the remapped C10 A/B registers used by
    // the owned display implementation, plus the four PPS0/1 registers.
    // Do not expose the GGTT at 0x800000 or
    // the GT FORCEWAKE, MCR, reset and submission registers through this port.
    return (offset>=0x40000 && offset<0xa0000) || (offset>=0x16fa00 && offset<0x16fd00) ||
        (offset>=0xc7200 && offset<=0xc720c) || (offset>=0xc7300 && offset<=0xc730c);
}
Status DisplayIo::open() {
    if(access_.io || access_.generation) return Status::Busy;
    auto status=convert(controller_.prepareDisplayRegisters(access_));
    if(status==Status::Ok && !isOpen()) return Status::Ownership;
    return status;
}
Status DisplayIo::close() {
    if(!access_.io && !access_.generation) return Status::Ok;
    auto status=convert(controller_.releaseDisplayRegisters(access_));
    if(status==Status::Ok) access_={};
    return status;
}
Status DisplayIo::read32(uint32_t address,uint32_t &out) {
    if(!isOpen()) return Status::NotReady;
    if(!permits(address)) return Status::Invalid;
    uint32_t value=0;
    auto status=convert(access_.io->read32(address,value));
    if(status==Status::Ok) {out=value;record(address,value);}
    return status;
}
Status DisplayIo::write32(uint32_t address,uint32_t value) {
    if(!isOpen()) return Status::NotReady;
    if(!permits(address)) return Status::Invalid;
    auto status=convert(access_.io->write32(address,value));
    if(status==Status::Ok) record(address|traceWrite,value);
    return status;
}
unsigned DisplayIo::trace(TraceEntry *out,unsigned capacity) const {
    const unsigned held=traced_<traceSize?unsigned(traced_):traceSize;
    const unsigned count=held<capacity?held:capacity;
    // The newest `count` entries, oldest first.
    for(unsigned i=0;i<count;++i) out[i]=trace_[(traced_-count+i)%traceSize];
    return count;
}
void DisplayIo::sleepUs(uint32_t microseconds) {
    if(isOpen()) access_.io->delayUs(microseconds);
}
uint64_t DisplayIo::nowUs() {
    return isOpen()?access_.io->nowUs():0;
}
}
