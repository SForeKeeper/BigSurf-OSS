// SPDX-License-Identifier: MIT
#include "CfgStats.hpp"

namespace bsxe {

unsigned cfgBucket(uint64_t ns) {
    if (ns < 10000) return 0;
    if (ns < 100000) return 1;
    if (ns < 1000000) return 2;
    if (ns < 10000000) return 3;
    if (ns < 100000000) return 4;
    return 5;
}

void CfgStats::reset() {
    byteZero(&c_, sizeof c_);
    byteZero(ring_, sizeof ring_);
    slowTotal_ = 0;
    stageReadsBase_ = 0;
    stageMaxNs_ = 0;
    stage_ = 0;
}

bool CfgStats::recordAccess(uint16_t reg, uint8_t width, CfgRw rw, uint64_t ns, const char *tag) {
    if (rw == CfgRw::Read) ++c_.reads;
    else ++c_.writes;
    ++c_.buckets[cfgBucket(ns)];
    if (ns > c_.max_ns) c_.max_ns = ns;
    if (ns > stageMaxNs_) stageMaxNs_ = ns;
    if (ns < kCfgSlowNs) return false;
    ++c_.over_1ms;
    CfgSlowEntry &e = ring_[slowTotal_ % kCfgSlowRing];
    e.reg = reg;
    e.width = width;
    e.rw = rw;
    e.stage = static_cast<uint8_t>(stage_ >= 0 && stage_ <= 255 ? stage_ : 0);
    e.ns = ns;
    copyStr(e.tag, sizeof e.tag, tag ? tag : "");
    ++slowTotal_;
    return true;
}

void CfgStats::setStage(int stage) {
    stage_ = stage;
    stageReadsBase_ = c_.reads;
    stageMaxNs_ = 0;
}

const CfgSlowEntry &CfgStats::slow(unsigned i) const {
    unsigned n = slowCount();
    if (i >= n) i = n ? n - 1 : 0;
    uint64_t first = slowTotal_ < kCfgSlowRing ? 0 : slowTotal_ - kCfgSlowRing;
    return ring_[(first + i) % kCfgSlowRing];
}

CommandWrite commandWriteDecision(uint16_t cached, uint16_t value) {
    const uint16_t guarded = kPciCommandIo | kPciCommandMemory | kPciCommandMaster;
    if ((cached & guarded) & ~value) return CommandWrite::Refuse;
    if (value == cached) return CommandWrite::Drop;
    return CommandWrite::Pass;
}

uint16_t commandWithoutUnbackedIo(uint16_t cached, uint16_t value, bool ioBarAssigned) {
    if (ioBarAssigned || (cached & kPciCommandIo) || !(value & kPciCommandIo)) return value;
    return static_cast<uint16_t>(value & ~kPciCommandIo);
}

uint16_t commandAfterResume(uint16_t readBack, bool ioBarAssigned) {
    uint16_t v = static_cast<uint16_t>(readBack | kPciCommandMemory | kPciCommandMaster);
    if (ioBarAssigned) v = static_cast<uint16_t>(v | kPciCommandIo);
    return v;
}

uint16_t commandAfterSuspend(uint16_t readBack) { return static_cast<uint16_t>(readBack & ~kPciCommandMaster); }

}  // namespace bsxe
