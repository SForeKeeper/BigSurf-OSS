// #754 R19: IORegistry serializes on a reader thread, outside the family pipe gate.
// The property owns storage and its lock: a registry reader never follows a pipe/IOSurface pointer.
#pragma once
#include "MarkBoundary.hpp"
#include <IOKit/IOLocks.h>
#include <libkern/c++/OSString.h>
#include <libkern/c++/OSSerialize.h>
class BigSurfMarkReadout : public OSObject {
    OSDeclareDefaultStructors(BigSurfMarkReadout)
    IOSimpleLock *lock_ = nullptr;
    bsaccel::MarkBoundary data_{};
public:
    static constexpr const char *key = "BigSurfAccelFrameMarks";
    static BigSurfMarkReadout *create() {
        auto *p = new BigSurfMarkReadout;
        if (!p) return nullptr;
        if (!p->init() || !(p->lock_ = IOSimpleLockAlloc())) { p->release(); return nullptr; }
        return p;
    }
    void record(bool issued, bool surface, uint32_t id, bool resource, uint64_t dirty, uint64_t tick) {
        IOSimpleLockLock(lock_);
        data_.record(issued, surface, id, resource, dirty, tick);
        IOSimpleLockUnlock(lock_);
    }
    void snapshot(bsaccel::MarkBoundary &out) const {
        IOSimpleLockLock(lock_);
        data_.snapshot(out);
        IOSimpleLockUnlock(lock_);
    }
    bool serialize(OSSerialize *serializer) const override {
        // Read-time allocation only, outside the lock; keep this off the kernel stack.
        struct Read { bsaccel::MarkBoundary data; char text[4096]; };
        auto *r = static_cast<Read *>(IOMallocZero(sizeof(Read)));
        if (!r) return false;
        snapshot(r->data);
        const auto &d = r->data;
        size_t at = 0;
#define BS_MARK_APPEND(...) do { \
    int n = snprintf(r->text + at, sizeof(r->text) - at, __VA_ARGS__); \
    if (n < 0 || size_t(n) >= sizeof(r->text) - at) { IOFree(r, sizeof(Read)); return false; } \
    at += size_t(n); \
} while (0)
#define BS_MARK_U(v) static_cast<unsigned long long>(v)
        BS_MARK_APPEND("v=1 clock=mach_absolute_time transactions=%llu skipped=%llu marked=%llu with_surface=%llu without_surface=%llu "
                       "no_surface_resource=%llu no_surface_no_resource_dirty=%llu no_surface_no_resource_clean=%llu "
                       "dirty_zero=%llu dirty_nonzero=%llu dirty_or=0x%llx first_tick=%llu last_tick=%llu "
                       "capacity=%u rows=%u evicted_ids=%llu evicted_marks=%llu saturated=%u; ",
                       BS_MARK_U(d.transactions), BS_MARK_U(d.skipped), BS_MARK_U(d.marked), BS_MARK_U(d.withSurface),
                       BS_MARK_U(d.withoutSurface), BS_MARK_U(d.noSurfaceResource), BS_MARK_U(d.noSurfaceNoResourceDirty),
                       BS_MARK_U(d.noSurfaceNoResourceClean), BS_MARK_U(d.dirtyZero), BS_MARK_U(d.dirtyNonzero), BS_MARK_U(d.dirtyOr),
                       BS_MARK_U(d.firstTick), BS_MARK_U(d.lastTick), bsaccel::MarkBoundary::capacity, d.count,
                       BS_MARK_U(d.evictedIDs), BS_MARK_U(d.evictedMarks), unsigned(d.saturated));
        for (unsigned i = 0; i < d.count; ++i) {
            const auto &s = d.surfaces[i];
            BS_MARK_APPEND("surface_id=%u marks=%llu first_tick=%llu last_tick=%llu; ", s.id,
                           BS_MARK_U(s.marks), BS_MARK_U(s.firstTick), BS_MARK_U(s.lastTick));
        }
#undef BS_MARK_U
#undef BS_MARK_APPEND
        OSString *text = OSString::withCString(r->text);
        IOFree(r, sizeof(Read));
        if (!text) return false;
        const bool ok = text->serialize(serializer);
        text->release();
        return ok;
    }
    void free() override {
        if (lock_) IOSimpleLockFree(lock_);
        OSObject::free();
    }
};
OSDefineMetaClassAndStructors(BigSurfMarkReadout, OSObject)
