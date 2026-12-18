// nvmtl_mem_model.h: how the plugin models GPU memory, decided once when the Vulkan device comes up (#117).
//
// The vendored plugin was written for a discrete card: a Managed buffer is device-local memory plus a host-visible
// shadow that didModifyRange: and synchronizeResource: copy across, hasUnifiedMemory is NO, and memory the soft VRAM
// gate refuses goes to a memory type outside the device-local heap. On an integrated GPU (ANV on Lunar Lake: every
// memory type DEVICE_LOCAL, in one heap of system RAM) all of that is the same RAM:
//  - managed_single: a Managed MTLBuffer is one host-visible allocation, like Shared; with no shadow,
//    didModifyRange: and synchronizeResource: copy nothing. On a discrete GPU NVMTL_MANAGED_SYSMEM (any value) does
//    the same, as before. Comparison: NVMTL_MANAGED_SHADOW=1 or the boot-arg bigsurf-metal-shadow=1 keeps the shadow
//    on an integrated GPU.
//  - unified: hasUnifiedMemory answers YES. Comparison: NVMTL_UNIFIED=0 or the boot-arg bigsurf-metal-unified=0.
//  - spill: with one heap there is no memory to spill to or evict into. A refused device-local allocation is made
//    in the same device-local type (same_heap); a discrete GPU takes the first type without DEVICE_LOCAL, as before.
//  - textures (with unified): a texture's image is the same optimally tiled image in every storage mode (no texture
//    has a CPU-side copy), so on unified memory a Shared or Managed render target is parked and reused like a Private
//    one (nvmtl_mm_tex_parkable), and a Shared texture made from a Shared heap is placed in the heap's own memory
//    (nvmtl_mm_heap_tex_place) instead of a second allocation. Without unified (a discrete GPU, or the comparison
//    switch) both stay Private-only, as before.
//  - ccs (#716): single-sample render targets ask for Xe2's compressed memory type, see nvmtl_mm_decide_ccs.
// Plain C, no Vulkan headers: the constants below are the Vulkan values.

#ifndef NVMTL_MEM_MODEL_H
#define NVMTL_MEM_MODEL_H

#include <stdint.h>
#include <string.h>

#define NVMTL_MM_VK_INTEGRATED_GPU 1u   // VK_PHYSICAL_DEVICE_TYPE_INTEGRATED_GPU
#define NVMTL_MM_VK_VENDOR_INTEL   0x8086u   // VkPhysicalDeviceProperties.vendorID of ANV
#define NVMTL_MM_DEVICE_LOCAL      1u   // VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT
#define NVMTL_MM_SHARED            0u   // MTLStorageModeShared
#define NVMTL_MM_MANAGED           1u   // MTLStorageModeManaged
#define NVMTL_MM_PRIVATE           2u   // MTLStorageModePrivate
#define NVMTL_MM_USAGE_RT          4u   // MTLTextureUsageRenderTarget

typedef struct { int integrated, managed_single, unified, ccs; } nvmtl_mem_model;

// A whole space-separated token of the boot-args string ("a=1" does not match "a=10" or "xa=1").
static inline int nvmtl_mm_boot_has(const char *args, const char *tok)
{
    const size_t n = tok ? strlen(tok) : 0;
    if (!args || !n) return 0;
    for (const char *p = args; (p = strstr(p, tok)) != NULL; p++)
        if ((p == args || p[-1] == ' ' || p[-1] == '\t') && (p[n] == 0 || p[n] == ' ' || p[n] == '\t' || p[n] == '\n')) return 1;
    return 0;
}

// env_*: the environment variables' values (NULL when unset); boot_args: kern.bootargs (NULL when unreadable).
static inline nvmtl_mem_model nvmtl_mm_decide(uint32_t vk_device_type, const char *env_managed_shadow, const char *env_unified,
                                              const char *env_managed_sysmem, const char *boot_args)
{
    nvmtl_mem_model m;
    m.integrated = vk_device_type == NVMTL_MM_VK_INTEGRATED_GPU;
    const int shadow = (env_managed_shadow && env_managed_shadow[0] == '1') || nvmtl_mm_boot_has(boot_args, "bigsurf-metal-shadow=1");
    const int discrete_flag = (env_unified && env_unified[0] == '0') || nvmtl_mm_boot_has(boot_args, "bigsurf-metal-unified=0");
    m.managed_single = env_managed_sysmem != NULL || (m.integrated && !shadow);
    m.unified = m.integrated && !discrete_flag;
    m.ccs = 0;   // nvmtl_mm_decide_ccs, which needs the vendor
    return m;
}

// Xe2 compression (#716). On Lunar Lake ANV on Darwin lists two memory types whose flags are exactly DEVICE_LOCAL
// (Mesa patch 9012, anv_xe_physical_device_init_memory_types): the first is plain memory, the second is bound with
// the compressed PAT entry. Only an image bound to the second keeps its CCS; bound to any other type ANV drops it
// (anv_bind_image_memory, "BO lacks CCS support"). With CCS a render pass's Clear of the whole image is a fast
// clear, which writes the CCS (isl.h ISL_AUX_OP_FAST_CLEAR; 1/512 of the image on Xe2), not the pixels; without it a Clear
// of a 5120x2880 RGBA16Unorm target writes 118 MB. Linux's ANV has only the compressed type for device-local memory
// on Xe2, so there every image that can carry CCS does.
//
// m->ccs: the plugin asks for the compressed type (nvmtl_mm_tex_compressed says for which textures). An Intel
// integrated GPU only: the type is recognised by its position (nvmtl_mm_image_type), which is ANV's layout and no
// other driver's. Comparison: NVMTL_CCS=0 or the boot-arg bigsurf-metal-ccs=0 keeps every image on plain memory.
static inline int nvmtl_mm_decide_ccs(const nvmtl_mem_model *m, uint32_t vk_vendor_id, const char *env_ccs, const char *boot_args)
{
    if (!m->integrated || vk_vendor_id != NVMTL_MM_VK_VENDOR_INTEL) return 0;
    return !((env_ccs && env_ccs[0] == '0') || nvmtl_mm_boot_has(boot_args, "bigsurf-metal-ccs=0"));
}

// A new texture's image asks for compressed memory: a parkable render target (nvmtl_mm_tex_parkable) that is
// single-sample and has no ShaderWrite usage, so it is written by render passes and copies only. Whether a texture
// is parkable, its sample count and its ShaderWrite usage are the same for every texture of one texture park key
// (nvmtl_tex_park.h), so a parked image has the memory its taker would have asked for. Depth textures, textures
// over an IOSurface's pages, heap-placed textures and textures that are no render target never ask: they do not
// reach this decision (the first three have their own allocation paths).
static inline int nvmtl_mm_tex_compressed(const nvmtl_mem_model *m, int parkable, int multisample, int shader_write)
{ return m->ccs && parkable && !multisample && !shader_write; }

// The memory type of an image's own allocation, out of `bits` (the image's memoryTypeBits): the first type with
// DEVICE_LOCAL; or, for want_compressed, the second type in bits whose flags are exactly DEVICE_LOCAL, in the heap
// of the first such type, when bits has one. That is the compressed type and nothing else: ANV leaves it out of
// the bits of an image it cannot compress (anv_image_get_memory_requirements), and its other DEVICE_LOCAL-only
// types (the dynamic-visible copies, for descriptor buffers) are in no image's bits. A driver without the type
// gives the first DEVICE_LOCAL type either way. -1 when bits has no DEVICE_LOCAL type.
static inline int nvmtl_mm_image_type(const uint32_t *type_flags, const uint32_t *type_heaps, uint32_t type_count, uint32_t bits,
                                      int want_compressed)
{
    int first = -1, plain = -1;
    for (uint32_t i = 0; i < type_count && i < 32; i++) {
        if (!(bits & (1u << i)) || !(type_flags[i] & NVMTL_MM_DEVICE_LOCAL)) continue;
        if (first < 0) first = (int)i;
        if (type_flags[i] != NVMTL_MM_DEVICE_LOCAL) continue;
        if (plain < 0) plain = (int)i;
        else if (want_compressed && type_heaps[i] == type_heaps[plain]) return (int)i;
    }
    return first;
}

// The host_visible argument of nvmtl_vk_buffer_create for a new buffer of this storage mode: 2 Shared (pool, park,
// write-combined), 1 a single host-visible Managed allocation (write-combined), 0 device-local (Private, Memoryless,
// and Managed with a shadow).
static inline int nvmtl_mm_buffer_hv(uint32_t storage, const nvmtl_mem_model *m)
{
    if (storage == NVMTL_MM_SHARED) return 2;
    return storage == NVMTL_MM_MANAGED && m->managed_single ? 1 : 0;
}

// A render target of this storage mode and usage takes and leaves its image in the texture park (nvmtl_tex_park.h):
// Private always; Shared and Managed on unified memory. Memoryless and textures that are no render target never.
static inline int nvmtl_mm_tex_parkable(uint32_t storage, uint32_t usage, const nvmtl_mem_model *m)
{
    if (!(usage & NVMTL_MM_USAGE_RT)) return 0;
    return storage == NVMTL_MM_PRIVATE || ((storage == NVMTL_MM_SHARED || storage == NVMTL_MM_MANAGED) && m->unified);
}

// A texture made from an automatic heap is placed in the heap's memory when both are Private, or, on unified memory,
// both Shared (a Shared heap's memory is host-visible device memory, which images bind to like any other type).
static inline int nvmtl_mm_heap_tex_place(uint32_t heap_storage, uint32_t tex_storage, const nvmtl_mem_model *m)
{
    if (heap_storage != tex_storage) return 0;
    return heap_storage == NVMTL_MM_PRIVATE || (heap_storage == NVMTL_MM_SHARED && m->unified);
}

// The memory type for an allocation the soft gate refused device-local memory: with more than one heap the first
// type in bits without DEVICE_LOCAL (system memory), with one heap the first type in bits with DEVICE_LOCAL, which
// is where the refused allocation would have gone (*same_heap = 1). -1 when bits has neither.
static inline int nvmtl_mm_spill_type(const uint32_t *type_flags, uint32_t type_count, uint32_t heap_count, uint32_t bits, int *same_heap)
{
    const int one = heap_count == 1;
    if (same_heap) *same_heap = 0;
    for (uint32_t i = 0; i < type_count && i < 32; i++) {
        if (!(bits & (1u << i))) continue;
        const int dl = (type_flags[i] & NVMTL_MM_DEVICE_LOCAL) != 0;
        if (one ? dl : !dl) { if (same_heap) *same_heap = one; return (int)i; }
    }
    return -1;
}

// recommendedMaxWorkingSetSize. Discrete (and with unified off): the plugin's VRAM formula, `discrete`, which takes
// a card's reserves off the heap budget (1 GB of headroom, 2,655 MB of non-image VRAM, a 92 % fill). On unified
// memory there is no card to reserve for: the figure is what Vulkan says this process can hold in the one heap,
// VK_EXT_memory_budget's heapBudget (ANV: the heap's use plus 90 % of the system RAM still available to it, at most
// the heap), as Metal defines the figure ("how much memory this device can allocate without affecting its runtime
// performance") and as a unified-memory Mac reports a share of RAM. Without a measured budget 70 % of the heap, the
// plugin's unmeasured budget. Never above the heap, never under 1 GB.
static inline uint64_t nvmtl_mm_working_set(const nvmtl_mem_model *m, uint64_t heap, uint64_t budget, int measured, uint64_t discrete)
{
    if (!m->unified) return discrete;
    uint64_t ws = measured && budget ? budget : heap / 10 * 7;
    if (heap && ws > heap) ws = heap;
    return ws > (1ull << 30) ? ws : (1ull << 30);
}
// dedicatedMemorySize: the device-local heap of a discrete card; 0 on unified memory, which has no memory that is
// the GPU's alone.
static inline uint64_t nvmtl_mm_dedicated(const nvmtl_mem_model *m, uint64_t device_local_heap)
{ return m->unified ? 0 : device_local_heap; }

#endif
