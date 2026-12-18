// #754 R19: observations at the existing Frame mark boundary, not presentation policy.
#pragma once
#include <stdint.h>
#include <stddef.h>
namespace bsaccel {
struct MarkBoundary {
    static constexpr unsigned capacity = 16;
    struct Surface { uint32_t id; uint64_t marks, firstTick, lastTick; };
    uint64_t transactions, skipped, marked, withSurface, withoutSurface;
    // Disjoint subdivision of withoutSurface. "dirty" means nonzero, not a decoded bit meaning.
    uint64_t noSurfaceResource, noSurfaceNoResourceDirty, noSurfaceNoResourceClean;
    uint64_t dirtyZero, dirtyNonzero, dirtyOr, firstTick, lastTick;
    uint64_t evictedIDs, evictedMarks;
    bool saturated;
    unsigned count;
    Surface surfaces[capacity];

    void add(uint64_t &n, uint64_t by = 1) {
        if (UINT64_MAX - n < by) { n = UINT64_MAX; saturated = true; }
        else n += by;
    }
    // Exactly one bounded search (<=16 row examinations); no retained objects or allocation.
    // Return examinations so production tests can assert the hot-path operation budget.
    unsigned record(bool issued, bool hasSurface, uint32_t id, bool hasResource, uint64_t dirty, uint64_t tick) {
        add(transactions);
        if (!issued) { add(skipped); return 0; }
        if (!marked) firstTick = tick;
        lastTick = tick;
        add(marked);
        add(dirty ? dirtyNonzero : dirtyZero);
        dirtyOr |= dirty;
        if (!hasSurface) {
            add(withoutSurface);
            add(hasResource ? noSurfaceResource : dirty ? noSurfaceNoResourceDirty : noSurfaceNoResourceClean);
            return 0;
        }
        add(withSurface);
        unsigned oldest = 0, examined = 0;
        for (unsigned i = 0; i < count; ++i) {
            ++examined;
            if (surfaces[i].id == id) { add(surfaces[i].marks); surfaces[i].lastTick = tick; return examined; }
            if (surfaces[i].lastTick < surfaces[oldest].lastTick) oldest = i;
        }
        unsigned slot;
        if (count < capacity) slot = count++;
        else { slot = oldest; add(evictedIDs); add(evictedMarks, surfaces[slot].marks); }
        surfaces[slot] = {id, 1, tick, tick};
        return examined;
    }
    // One fixed-size copy under the readout object's lock.
    size_t snapshot(MarkBoundary &out) const { out = *this; return sizeof(*this); }
};
} // namespace bsaccel
