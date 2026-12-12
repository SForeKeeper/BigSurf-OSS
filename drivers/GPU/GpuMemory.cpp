// SPDX-License-Identifier: MIT
#include "GpuMemory.hpp"

namespace BigSurfGpu {
bool validPages(Span s) {
    return s.bytes && !(s.base & (pageSize - 1)) && !(s.bytes & (pageSize - 1)) &&
        s.bytes <= UINT64_MAX - s.base;
}
bool contains(Span a, Span b) {
    return validPages(a) && validPages(b) && b.base >= a.base &&
        b.base - a.base <= a.bytes && b.bytes <= a.bytes - (b.base - a.base);
}
bool overlaps(Span a, Span b) {
    return validPages(a) && validPages(b) && a.base < b.base + b.bytes && b.base < a.base + a.bytes;
}
Result systemPte(uint64_t address, uint8_t pat, uint64_t &pte) {
    // refs/linux xe_gtt_defs.h: address [51:12], PAT [53:52], present bit0;
    // DM bit1 and VFID [11:2] stay clear for native system RAM.
    // PTE encoding has 52 bits, but lnl_desc limits device DMA to 46 bits.
    if (!address || (address & 4095) || address >= (uint64_t(1) << lnlDmaBits) || pat > 3)
        return Result::Invalid;
    pte = address | (uint64_t(pat) << 52) | 1;
    return Result::Ok;
}
Result stolenPte(uint64_t offset, uint64_t &pte) {
    if ((offset & 4095) || offset >= (uint64_t(1) << lnlDmaBits)) return Result::Invalid;
    pte = offset | 2 | 1;
    return Result::Ok;
}
Result linearDptBytes(size_t count, uint64_t &bytes) {
    if (!count || count > (UINT64_MAX - (pageSize-1)) / sizeof(uint64_t))
        return Result::Invalid;
    bytes = (count*sizeof(uint64_t) + pageSize-1) & ~(pageSize-1);
    return Result::Ok;
}
Result writeLinearDpt(volatile uint64_t *destination, uint64_t capacity,
                      const uint64_t *pages, size_t count, uint8_t pat) {
    uint64_t bytes, pte;
    if (!destination || (uintptr_t(destination) & 7) || !pages ||
        linearDptBytes(count,bytes) != Result::Ok || capacity != bytes)
        return Result::Invalid;
    const auto dst=uintptr_t(destination), src=uintptr_t(pages);
    const auto sourceBytes=count*sizeof(uint64_t);
    if(bytes>UINTPTR_MAX-dst || sourceBytes>UINTPTR_MAX-src ||
       (dst<src+sourceBytes && src<dst+bytes)) return Result::Invalid;
    // Never partially rewrite a live table on an invalid DMA-page list.
    for(size_t i=0;i<count;++i)
        if(systemPte(pages[i],pat,pte) != Result::Ok) return Result::Invalid;
    for(size_t i=0;i<count;++i) {
        systemPte(pages[i],pat,pte);
        destination[i] = pte;
    }
    for(uint64_t i=count;i<bytes/sizeof(uint64_t);++i) destination[i]=0;
    return Result::Ok;
}
bool AddressSpace::empty() const {
    for (const auto &slot : slots_) if (slot.id) return false;
    return true;
}
Result AddressSpace::initialize(Span window) {
    if (validPages(window_)) return Result::Busy;
    if (!validPages(window)) return Result::Invalid;
    window_ = window;
    return Result::Ok;
}
Result AddressSpace::reserve(Span range, Reservation &out) {
    if (out.id) return Result::Busy;
    if (!contains(window_, range)) return Result::Invalid;
    size_t free = capacity;
    for (size_t i = 0; i < capacity; ++i) {
        if (!slots_[i].id) { if (free == capacity) free = i; }
        else if (overlaps(slots_[i].range, range)) return Result::Conflict;
    }
    if (free == capacity || next_ == UINT64_MAX) return Result::Exhausted;
    out = {next_++, range}; slots_[free] = out;
    return Result::Ok;
}
Result AddressSpace::allocate(uint64_t bytes, uint64_t alignment, Reservation &out) {
    if (out.id) return Result::Busy;
    if (!validPages(window_) || !bytes || (bytes & 4095) || alignment < pageSize ||
        (alignment & (alignment - 1))) return Result::Invalid;
    uint64_t cursor = window_.base;
    for (size_t attempt = 0; attempt <= capacity; ++attempt) {
        if (cursor > UINT64_MAX - (alignment - 1)) return Result::Exhausted;
        cursor = (cursor + alignment - 1) & ~(alignment - 1);
        Span candidate{cursor, bytes};
        if (!contains(window_, candidate)) return Result::Exhausted;
        uint64_t next = cursor;
        for (const auto &slot : slots_)
            if (slot.id && overlaps(slot.range, candidate) && slot.range.base + slot.range.bytes > next)
                next = slot.range.base + slot.range.bytes;
        if (next == cursor) return reserve(candidate, out);
        cursor = next;
    }
    return Result::Exhausted;
}
bool AddressSpace::owns(const Reservation &r) const {
    if (!r.id) return false;
    for (const auto &slot : slots_)
        if (slot.id == r.id && slot.range.base == r.range.base && slot.range.bytes == r.range.bytes) return true;
    return false;
}
Result AddressSpace::release(const Reservation &r) {
    if (!owns(r)) return Result::Invalid;
    for (auto &slot : slots_) if (slot.id == r.id) { slot = {}; return Result::Ok; }
    return Result::Invalid;
}
Result Ggtt::reserve(uint64_t bytes, uint64_t alignment, Mapping &m) {
    if (faulted_) return Result::Fault;
    if (m.state != MappingState::Empty || m.reservation.id || m.users) return Result::Busy;
    auto result = space_.allocate(bytes, alignment, m.reservation);
    if (result == Result::Ok) m.state = MappingState::Reserved;
    return result;
}
Result Ggtt::discover(Span window) {
    if (faulted_) return Result::Fault;
    auto result=initialize(window);
    if(result!=Result::Ok) return result;
    Span occupied{};
    for(uint64_t address=window.base;address<window.base+window.bytes;address+=pageSize) {
        uint64_t pte;
        if(io_.readPte(address,pte)!=Result::Ok || pte==UINT64_MAX) {
            faulted_=true; return Result::Fault;
        }
        if(pte) {
            // Preserve even entries whose present bit is clear: other firmware
            // metadata is not ours to discard merely because hardware ignores it.
            if(!occupied.bytes) occupied.base=address;
            occupied.bytes+=pageSize;
        }
        if(occupied.bytes && (!pte || address+pageSize==window.base+window.bytes)) {
            Reservation reservation;
            if(space_.reserve(occupied,reservation)!=Result::Ok) {
                faulted_=true; return Result::Fault;
            }
            occupied={};
        }
    }
    return Result::Ok;
}
Result Ggtt::write(uint64_t address, uint64_t pte) {
    if (io_.writePte(address, pte) != Result::Ok) return Result::Io;
    ++totalWrites_;
    if (++writes_ == 63) {
        if (io_.mediaWriteBarrier() != Result::Ok) return Result::Io;
        ++totalBarriers_;
        writes_ = 0;
    }
    return Result::Ok;
}
Result Ggtt::fail(Mapping &m) {
    // The failed write may have reached hardware. Never release this reservation
    // or its backing until explicit recovery proves the GPU cannot reference it.
    faulted_ = true; m.state = MappingState::Faulted;
    return Result::Fault;
}
Result Ggtt::bind(Mapping &m, const uint64_t *pages, size_t count, uint8_t pat) {
    if (faulted_) return Result::Fault;
    if (m.state != MappingState::Reserved || !space_.owns(m.reservation) || m.users || !pages ||
        count != m.reservation.range.bytes / pageSize) return Result::Invalid;
    uint64_t pte;
    // Validate the entire list before making the first hardware change.
    for (size_t i = 0; i < count; ++i)
        if (systemPte(pages[i], pat, pte) != Result::Ok) return Result::Invalid;
    for (size_t i = 0; i < count; ++i) {
        systemPte(pages[i], pat, pte);
        if (write(m.reservation.range.base + i * pageSize, pte) != Result::Ok) return fail(m);
    }
    if (io_.completeUpdate() != Result::Ok) return fail(m);
    m.state = MappingState::Bound;
    return Result::Ok;
}
Result Ggtt::retain(Mapping &m) {
    if (faulted_ || m.state != MappingState::Bound || !space_.owns(m.reservation)) return Result::NotReady;
    if (m.users == UINT32_MAX) return Result::Exhausted;
    ++m.users; return Result::Ok;
}
Result Ggtt::releaseUser(Mapping &m) {
    if (!space_.owns(m.reservation) || !m.users) return Result::Invalid;
    --m.users; return Result::Ok;
}
Result Ggtt::unbind(Mapping &m) {
    if (faulted_) return Result::Fault;
    if (m.state != MappingState::Bound || !space_.owns(m.reservation)) return Result::Invalid;
    if (m.users) return Result::Busy;
    for (uint64_t offset = 0; offset < m.reservation.range.bytes; offset += pageSize)
        if (write(m.reservation.range.base + offset, 0) != Result::Ok) return fail(m);
    if (io_.completeUpdate() != Result::Ok) return fail(m);
    m.state = MappingState::Reserved;
    return Result::Ok;
}
Result Ggtt::verify(Mapping &m, const uint64_t *pages, size_t count, uint8_t pat) {
    if (faulted_) return Result::Fault;
    if (m.state != MappingState::Bound || !space_.owns(m.reservation) || !pages ||
        count != m.reservation.range.bytes/pageSize) return Result::Invalid;
    uint64_t expected, actual;
    for (size_t i=0;i<count;++i)
        if(systemPte(pages[i],pat,expected)!=Result::Ok) return Result::Invalid;
    for (size_t i=0;i<count;++i) {
        systemPte(pages[i],pat,expected);
        if(io_.readPte(m.reservation.range.base+i*pageSize,actual)!=Result::Ok || actual!=expected)
            return fail(m);
    }
    return Result::Ok;
}
Result Ggtt::verifyCleared(Mapping &m) {
    if(faulted_) return Result::Fault;
    if(m.state!=MappingState::Reserved || !space_.owns(m.reservation) || m.users) return Result::Invalid;
    for(uint64_t offset=0;offset<m.reservation.range.bytes;offset+=pageSize) {
        uint64_t actual;
        if(io_.readPte(m.reservation.range.base+offset,actual)!=Result::Ok || actual)
            return fail(m);
    }
    return Result::Ok;
}
Result Ggtt::discard(Mapping &m) {
    if (faulted_) return Result::Fault;
    if (m.state != MappingState::Reserved || m.users) return Result::Busy;
    auto result = space_.release(m.reservation);
    if (result == Result::Ok) { m.reservation = {}; m.state = MappingState::Empty; }
    return result;
}
}
