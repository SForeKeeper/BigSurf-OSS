// SPDX-License-Identifier: MIT
#pragma once
#include <stdint.h>
#include <stddef.h>

namespace BigSurfGpu {
constexpr uint64_t pageSize = 4096;
// LNL reserves the bottom 8 MiB for WOPCM and the range at/above
// GUC_GGTT_TOP for non-GGTT GuC addressing. The GSM is 8 MiB (4 GiB VA).
constexpr uint64_t lnlGgttStart = 0x800000;
constexpr uint64_t lnlGgttEnd = 0xfee00000;
// #46: the whole GGTT VA the GSM maps: 8 MiB of 8-byte PTEs at BAR0 + 0x800000
// (xe_ggtt.c:233 ggtt->size = gsm_size / 8 * XE_PAGE_SIZE, before its clamp to
// GUC_GGTT_TOP for xe's own allocator). Only the firmware's inherited surface
// may lie in [lnlGgttEnd, lnlGgttVaEnd): it is read (PTEs, PLANE_SURF) and
// flipped away from, never allocated, written or cleared. Every allocation and
// PTE write stays below lnlGgttEnd.
constexpr uint64_t lnlGgttVaEnd = 0x100000000;
constexpr unsigned lnlDmaBits = 46;
// tgl_plane_min_alignment(), used for display >=12: a linear GGTT->DPT
// surface requires 512 * 4 KiB alignment (of GPU VA, not CPU physical RAM).
constexpr uint64_t linearDptAlignment = 2ULL * 1024 * 1024;
enum class Result { Ok, Invalid, Exhausted, Conflict, NotReady, Busy, Io, Fault };
struct Span { uint64_t base, bytes; };
bool validPages(Span);
bool contains(Span outer, Span inner);
bool overlaps(Span, Span);
// Lunar Lake system-memory GGTT PTE. The PAT index must refer to a separately
// qualified live PAT entry; this encoder does not initialize PAT registers.
Result systemPte(uint64_t deviceAddress, uint8_t pat, uint64_t &pte);
// Firmware's stolen-memory GGTT PTE, as the Surface's GOP leaves it: DSM offset
// [51:12], DM (bit 1) and present, PAT 0. Used only to verify an inherited
// mapping (xe_initial_plane.c), never to write one.
Result stolenPte(uint64_t stolenOffset, uint64_t &pte);
// Linear, uncompressed DPT only. Output size includes zeroed page padding.
// The owner must keep data pages pinned while any display mapping uses the DPT,
// and publish WC stores before arming scanout. Rotation/tile remapping is absent.
Result linearDptBytes(size_t pageCount, uint64_t &bytes);
Result writeLinearDpt(volatile uint64_t *destination, uint64_t destinationBytes,
                      const uint64_t *devicePages, size_t pageCount, uint8_t pat);

struct Reservation { uint64_t id = 0; Span range{}; };
// External controller serialization is required. Address space starts entirely
// unavailable until initialize() receives a qualified window. Reserve inherited
// mappings before allocating. No operation clears holes or other owners' PTEs.
class AddressSpace final {
public:
    static constexpr size_t capacity = 64;
    Result initialize(Span window);
    Result reserve(Span, Reservation &);
    Result allocate(uint64_t bytes, uint64_t alignment, Reservation &);
    Result release(const Reservation &);
    bool owns(const Reservation &) const;
    bool empty() const;
private:
    Span window_{};
    uint64_t next_ = 1;
    Reservation slots_[capacity]{};
};

// Backend contract: caller holds the global GGTT lock and the required power
// lease. completeUpdate() completes pending-write ordering and all invalidations
// required by THIS backend's consumers. A GPU-execution backend must wait for
// its invalidation acknowledgement. A display-only backend must not claim GuC
// invalidation: its consumer leases remain held until hardware display use ends.
class GgttIo {
public:
    virtual Result readPte(uint64_t gpuAddress, uint64_t &pte) = 0;
    virtual Result writePte(uint64_t gpuAddress, uint64_t pte) = 0;
    virtual Result mediaWriteBarrier() = 0;
    virtual Result completeUpdate() = 0;
protected:
    ~GgttIo() = default;
};
enum class MappingState { Empty, Reserved, Bound, Faulted };
struct Mapping {
    Mapping() = default;
    Mapping(const Mapping &) = delete;
    Mapping &operator=(const Mapping &) = delete;
    Reservation reservation{};
    MappingState state = MappingState::Empty;
    uint32_t users = 0;
};
// Every CPU PTE update, including removal, passes through this writer. Its
// 63-write counter spans calls and mapping boundaries (Wa_22019338487).
class Ggtt final {
public:
    explicit Ggtt(GgttIo &io) : io_(io) {}
    Result initialize(Span window) {
        return contains({lnlGgttStart, lnlGgttEnd - lnlGgttStart}, window)
            ? space_.initialize(window) : Result::Invalid;
    }
    // Production initialization: reserve every nonzero inherited entry in the
    // allocation window. Nothing outside that window is allocated or changed.
    // On incomplete discovery the allocator faults closed, without any writes.
    Result discover(Span window);
    Result protect(Span range, Reservation &out) {
        return faulted_ ? Result::Fault : space_.reserve(range, out);
    }
    Result reserve(uint64_t bytes, uint64_t alignment, Mapping &);
    Result bind(Mapping &, const uint64_t *devicePages, size_t count, uint8_t pat);
    Result retain(Mapping &);
    Result releaseUser(Mapping &);
    Result unbind(Mapping &);
    Result verify(Mapping &, const uint64_t *pages, size_t count, uint8_t pat);
    Result verifyCleared(Mapping &);
    Result discard(Mapping &);
    uint64_t writeCount() const { return totalWrites_; }
    uint64_t barrierCount() const { return totalBarriers_; }
    bool faulted() const { return faulted_; }
private:
    GgttIo &io_;
    AddressSpace space_;
    unsigned writes_ = 0;
    uint64_t totalWrites_ = 0, totalBarriers_ = 0;
    bool faulted_ = false;
    Result write(uint64_t address, uint64_t pte);
    Result fail(Mapping &);
};
}
