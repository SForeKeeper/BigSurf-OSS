// SPDX-License-Identifier: MIT
#include "GpuRegisters.hpp"

namespace BigSurfGpu {
namespace {
constexpr uint32_t mediaBase = 0x380000;
constexpr uint32_t gmd = 0xd8c;
constexpr uint32_t wake = 0xa188;
constexpr uint32_t ack = 0xdfc;
constexpr uint32_t readFlush = 0x130030;
constexpr uint32_t gsm = 0x800000;
bool validGt(Gt gt) { return gt == Gt::Primary || gt == Gt::Media; }
uint32_t base(Gt gt) { return gt == Gt::Media ? mediaBase : 0; }
}
Result LnlRegisters::rawRead(uint32_t offset, uint32_t &value) {
    if ((offset & 3) || offset >= 0x400000) return Result::Invalid;
    // Wa_15015404425: four tile-relative dummy writes before EVERY MMIO
    // read, including FORCEWAKE polls. This is unrelated to PCI ECAM reads.
    for (unsigned i=0;i<4;++i)
        if (io_.write32(readFlush, 0) != Result::Ok) return fault();
    if (io_.read32(offset, value) != Result::Ok || value == UINT32_MAX) return fault();
    return Result::Ok;
}
Result LnlRegisters::qualify() {
    if (faulted_) return Result::Fault;
    if (qualified_) return Result::Busy;
    const Gt domains[] = {Gt::Primary, Gt::Media};
    for (auto gt : domains) {
        uint32_t id, state;
        if (rawRead(base(gt)+gmd,id) != Result::Ok) return Result::Fault;
        // Lunar Lake graphics IP is 20.04; media is 20.00. A different release
        // requires its own register/workaround qualification.
        if ((id >> 22) != 20 || ((id >> 14) & 0xff) != (gt == Gt::Primary ? 4U : 0U))
            return Result::Invalid;
        if (rawRead(base(gt)+ack,state) != Result::Ok) return Result::Fault;
        // Do not steal the kernel FORCEWAKE bit from an inherited owner.
        if (state & 1) return Result::Conflict;
    }
    qualified_ = true;
    return Result::Ok;
}
Result LnlRegisters::read32(uint32_t offset, uint32_t &value) {
    if (faulted_) return Result::Fault;
    if (!bothAwake()) return Result::NotReady;
    return rawRead(offset,value);
}
Result LnlRegisters::waitAck(Gt gt, bool awake) {
    auto start = io_.nowUs();
    // Deadline plus iteration bound: a broken/stalled test clock cannot make
    // this loop infinite. Real MMIO loads themselves cannot be timed out here.
    for (unsigned tries=0;tries<=5000;++tries) {
        uint32_t value;
        if (rawRead(base(gt)+ack,value) != Result::Ok) return Result::Fault;
        if (bool(value & 1) == awake) return Result::Ok;
        auto now = io_.nowUs();
        if (now < start || now-start >= 50000) return fault();
        io_.delayUs(10);
    }
    return fault();
}
Result LnlRegisters::acquire(Gt gt) {
    if (!validGt(gt)) return Result::Invalid;
    if (faulted_) return Result::Fault;
    if (!qualified_) return Result::NotReady;
    auto &count = refs_[unsigned(gt)];
    if (count == UINT32_MAX) return Result::Exhausted;
    if (count) { ++count; return Result::Ok; }
    // A failed write may still have reached hardware. Keep a reference on
    // ambiguous failure; never permit teardown to pretend the lease is gone.
    count = 1;
    if (io_.write32(base(gt)+wake,0x10001) != Result::Ok) return fault();
    return waitAck(gt,true);
}
Result LnlRegisters::release(Gt gt) {
    if (!validGt(gt)) return Result::Invalid;
    if (faulted_) return Result::Fault;
    if (!qualified_) return Result::NotReady;
    auto &count = refs_[unsigned(gt)];
    if (!count) return Result::Invalid;
    if (count > 1) { --count; return Result::Ok; }
    if (io_.write32(base(gt)+wake,0x10000) != Result::Ok) return fault();
    if (waitAck(gt,false) != Result::Ok) return Result::Fault;
    count = 0;
    return Result::Ok;
}
const char *patDecisionName(PatDecision decision) {
    switch(decision) {
    case PatDecision::Reuse: return "reuse";
    case PatDecision::Program: return "program-index3";
    case PatDecision::Refuse: return "refuse";
    default: return "none";
    }
}
Result LnlRegisters::prepareScanoutPat(uint8_t &index, bool program) {
    if (!bothAwake()) return faulted_ ? Result::Fault : Result::NotReady;
    patMask_ = 0;
    patDecision_ = PatDecision::None;
    constexpr uint32_t semaphore=0xfd0, selector=0xfd4;
    // Both modes read the primary GT under the steering semaphore with the
    // selector at group0/instance0, so the value read belongs to a defined
    // instance (xe_gt_mcr.c rw_with_mcr_steering). The inspect mode's only
    // writes are this protocol cycle; it never writes a PAT entry.
    auto start=io_.nowUs();
    bool acquired=false;
    for(unsigned tries=0;tries<=10;++tries) {
        uint32_t value;
        if(rawRead(semaphore,value)!=Result::Ok) return Result::Fault;
        if(value&1) { acquired=true; break; }
        auto now=io_.nowUs();
        if(now<start || now-start>=10) break;
        io_.delayUs(1);
    }
    // Never touch the selector or release another client's semaphore on timeout.
    if(!acquired) return Result::Busy;
    Result result=Result::Ok;
    // xe2lpg_instance0_steering_table qualifies 0x4000..0x4aff as group0/
    // instance0. Reads leave multicast enabled, as required by xe_gt_mcr.c,
    // so a write while holding the semaphore is a multicast write.
    if(io_.write32(selector,0x80000000)!=Result::Ok) result=fault();
    // Xe2 L3 UC, L4 UC, no compression, no snooping (xe PAT index3).
    constexpr uint32_t uncached=0x3c,scanout=0x480c;
    uint8_t mask=0;
    uint32_t primary=0,media=0;
    for(unsigned i=0;i<4 && result==Result::Ok;++i) {
        if(rawRead(0x4800+4*i,primary)!=Result::Ok ||
            rawRead(mediaBase+0x4800+4*i,media)!=Result::Ok) result=Result::Fault;
        else if(primary==uncached && media==uncached) mask|=uint8_t(1U<<i);
    }
    // primary/media now hold index 3. Program only an index that reads 0.
    const bool programmable=(!primary || primary==uncached) && (!media || media==uncached);
    if(result==Result::Ok)
        patDecision_=mask ? PatDecision::Reuse : programmable ? PatDecision::Program : PatDecision::Refuse;
    if(program && result==Result::Ok && !mask && programmable) {
        // A failed write may still have landed: it is counted and faults.
        if(!primary) {
            ++patWrites_;
            if(io_.write32(scanout,uncached)!=Result::Ok) result=fault();
        }
        if(result==Result::Ok && !media) {
            ++patWrites_;
            if(io_.write32(mediaBase+scanout,uncached)!=Result::Ok) result=fault();
        }
        if(result==Result::Ok && (rawRead(scanout,primary)!=Result::Ok ||
            rawRead(mediaBase+scanout,media)!=Result::Ok)) result=Result::Fault;
        if(result==Result::Ok) {
            if(primary==uncached && media==uncached) mask=1U<<3;
            else result=Result::Conflict;
        }
    }
    if(io_.write32(semaphore,1)!=Result::Ok) result=fault();
    if(result!=Result::Ok) return result;
    if(!program) {
        if(patDecision_==PatDecision::Program) mask=1U<<3;
        if(!mask) return Result::Ok; // Refuse: reported, no usable index
    }
    if(!mask) return Result::Invalid;
    patMask_=mask;
    for(index=0;index<4;++index) if(mask&(1U<<index)) break;
    return Result::Ok;
}
Result LnlRegisters::writeGgtt(uint64_t address, uint64_t pte) {
    if (!bothAwake()) return faulted_ ? Result::Fault : Result::NotReady;
    if (!contains({lnlGgttStart,lnlGgttEnd-lnlGgttStart},{address,pageSize}))
        return Result::Invalid;
    if (pte) {
        uint64_t encoded;
        auto page = pte & 0x000ffffffffff000ULL;
        auto pat = uint8_t((pte >> 52) & 3);
        if (!(patMask_ & (1U << pat))) return Result::NotReady;
        if (systemPte(page,pat,encoded) != Result::Ok || pte != encoded) return Result::Invalid;
    }
    if (io_.write64(gsm+uint32_t((address/pageSize)*8),pte) != Result::Ok) return fault();
    return Result::Ok;
}
Result LnlRegisters::readGgtt(uint64_t address, uint64_t &pte) {
    if (!bothAwake()) return faulted_ ? Result::Fault : Result::NotReady;
    // Reads cover the whole GSM (#46: an inherited GOP surface above GUC_GGTT_TOP);
    // writeGgtt keeps [lnlGgttStart, lnlGgttEnd).
    if (!contains({lnlGgttStart,lnlGgttVaEnd-lnlGgttStart},{address,pageSize}))
        return Result::Invalid;
    for(unsigned i=0;i<4;++i)
        if(io_.write32(readFlush,0)!=Result::Ok) return fault();
    if(io_.read64(gsm+uint32_t((address/pageSize)*8),pte)!=Result::Ok || pte==UINT64_MAX)
        return fault();
    return Result::Ok;
}
Result LnlRegisters::mediaWriteBarrier() {
    if (!bothAwake()) return faulted_ ? Result::Fault : Result::NotReady;
    // Wa_22019338487, called by the shared GGTT writer after every 63 writes.
    if (io_.write32(mediaBase+gmd,0) != Result::Ok) return fault();
    return Result::Ok;
}
Result LnlRegisters::flushGgttWrites() {
    if (!bothAwake()) return faulted_ ? Result::Fault : Result::NotReady;
    uint32_t unused;
    // xe_ggtt_invalidate() reads VF_CAP_REG before per-GT invalidation.
    // This is a posting barrier, NOT proof of TLB invalidation completion.
    return rawRead(0x1901f8,unused);
}
}
