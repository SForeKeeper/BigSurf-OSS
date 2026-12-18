// SPDX-License-Identifier: MIT
// #107 S2 B3: the nub side of the KMS bridge. Build
// profile disp only; BigSurfXeDrmNub::callPlatformFunction reaches it through BSXE_KMS_NUB_DISPATCH
// (kms/bsxe_kms_nub_hook.h).
//   "bsxeKmsBind"    a = struct BsxeKmsBind *   BadArgument, Unsupported (display not probed), Busy, NoMemory
//   "bsxeKmsUnbind"  a = BsxeKmsBind.head
//   "bsxeKmsTransaction" a = struct BsxeKmsTransaction *   #989 (bsxe_kms.h): NotReady, BadArgument; once xe probed display
// "bsxeScanoutPin" returns a drm_framebuffer reference as pin and gpuAddress 0; "bsxeScanoutUnpin" drops it (a
// framebuffer still on a plane lives until the plane lets go). bsxe_kms_memory_map retains and prepares the
// descriptor, maps each physical run through the shim's DMA layer, and bsxe_kms_memory_unmap undoes it when the
// dma-buf is released.
#include <IOKit/IOLib.h>
#include <IOKit/IOMemoryDescriptor.h>
#include <libkern/libkern.h>
#include <sys/errno.h>
#include "BigSurfXeDrmNub.hpp"
#include "bsxe_kms.h"
#include "bsxe_kms_internal.h"
#include "bsxe_platform.hpp"
#include "bsxe_scanout.h"
#include "kms/bsxe_kms_nub_hook.h"
#include "nmx_xnu.h"

extern "C" void nmx_own_ext(uint64_t pa, uint64_t len, int add);

namespace {

constexpr uint64_t kPage = 4096;
constexpr uint64_t kMaxBytes = 0xfffff000ull;    // xe_ggtt_node_insert takes a u32 size

struct KmsMapping {
    IOMemoryDescriptor *md;    // retained and prepared, or null for a physical range
    uint32_t count, cap;
    bsxe_kms_run *runs;
    void **handles;            // one nmx_xnu_dma_map handle per run (NULL for identity mappings)
};

void freeMapping(KmsMapping *m) {
    for (uint32_t i = 0; i < m->count; ++i) {
        nmx_own_ext(m->runs[i].addr, m->runs[i].bytes, 0);
        nmx_xnu_dma_unmap(m->handles[i]);
    }
    if (m->runs) IOFree(m->runs, sizeof(bsxe_kms_run) * m->cap);
    if (m->handles) IOFree(m->handles, sizeof(void *) * m->cap);
    if (m->md) {
        m->md->complete();
        m->md->release();
    }
    IOFree(m, sizeof(KmsMapping));
}

IOReturn pinResult(int err) {
    switch (err) {
    case 0: return kIOReturnSuccess;
    case -EINVAL: return kIOReturnBadArgument;
    case -ENOMEM: return kIOReturnNoMemory;
    case -ENOSPC: return kIOReturnNoSpace;
    case -ENODEV: return kIOReturnNotReady;
    case -EIO: return kIOReturnDMAError;
    default: return kIOReturnError;
    }
}

IOReturn bindResult(int err) {
    switch (err) {
    case 0: return kIOReturnSuccess;
    case -EINVAL: return kIOReturnBadArgument;
    case -EOPNOTSUPP:
    case -ENODEV: return kIOReturnUnsupported;
    case -EBUSY: return kIOReturnBusy;
    case -ENOMEM: return kIOReturnNoMemory;
    default: return kIOReturnError;
    }
}

}  // namespace

// #676: imports by physical address (no descriptor) whose pages had no ownership record before nmx_own_ext named
// them: [0] imports, [1] the first such page, [2] its class (nmx_own_kind). Counted, not refused.
extern "C" uint64_t bsxe_kmsnub_foreign[3];
uint64_t bsxe_kmsnub_foreign[3];
extern "C" int nmx_own_kind(uint64_t pa);

extern "C" int bsxe_kms_memory_map(void *memory, uint64_t physical, uint64_t bytes, void **cookie,
                                   const struct bsxe_kms_run **runs, uint32_t *count)
{
    bool foreignCounted = false;
    auto *md = static_cast<IOMemoryDescriptor *>(memory);
    if (bytes == 0 || (bytes & (kPage - 1)) || bytes > kMaxBytes) return -EINVAL;
    if (md ? md->getLength() < bytes : (physical == 0 || (physical & (kPage - 1)))) return -EINVAL;
    auto *m = static_cast<KmsMapping *>(IOMalloc(sizeof(KmsMapping)));
    if (!m) return -ENOMEM;
    const uint32_t cap = static_cast<uint32_t>(bytes / kPage);
    *m = {nullptr, 0, cap, static_cast<bsxe_kms_run *>(IOMalloc(sizeof(bsxe_kms_run) * cap)),
          static_cast<void **>(IOMalloc(sizeof(void *) * cap))};
    int err = m->runs && m->handles ? 0 : -ENOMEM;
    if (!err && md) {
        md->retain();
        if (md->prepare() != kIOReturnSuccess) {
            md->release();
            err = -EIO;
        } else {
            m->md = md;
        }
    }
    for (uint64_t offset = 0; err == 0 && offset < bytes;) {
        IOByteCount len = bytes - offset;
        const addr64_t pa = md ? md->getPhysicalSegment(offset, &len, kIOMemoryMapperNone) : physical + offset;
        if (len > bytes - offset) len = bytes - offset;
        if (pa == 0 || len == 0 || (pa & (kPage - 1)) || (len & (kPage - 1))) { err = -EINVAL; break; }
        uint64_t dma = 0;
        if (nmx_xnu_dma_map(bsxe::pciBound(), pa, len, 0 /* 46 bits, bsxe_dma.cpp effectiveMask */, &dma,
                            &m->handles[m->count])) {
            err = -EIO;
            break;
        }
        if (!md && !foreignCounted) {
            for (uint64_t p = 0; p < len; p += kPage) {
                const int kind = nmx_own_kind(pa + p);
                if (kind > 0) continue;
                foreignCounted = true;
                if (__atomic_fetch_add(&bsxe_kmsnub_foreign[0], 1, __ATOMIC_RELAXED) == 0) {
                    bsxe_kmsnub_foreign[1] = pa + p;
                    bsxe_kmsnub_foreign[2] = static_cast<uint64_t>(static_cast<int64_t>(kind));
                }
                break;
            }
        }
        // #676: memory the GPU may name while mapped (the device address is the physical one while no IOMMU is
        // active, and the page layer's ownership checks are off when one is)
        nmx_own_ext(dma, len, 1);
        m->runs[m->count++] = {dma, len};
        offset += len;
    }
    if (err) {
        freeMapping(m);
        return err;
    }
    *cookie = m;
    *runs = m->runs;
    *count = m->count;
    return 0;
}

// #986: the display engine reads a scanned-out page from memory, not through the CPU's caches (Linux xe_bo.c
// xe_ttm_tt_create: "Display scanout is always non-coherent with the CPU cache", so a scanout BO's pages are mapped
// write-combined and xe_gem_create_ioctl refuses a write-back cached scanout BO; i915 clflushes a CPU-written object
// when it pins it to a plane, i915_gem_object_pin_to_display_plane). An image its owner wrote through an ordinary
// kernel mapping (the hardware cursor image, drivers/Display/HardwareCursor.hpp) still has lines in the cache when
// it is imported: every line of the mapping's descriptor is written to memory here, before any plane can show it.
// The owner does not write the image again. A physical range has no CPU writer and nothing to flush.
extern "C" int bsxe_kms_memory_flush(void *cookie)
{
    auto *m = static_cast<KmsMapping *>(cookie);
    if (!m || !m->md) return -EINVAL;
    IOMemoryMap *map = m->md->map(kIOMapAnywhere | kIOMapReadOnly);
    if (!map) return -ENOMEM;
    bsxe::clflushRange(reinterpret_cast<const void *>(map->getVirtualAddress()), map->getLength());
    map->release();
    return 0;
}

extern "C" void bsxe_kms_memory_unmap(void *cookie)
{
    if (cookie) freeMapping(static_cast<KmsMapping *>(cookie));
}

bool bsxe::kmsNubCall(const char *function, void *a, IOReturn *ret)
{
    if (strncmp(function, "bsxeKms", 7) && strncmp(function, "bsxeScanout", 11)) return false;
    if (strcmp(function, "bsxeKmsBind") == 0) {
        auto *b = static_cast<BsxeKmsBind *>(a);
        const int rc = bsxe_kms_bind(b);
        if (b) bsxe_display_head_bind(b->slot, rc);
        *ret = bindResult(rc);
        return true;
    }
    if (strcmp(function, "bsxeKmsUnbind") == 0) {
        if (a) bsxe_kms_unbind(a);
        *ret = a ? kIOReturnSuccess : kIOReturnBadArgument;
        return true;
    }
    if (!bsxe_kms_display_probed()) return false;
    if (strcmp(function, "bsxeKmsTransaction") == 0) {   // #989
        auto *t = static_cast<BsxeKmsTransaction *>(a);
        const int rc = t && t->version == BSXE_KMS_TRANSACTION_VERSION ? bsxe_kms_transaction(t->slot) : -EINVAL;
        *ret = rc == 0 ? kIOReturnSuccess : rc == -ENODEV ? kIOReturnNotReady : kIOReturnBadArgument;
        return true;
    }
    if (strcmp(function, "bsxeScanoutPin") == 0) {
        auto *p = static_cast<BsxeScanoutPin *>(a);
        if (!p || p->version != BSXE_SCANOUT_PIN_VERSION) {
            *ret = kIOReturnBadArgument;
            return true;
        }
        // #128 X5b-1: the framebuffer takes the surface's own format (BigSurfXe-181 made every pin XRGB8888); a
        // FourCC that is not a scanout format is refused before anything is allocated (the accelerator copies)
        if (!bsxe_kms_format_cpp(p->format)) {
            p->pin = nullptr;
            p->gpuAddress = 0;
            *ret = kIOReturnUnsupported;
            return true;
        }
        int err = 0;
        p->pin = bsxe_kms_fb_create(p->memory, p->width, p->height, p->pitch, p->format, &err);
        p->gpuAddress = 0;
        *ret = pinResult(err);
        return true;
    }
    if (strcmp(function, "bsxeScanoutUnpin") == 0) {
        if (a) bsxe_kms_fb_put(static_cast<struct drm_framebuffer *>(a));
        *ret = a ? kIOReturnSuccess : kIOReturnBadArgument;
        return true;
    }
    return false;
}
