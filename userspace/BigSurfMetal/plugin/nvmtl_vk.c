/*
 * NullMoth NVIDIA driver for macOS
 * Copyright (c) 2026 NullMoth Systems.
 * SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
 */

#include <dlfcn.h>
#include <mach-o/loader.h>
#include <mach-o/nlist.h>
#include <mach/mach.h>
#include <mach/mach_time.h>
#include <mach/mach_vm.h>
#include <unistd.h>
#include <stdio.h>
#include <stdlib.h>
#include <errno.h>
#include <string.h>
#include <stdint.h>
#include <stdatomic.h>
#include <math.h>
#define VK_NO_PROTOTYPES 1
#include <vulkan/vulkan.h>
#include "nvmtl_vk.h"
#include "nvmtl_null_mask.h"
#include "nvmtl_pt_pool.h"
#include "nvmtl_tex_upload.h"
#include "nvmtl_sampler_state.h"
#include "nvmtl_mem_model.h"
#include "nvmtl_shader_route.h"
#include "nvmtl_recover.h"
#include "nvmtl_retire_wait.h"
#include <sys/sysctl.h>
static int g_sampler_anisotropy, g_sampler_mirror_clamp;
static int g_scalar_layout;

void nvlog(const char *fmt, ...);
void nvlog_uncapped(const char *fmt, ...);   /* NVMTLDevice.m: no per-site cap, for lines the caller bounds */
void nvmtl_route_device_lost(const char *what);   /* #105 N4, NVMTLShaderRoute.m: the route counter file's device.lost line */
void nvmtl_route_device_recovered(void);          /* #624, NVMTLShaderRoute.m: device.recovered */
unsigned nvmtl_quarantined_count(void);           /* #624, NVMTLEventSync.m: submission parts retained after a -2 */

static __thread uint32_t g_copy_aspect_override, g_copy_bpp_override;
void nvmtl_vk_copy_aspect_override(uint32_t aspect, uint32_t bpp) { g_copy_aspect_override = aspect; g_copy_bpp_override = bpp; }
static VkImageAspectFlags nvmtl_copy_aspect(const nvk_image *img)
{
    if (g_copy_aspect_override) return (VkImageAspectFlags)g_copy_aspect_override;
    switch (img ? img->fmt : 0) {
    case VK_FORMAT_D16_UNORM: case VK_FORMAT_X8_D24_UNORM_PACK32: case VK_FORMAT_D32_SFLOAT:
    case VK_FORMAT_D16_UNORM_S8_UINT: case VK_FORMAT_D24_UNORM_S8_UINT: case VK_FORMAT_D32_SFLOAT_S8_UINT: return VK_IMAGE_ASPECT_DEPTH_BIT;
    case VK_FORMAT_S8_UINT: return VK_IMAGE_ASPECT_STENCIL_BIT;
    default: return VK_IMAGE_ASPECT_COLOR_BIT;
    }
}
static uint32_t nvmtl_vk_view_layers_of(const nvk_image *img) { return img->mtl_type == 7 ? 1u : (img->layers ? img->layers : 1u); }

static VkImageAspectFlags nvmtl_barrier_aspect(const nvk_image *img)
{
    switch (img ? img->fmt : 0) {
    case VK_FORMAT_D16_UNORM: case VK_FORMAT_X8_D24_UNORM_PACK32: case VK_FORMAT_D32_SFLOAT: return VK_IMAGE_ASPECT_DEPTH_BIT;
    case VK_FORMAT_D16_UNORM_S8_UINT: case VK_FORMAT_D24_UNORM_S8_UINT: case VK_FORMAT_D32_SFLOAT_S8_UINT:
        return VK_IMAGE_ASPECT_DEPTH_BIT | VK_IMAGE_ASPECT_STENCIL_BIT;
    case VK_FORMAT_S8_UINT: return VK_IMAGE_ASPECT_STENCIL_BIT;
    default: return VK_IMAGE_ASPECT_COLOR_BIT;
    }
}

#include <unistd.h>
#include <limits.h>
#include <sys/stat.h>
#include <pthread.h>
static pthread_mutex_t g_gpu_clock_lock = PTHREAD_MUTEX_INITIALIZER;
static inline const char *nvmtl_pick_vk(const char *staged, const char *dev) {
    return access(staged, R_OK) == 0 ? staged : dev;
}
#define NVMTL_LOADER nvmtl_pick_vk("/Library/GPUBundles/nvmtl/libvulkan.dylib", \
                                   "/Library/GPUBundles/nvmtl/libvulkan.dylib")
/*
 * The Vulkan driver under this process's Metal device follows the GPU it runs on: NVK for NVIDIA (the NVAccel
 * accelerator), RADV for AMD and ANV for Intel (NMXAccel, the accelerator for the GPUs NMXGPU drives).
 */
#include <IOKit/IOKitLib.h>
static uint16_t g_vendor;
static uint16_t nvmtl_pci_vendor_of(io_service_t accel)
{
    io_registry_entry_t pci = 0; uint16_t v = 0;
    if (IORegistryEntryGetParentEntry(accel, kIOServicePlane, &pci) != KERN_SUCCESS) return 0;
    CFTypeRef d = IORegistryEntryCreateCFProperty(pci, CFSTR("vendor-id"), kCFAllocatorDefault, 0);
    if (d && CFGetTypeID(d) == CFDataGetTypeID() && CFDataGetLength((CFDataRef)d) >= 2) {
        const UInt8 *b = CFDataGetBytePtr((CFDataRef)d); v = (uint16_t)(b[0] | (b[1] << 8));
    }
    if (d) CFRelease(d);
    IOObjectRelease(pci);
    return v;
}
/* the vendor of the accelerator a Metal device was made on (0 if the port is neither of ours); the first one wins */
uint16_t nvmtl_vk_set_accelerator(mach_port_t accel)
{
    uint16_t v = 0;
    if (accel && IOObjectConformsTo(accel, "BigSurfAccel")) v = 0x8086;
    else if (accel && IOObjectConformsTo(accel, "NMXAccel")) { v = nvmtl_pci_vendor_of(accel); if (v != 0x1002 && v != 0x8086) v = 0; }
    else if (accel && IOObjectConformsTo(accel, "NVAccel")) v = 0x10de;
    if (v && !g_vendor) g_vendor = v;
    return v;
}
/* a process that starts Vulkan before Metal makes a device: NVIDIA when its accelerator runs, else the AMD/Intel one */
uint16_t nvmtl_vk_vendor(void)
{
    if (g_vendor) return g_vendor;
    io_service_t s = IOServiceGetMatchingService(kIOMainPortDefault, IOServiceMatching("BigSurfAccel"));
    if (s) { IOObjectRelease(s); g_vendor = 0x8086; return g_vendor; }
    s = IOServiceGetMatchingService(kIOMainPortDefault, IOServiceMatching("NVAccel"));
    if (s) { IOObjectRelease(s); g_vendor = 0x10de; return g_vendor; }
    s = IOServiceGetMatchingService(kIOMainPortDefault, IOServiceMatching("NMXAccel"));
    uint16_t v = s ? nvmtl_pci_vendor_of(s) : 0;
    if (s) IOObjectRelease(s);
    g_vendor = (v == 0x1002 || v == 0x8086) ? v : 0x8086;
    return g_vendor;
}
static const char *nvmtl_vk_icd_json(void) {
    switch (nvmtl_vk_vendor()) {
    case 0x1002: return "/Library/GPUBundles/nvmtl/radeon_icd.json";
    case 0x8086: return "/Library/GPUBundles/nvmtl/intel_icd.json";
    default:     return "/Library/GPUBundles/nvmtl/nvk_icd.json";
    }
}
#define NVMTL_ICD    nvmtl_vk_icd_json()
static inline const char *nvmtl_icd_lib_path(void) {
    const char *e = getenv("NVMTL_ICD_LIB"); if (e && access(e, R_OK) == 0) return e;
    // BigSurf bundle carries its Intel ICD beside the plugin and translator.
    static char bundled[PATH_MAX];
    Dl_info info;
    if (dladdr((const void *)&nvmtl_icd_lib_path, &info) && info.dli_fname) {
        const char *slash = strrchr(info.dli_fname, '/');
        if (slash && snprintf(bundled, sizeof bundled, "%.*s/libvulkan_intel.dylib",
                              (int)(slash - info.dli_fname), info.dli_fname) < (int)sizeof bundled &&
            access(bundled, R_OK) == 0) return bundled;
    }
    switch (nvmtl_vk_vendor()) {
    case 0x1002: return "/Library/GPUBundles/nvmtl/libvulkan_radeon.dylib";
    case 0x8086: return "/Library/GPUBundles/nvmtl/libvulkan_intel.dylib";
    default:     return "/Library/GPUBundles/nvmtl/libvulkan_nouveau.dylib";
    }
}
#define NVMTL_ICD_LIB nvmtl_icd_lib_path()

static void *g_lib;
static int g_sample_loader_unwrapped;
static VkInstance g_inst; static VkPhysicalDevice g_pdev; static VkDevice g_dev; static VkQueue g_queue;
static int g_host_query_reset, g_occlusion_precise;
static int g_atomic64_buffer, g_atomic64_shared;
static int g_coop_matrix, g_float16, g_vulkan_memory_model, g_vulkan_memory_device_scope, g_storage16, g_uniform_storage16;
static int g_bindless;
static VkPhysicalDeviceMemoryProperties g_memp;
static uint32_t g_qfam = UINT32_MAX;
static uint32_t g_timestamp_bits;
static PFN_vkGetCalibratedTimestampsEXT pvkGetCalibratedTimestampsEXT;
static nvmtl_gpu_clock g_gpu_clock;
static char g_name[256];
static uint8_t g_cache_uuid[VK_UUID_SIZE];
static VkPhysicalDeviceLimits g_lim;
static uint32_t g_sm_count;
static _Atomic int g_state;
static _Atomic long g_slow_submit_ms;
static _Atomic uint64_t g_submit_wait_ns, g_submit_waits;
void nvmtl_vk_submit_wait_stats(uint64_t *total_ns, uint64_t *waits)
{
    if (total_ns) *total_ns = atomic_load(&g_submit_wait_ns);
    if (waits) *waits = atomic_load(&g_submit_waits);
}
static long nvmtl_gpu_wait_budget_ms(void)
{
    static long cached;
    if (cached) return cached;
    const char *e = getenv("NVRM_FLUSH_TIMEOUT_MS");
    long v = e ? atol(e) : 0;
    if (v > 0) { cached = v; return cached; }
    const char *me = getprogname();
    cached = (me && strcmp(me, "WindowServer") == 0) ? 5000 : 60000;
    return cached;
}
static _Atomic size_t g_alloc_bytes;
/* #117: g_alloc_bytes split by where the memory sits (nvmtl_vk.h NVMTL_AB_*); each site that moves g_alloc_bytes moves one bucket. */
static _Atomic uint64_t g_ab[NVMTL_AB_N];
static inline void ab_move(unsigned k, uint64_t add, uint64_t sub) { atomic_fetch_add_explicit(&g_ab[k], add - sub, memory_order_relaxed); }
static inline unsigned ab_buf(const nvk_buffer *b) { return b->imported ? NVMTL_AB_IMPORT : b->ab ? b->ab - 1 : NVMTL_AB_BUF_PRIVATE; }
static inline unsigned ab_img(const nvk_image *i) { return i->ab ? i->ab - 1 : NVMTL_AB_TEX_PRIVATE; }
static inline unsigned ab_heap(const nvk_heap *h) { return h->ab ? h->ab - 1 : NVMTL_AB_HEAP; }
static uint64_t g_buf_made, g_buf_gone, g_img_made;
static _Atomic uint64_t g_img_gone;
static uint64_t g_pool_blocks, g_pool_live, g_pool_bytes;
static _Atomic uint64_t g_img_align, g_sys_align;
void (*nvmtl_purge_report_hook)(const char *why);
static _Atomic uint64_t g_budget_delta;
static int g_budget_stale;
static void nvmtl_vk_budget_charge(uint64_t bytes)
{
    g_budget_delta += (bytes + 65535ull) & ~65535ull;
}
static _Atomic uint64_t g_vram_bytes, g_sys_bytes;
static uint64_t g_spilled;
static nvmtl_mem_model g_mm;   /* #117: set once at device init (nvmtl_mem_model.h) */
/* #123 optimisations, one bit each of bigsurf-metal-opt / NVMTL_OPT (nvmtl_opt.h); read at init, 0 (kit 021) until
   then. Bit 0x01 framebuffer cache, 0x02 widened Clear pass + narrowed clear barrier (fix 2), 0x04 fence reuse
   (fix 4), 0x08 sampler arrays (fix 5, NVMTLObjects.m), 0x10 setRenderPipelineState skip (NVMTLObjects.m). */
#include "nvmtl_opt.h"
#include "nvmtl_gl_native.h"
static uint32_t g_opt;
uint32_t nvmtl_vk_opt(void) { return g_opt; }
/* #405 B1 (bit 0x40): a descriptor set costs only the slots its pipeline reads (nvmtl_snapshot_set_md, nvmtl_address_snapshot,
   nvmtl_vk_cmd_bind_set, the per-stage set layouts in ensure_descriptors_locked) */
static inline int nvmtl_lean(void) { return (g_opt & NVMTL_OPT_SET_LEAN) != 0; }
static inline int nvmtl_tab_push(void) { return (g_opt & NVMTL_OPT_TAB_PUSH) != 0; }
/* #667: the class-masked empty stage set (nvmtl_empty_set.h). g_empty_on: bigsurf-metal-empty / NVMTL_EMPTY was given
   (read at init); g_empty_mask: the classes that take the empty set now; per cell, capable stage draws (elig) and those
   that took it (taken), and how many capable pipelines the cell has named in the log. */
#include "nvmtl_empty_set.h"
static int g_empty_on;
static _Atomic uint32_t g_empty_mask;
static _Atomic uint64_t g_empty_elig[NVMTL_EMPTY_CELLS], g_empty_taken[NVMTL_EMPTY_CELLS];
static _Atomic uint32_t g_empty_named[NVMTL_EMPTY_CELLS];
static nvmtl_early_cfg g_early;   /* #123 early submit (nvmtl_early.h); read at init, mode 0 until then */
const nvmtl_early_cfg *nvmtl_vk_early(void) { return &g_early; }
void nvmtl_vk_probe_note(nvk_cmdbuf *c, const void *at, size_t len)
{
    if (!g_early.mode || !c || !at || !len || c->nprobe >= NVMTL_EARLY_PROBE_MAX) return;
    nvmtl_early_probe *p = (nvmtl_early_probe *)c->probe;
    if (nvmtl_early_probe_known(p, c->nprobe, c->probe_from, (const uint8_t *)at)) return;
    if (c->nprobe == c->capprobe) {
        const unsigned cap = c->capprobe ? c->capprobe * 2 : 64;
        void *grown = realloc(c->probe, cap * sizeof *p);
        if (!grown) return;
        c->probe = grown; c->capprobe = cap; p = (nvmtl_early_probe *)grown;
    }
    nvmtl_early_probe *e = &p[c->nprobe++];
    e->at = (const uint8_t *)at; e->len = len < NVMTL_EARLY_PROBE_BYTES ? (uint32_t)len : NVMTL_EARLY_PROBE_BYTES; e->taken = 0;
}
void nvmtl_vk_probe_take(nvk_cmdbuf *c)
{
    if (!c || c->probe_from >= c->nprobe) return;
    nvmtl_early_probe_take((nvmtl_early_probe *)c->probe, c->probe_from, c->nprobe);
    c->probe_from = c->nprobe;
}
void nvmtl_vk_probe_mark(nvk_cmdbuf *c) { if (c) c->probe_mark = c->nprobe; }
unsigned nvmtl_vk_probe_check(nvk_cmdbuf *c)
{
    if (!c || !c->probe) return 0;
    const unsigned stale = nvmtl_early_probe_stale((const nvmtl_early_probe *)c->probe, c->probe_mark);
    free(c->probe); c->probe = NULL; c->nprobe = c->capprobe = c->probe_from = c->probe_mark = 0;
    return stale;
}
static _Atomic uint64_t g_oc[NVMTL_OC_N];
void nvmtl_vk_op_counts(uint64_t out[NVMTL_OC_N])
{ for (int i = 0; i < NVMTL_OC_N; i++) out[i] = atomic_exchange_explicit(&g_oc[i], 0, memory_order_relaxed); }
void nvmtl_vk_op_note(unsigned which) { if (bs_encode_active() && which < NVMTL_OC_N) atomic_fetch_add_explicit(&g_oc[which], 1, memory_order_relaxed); }
#include "nvmtl_fence_pool.h"
#include "nvmtl_rp_deps.h"
/* The layout a colour image rests in between the commands that use it. It is the layout every sampled-image
   descriptor of a colour view names outside a feedback-loop pass (nvmtl_vk_bindless_put, nvmtl_bl_slot, the per-set
   image infos), because Vulkan requires a sampled image to be in the layout its descriptor was written with, and a
   sampled-image descriptor may not name TRANSFER_SRC_OPTIMAL (that layout is for the source of a transfer command
   only; Vulkan specification, "Image Layouts" and the sampled-image rules of "Descriptor Set Updates"). ANV builds a
   view's sampler surface state from the aux usage of SHADER_READ_ONLY_OPTIMAL (Mesa anv_image_view.c,
   optimal_sampler) and tracks an image's aux state by the layouts barriers and render passes declare
   (anv_layout_to_aux_state), so the two have to be one layout (#455).
   A render pass ends its colour and resolve attachments here and starts a loaded one from here; uploads, mip
   generation and nvmtl_vk_cmd_clear_image leave their image here too. A transfer that reads an image (readback,
   copy or blit source) leaves it in TRANSFER_SRC_OPTIMAL; nvmtl_vk_cmd_begin_pass brings a loaded attachment back.
   An attachment in this layout needs VK_IMAGE_USAGE_SAMPLED_BIT: every colour image the backend creates has it. */
#define NVMTL_COLOUR_REST VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL
#include "nvmtl_feedback.h"
#include "nvmtl_tdr_crumb.h"
_Static_assert(sizeof(((nvk_pipeline *)0)->crumb_fn) == BSXE_TDR_CRUMB_NAME, "crumb name size");
_Static_assert(sizeof(((nvk_cmdbuf *)0)->crumb_fn) == BSXE_TDR_CRUMB_NAME, "crumb name size");
/* #731: the job-timeout breadcrumb (nvmtl_tdr_crumb.h): its buffer, mapping and the command buffers' counter */
static VkBuffer g_crumb_buf; static VkDeviceMemory g_crumb_mem; static struct bsxe_tdr_crumb *g_crumb;
static _Atomic uint32_t g_crumb_seq;
static PFN_vkCmdWriteBufferMarkerAMD pvkCmdWriteBufferMarkerAMD;
void nvmtl_vk_pipeline_name(nvk_pipeline *p, const char *a, const char *b) { if (p) nvmtl_crumb_name(p->crumb_fn, a, b); }
/* the pipeline c now has bound: what its submit's slot records */
static void nvmtl_crumb_bound(nvk_cmdbuf *c, const nvk_pipeline *p, VkPipeline vp, uint32_t kind, const uint32_t l[3],
                              const char *internal)
{
    if (!c->crumb_seq) return;
    c->crumb_pipe = (uint64_t)(uintptr_t)vp; c->crumb_kind = kind;
    for (int d = 0; d < 3; d++) c->crumb_var[d] = l ? l[d] : 0;
    if (c->crumb_p == (const void *)p && p) return;
    c->crumb_p = p;
    memcpy(c->crumb_fn, p ? p->crumb_fn : "", BSXE_TDR_CRUMB_NAME);
    if (!p && internal) nvmtl_crumb_name(c->crumb_fn, internal, NULL);
}
/* #123 fix 4: submit fences are reset after their wait and reused (nvmtl_fence_pool.h), instead of a vkCreateFence
   (drmSyncobjCreate) and vkDestroyFence per submit. The reset runs on the thread that waited. BigSurfXe takes the
   fence's dma_fence when a surface write fence is recorded, not the syncobj, so a later reset or reuse does not
   change what it holds. */
static nvmtl_fpool g_fpool;
static pthread_mutex_t g_fpool_lock = PTHREAD_MUTEX_INITIALIZER;
static uint32_t g_mt_flags[VK_MAX_MEMORY_TYPES];   /* g_memp's property flags, for nvmtl_mm_spill_type */
static uint32_t g_mt_heaps[VK_MAX_MEMORY_TYPES];   /* g_memp's heap indices, for nvmtl_mm_image_type */
/* #117: more than one heap - memory the soft VRAM gate refuses can go somewhere else, and eviction moves bytes out of
   the device-local heap. With one heap (an integrated GPU) neither can free anything. */
static int nvmtl_vk_can_spill(void) { return g_memp.memoryHeapCount > 1; }
static int nvmtl_vk_spill_type(uint32_t bits, int *same_heap)
{ return nvmtl_mm_spill_type(g_mt_flags, g_memp.memoryTypeCount, g_memp.memoryHeapCount, bits, same_heap); }
static int g_budget_ext;
static int g_rt;
#define NVMTL_RT_BUFFER_USAGE (g_rt ? (VK_BUFFER_USAGE_ACCELERATION_STRUCTURE_STORAGE_BIT_KHR | VK_BUFFER_USAGE_ACCELERATION_STRUCTURE_BUILD_INPUT_READ_ONLY_BIT_KHR) : 0)
static PFN_vkCreateAccelerationStructureKHR pvkCreateAccelerationStructureKHR;
static PFN_vkDestroyAccelerationStructureKHR pvkDestroyAccelerationStructureKHR;
static PFN_vkGetAccelerationStructureBuildSizesKHR pvkGetAccelerationStructureBuildSizesKHR;
static PFN_vkCmdBuildAccelerationStructuresKHR pvkCmdBuildAccelerationStructuresKHR;
static PFN_vkGetAccelerationStructureDeviceAddressKHR pvkGetAccelerationStructureDeviceAddressKHR;
static PFN_vkCmdCopyAccelerationStructureKHR pvkCmdCopyAccelerationStructureKHR;
#define NVMTL_VRAM_NONIMAGE (2655ull << 20)
#define NVMTL_VRAM_HEADROOM_DEFAULT (1024ull << 20)
static uint64_t nvmtl_vk_headroom(void)
{
    static long long ovr = -2;
    if (ovr == -2) { const char *e = getenv("NVMTL_VRAM_HEADROOM_MB"); ovr = (e && *e) ? atoll(e) : -1; }
    return ovr >= 0 ? (uint64_t)ovr << 20 : NVMTL_VRAM_HEADROOM_DEFAULT;
}
#define NVMTL_VRAM_HEADROOM nvmtl_vk_headroom()
static int nvmtl_vk_vram_wall(uint64_t want, uint64_t *freev_out, uint64_t *bud_out, uint64_t *used_out, int *measured_out);

static uint64_t g_buf_vram_refused;
static uint64_t g_heap_vram_refused;
static uint64_t g_cmd_begun, g_cmd_submitted, g_cmd_abandoned;
void nvmtl_vk_cmd_counts(uint64_t *begun, uint64_t *submitted, uint64_t *abandoned)
{
    if (begun) *begun = g_cmd_begun; if (submitted) *submitted = g_cmd_submitted; if (abandoned) *abandoned = g_cmd_abandoned;
}
void nvmtl_vk_counts(uint64_t *bm, uint64_t *bg, uint64_t *im, uint64_t *ig, size_t *bytes)
{
    if (bm) *bm = g_buf_made;  if (bg) *bg = g_buf_gone;
    if (im) *im = g_img_made;  if (ig) *ig = g_img_gone;
    if (bytes) *bytes = g_alloc_bytes;
}

#define INSTANCE_FNS(X) X(vkEnumeratePhysicalDevices) X(vkGetPhysicalDeviceProperties) X(vkGetPhysicalDeviceFeatures) \
    X(vkEnumerateDeviceExtensionProperties) X(vkGetPhysicalDeviceQueueFamilyProperties) X(vkGetPhysicalDeviceMemoryProperties) X(vkGetPhysicalDeviceMemoryProperties2) X(vkGetPhysicalDeviceProperties2) X(vkCreateDevice) X(vkGetDeviceProcAddr)
#define DEVICE_FNS(X) X(vkGetDeviceQueue) X(vkCreateBuffer) X(vkGetBufferMemoryRequirements) X(vkAllocateMemory) \
    X(vkBindBufferMemory) X(vkMapMemory) X(vkUnmapMemory) X(vkCreateImage) X(vkGetImageMemoryRequirements) X(vkBindImageMemory) \
    X(vkCreateImageView) X(vkCreateRenderPass) X(vkCreateFramebuffer) X(vkCreateShaderModule) X(vkDestroyShaderModule) X(vkCreatePipelineLayout) X(vkDestroyPipelineLayout) \
    X(vkDestroyPipeline) X(vkDestroyRenderPass) X(vkCreateGraphicsPipelines) X(vkCreateComputePipelines) X(vkCmdDispatch) X(vkCmdPushConstants) X(vkCreateCommandPool) X(vkAllocateCommandBuffers) X(vkBeginCommandBuffer) \
    X(vkCmdBeginRenderPass) X(vkCmdBindPipeline) X(vkCmdDraw) X(vkCmdEndRenderPass) X(vkEndCommandBuffer) \
    X(vkQueueSubmit) X(vkQueueBindSparse) X(vkCreateFence) X(vkWaitForFences) X(vkResetFences) X(vkDestroyFence) X(vkCmdCopyImageToBuffer) X(vkCmdCopyBufferToImage) X(vkCmdCopyBuffer) \
    X(vkCmdPipelineBarrier) X(vkCmdClearColorImage) X(vkCmdClearDepthStencilImage) X(vkDeviceWaitIdle) X(vkFreeCommandBuffers) X(vkCmdSetViewport) X(vkCmdSetScissor) X(vkCmdSetPrimitiveTopology) X(vkCmdSetPrimitiveRestartEnable) X(vkCmdBindVertexBuffers) X(vkCreateDescriptorSetLayout) X(vkCreateDescriptorPool) X(vkAllocateDescriptorSets) X(vkUpdateDescriptorSets) X(vkCmdBindDescriptorSets) X(vkCreateSampler) X(vkDestroySampler) X(vkFreeDescriptorSets) X(vkCmdSetBlendConstants) X(vkCmdSetStencilReference) X(vkCmdSetDepthBias) X(vkCmdFillBuffer) X(vkCmdBindIndexBuffer) X(vkCmdDrawIndexed) X(vkCmdCopyImage) X(vkCmdBlitImage) X(vkGetBufferDeviceAddress) X(vkCmdWriteTimestamp) X(vkCreateQueryPool) X(vkCmdResetQueryPool) X(vkCmdBeginQuery) X(vkCmdEndQuery) X(vkCmdCopyQueryPoolResults) X(vkGetQueryPoolResults) X(vkDestroyQueryPool) X(vkResetQueryPool) X(vkCmdDrawIndirect) X(vkCmdDrawIndexedIndirect) X(vkCmdDispatchIndirect) X(vkCmdSetCullMode) X(vkCmdSetFrontFace) X(vkCmdSetDepthTestEnable) X(vkCmdSetDepthWriteEnable) X(vkCmdSetDepthCompareOp) \
    X(vkDestroyBuffer) X(vkFreeMemory) X(vkDestroyImage) X(vkDestroyImageView) X(vkDestroyFramebuffer) X(vkDestroyCommandPool) \
    X(vkCmdSetStencilTestEnable) X(vkCmdSetStencilOp) X(vkCmdSetStencilCompareMask) X(vkCmdSetStencilWriteMask)
static int g_dyn3;
static int g_coverage_feedback;
/* A successful vkWaitForFences proves the command buffer ran to its end, so no completion witness is recorded (#1045).
   Set for ANV (vendor 0x8086) on the xe kernel driver, the only Intel backend this plugin runs on:
   - Mesa's vk_common_WaitForFences (src/vulkan/runtime/vk_fence.c) calls vk_device_check_status after the wait and
     returns its error; ANV's anv_xe_device_check_status (src/intel/vulkan/xe/anv_device.c) reads each exec queue's
     DRM_XE_EXEC_QUEUE_GET_PROPERTY_BAN and reports VK_ERROR_DEVICE_LOST when one is set.
   - xe signals a job's fence without running it only after it has marked the queue: guc_exec_queue_timedout_job
     (drivers/gpu/drm/xe/xe_guc_submit.c) calls set_exec_queue_banned before xe_sched_job_set_error, and the property
     is guc_exec_queue_reset_status: reset, killed, banned or wedged.
   So a cancelled job fails the wait, which nvmtl_vk_submit_finish treats as a loss. Any other backend keeps the
   witness. */
static int g_fence_completes;

/* The rules are in nvmtl_feedback.h (tests/FeedbackUsageTests.c). */
static int nvmtl_coverage_feedback_format(VkFormat format, uint32_t samples)
{ return nvmtl_feedback_format(g_coverage_feedback, format, samples); }

static VkImageUsageFlags nvmtl_coverage_feedback_usage(const VkImageCreateInfo *image)
{ return nvmtl_feedback_usage(g_coverage_feedback, image); }
static int g_tess;
static int g_indep;
static int g_a2one;
static int g_dual;
static int g_wide;
static PFN_vkCmdSetLineWidth pvkCmdSetLineWidth;
static int g_pstat;
static int g_pipeline_cache_control;
static PFN_vkGetPipelineExecutablePropertiesKHR p_pstat_props;
static PFN_vkGetPipelineExecutableStatisticsKHR p_pstat_stats;
static int g_mutable;
static int g_mutable_layout;
static PFN_vkCreateBufferView pvkCreateBufferView; static PFN_vkDestroyBufferView pvkDestroyBufferView;
static void *g_dummyTexAlias, *g_dummyTexView;
static void nvmtl_spirv_texel_mask(const void *p, size_t n, uint64_t out[4]);
static int g_host_import; static size_t g_host_align;
static int g_linmod;
static PFN_vkGetMemoryHostPointerPropertiesEXT pvkGetMemoryHostPointerPropertiesEXT;
static int g_sample_locations;
#include "nvmtl_sample_depth_contract.h"
static VkResult (*pnvk_sample_depth_contract)(VkDevice, uint32_t *, uint32_t *);
static VkResult (*pnvk_sample_depth_image)(VkDevice, VkImage, uint32_t *);
static uint32_t g_sample_depth_flags, g_sample_depth_counts;
static VkPhysicalDeviceSampleLocationsPropertiesEXT g_sample_props;
static PFN_vkCmdSetSampleLocationsEXT pvkCmdSetSampleLocationsEXT;
static int g_clip;
static int g_topo_any;
static int g_provoke;     /* #971: VK_EXT_provoking_vertex last-vertex mode as dynamic state */
static int g_gl_native;   /* #971: nvmtl_gl_native.h switch */
static PFN_vkCmdSetProvokingVertexModeEXT pvkCmdSetProvokingVertexModeEXT;
static PFN_vkCmdSetPolygonModeEXT pvkCmdSetPolygonModeEXT;
static PFN_vkCmdSetDepthClipEnableEXT pvkCmdSetDepthClipEnableEXT;
static PFN_vkCmdBindVertexBuffers2 pvkCmdBindVertexBuffers2;
static PFN_vkCreateRenderPass2 pvkCreateRenderPass2;
static uint32_t g_dsr_depth_modes, g_dsr_stencil_modes, g_dsr_indep, g_dsr_indep_none;
static void *nvmtl_rp_shape_variant(nvk_pipeline *p, uint32_t load, uint32_t prm, uint32_t keep_col, uint32_t keep_res, uint32_t dmode, uint32_t smode);
#define DECL(f) static PFN_##f p##f;
static PFN_vkGetInstanceProcAddr pvkGetInstanceProcAddr; static PFN_vkCreateInstance pvkCreateInstance;
// Chrome's GPU process (and other sandboxed renderers) may not read sysctl hw.memsize, so the driver's
// sysconf(_SC_PHYS_PAGES) returns -1 there; NVK then fails "Failed to query total system memory", the device never comes
// up and the app has no Metal device (measured 10-12: Chrome on an RTX 5060 had no WebGL with its GPU sandbox on, and
// WebGL on the GPU with it off). The kernel's host_info answers the same number through a Mach call sandboxes allow.
#include "nvmtl_fd_token.h"
static long nvmtl_sysconf(int name)
{
    long v = sysconf(name);
    if (v > 0 || name != _SC_PHYS_PAGES) return v;
    static mach_port_t host;
    if (!host) host = mach_host_self();
    host_basic_info_data_t hi; mach_msg_type_number_t n = HOST_BASIC_INFO_COUNT;
    if (host_info(host, HOST_BASIC_INFO, (host_info_t)&hi, &n) != KERN_SUCCESS || !hi.max_mem) return v;
    long page = getpagesize();
    return page > 0 ? (long)(hi.max_mem / (uint64_t)page) : v;
}
// Point one imported symbol of the image that holds `inside` at `repl` (its lazy and non-lazy pointers). Returns how
// many pointers were changed. The driver's own dylib only: nothing else in the process is touched.
static int nvmtl_rebind_import(const void *inside, const char *symbol, void *repl)
{
    Dl_info di;
    if (!dladdr(inside, &di) || !di.dli_fbase) return -1;
    const struct mach_header_64 *mh = (const struct mach_header_64 *)di.dli_fbase;
    if (mh->magic != MH_MAGIC_64) return -1;
    const struct segment_command_64 *text = NULL, *linkedit = NULL;
    const struct symtab_command *st = NULL; const struct dysymtab_command *dst = NULL;
    const uint8_t *lc = (const uint8_t *)(mh + 1);
    for (uint32_t i = 0; i < mh->ncmds; i++, lc += ((const struct load_command *)lc)->cmdsize) {
        const struct load_command *c = (const struct load_command *)lc;
        if (c->cmd == LC_SEGMENT_64) {
            const struct segment_command_64 *sg = (const struct segment_command_64 *)c;
            if (!strcmp(sg->segname, SEG_TEXT)) text = sg;
            else if (!strcmp(sg->segname, SEG_LINKEDIT)) linkedit = sg;
        } else if (c->cmd == LC_SYMTAB) st = (const struct symtab_command *)c;
        else if (c->cmd == LC_DYSYMTAB) dst = (const struct dysymtab_command *)c;
    }
    if (!text || !linkedit || !st || !dst || !dst->nindirectsyms) return -1;
    const intptr_t slide = (intptr_t)mh - (intptr_t)text->vmaddr;
    const uint8_t *lebase = (const uint8_t *)(slide + linkedit->vmaddr - linkedit->fileoff);
    const struct nlist_64 *syms = (const struct nlist_64 *)(lebase + st->symoff);
    const char *strs = (const char *)(lebase + st->stroff);
    const uint32_t *ind = (const uint32_t *)(lebase + dst->indirectsymoff);
    int changed = 0;
    lc = (const uint8_t *)(mh + 1);
    for (uint32_t i = 0; i < mh->ncmds; i++, lc += ((const struct load_command *)lc)->cmdsize) {
        const struct load_command *c = (const struct load_command *)lc;
        if (c->cmd != LC_SEGMENT_64) continue;
        const struct segment_command_64 *sg = (const struct segment_command_64 *)c;
        if (strncmp(sg->segname, "__DATA", 6)) continue;
        const struct section_64 *sec = (const struct section_64 *)(sg + 1);
        for (uint32_t k = 0; k < sg->nsects; k++, sec++) {
            const uint32_t type = sec->flags & SECTION_TYPE;
            if (type != S_LAZY_SYMBOL_POINTERS && type != S_NON_LAZY_SYMBOL_POINTERS) continue;
            void **slots = (void **)(slide + sec->addr);
            for (uint64_t e = 0; e < sec->size / sizeof(void *); e++) {
                if ((uint64_t)sec->reserved1 + e >= dst->nindirectsyms) break;   // a malformed table ends the section
                const uint32_t si = ind[sec->reserved1 + e];
                if (si == INDIRECT_SYMBOL_ABS || si == INDIRECT_SYMBOL_LOCAL || (si & INDIRECT_SYMBOL_ABS) || si >= st->nsyms) continue;
                if (syms[si].n_un.n_strx >= st->strsize) continue;
                if (strcmp(strs + syms[si].n_un.n_strx, symbol)) continue;
                vm_address_t page = (vm_address_t)&slots[e] & ~(vm_address_t)(getpagesize() - 1);
                // __DATA_CONST is read-only after binding: open the one page, write, close it again
                if (vm_protect(mach_task_self(), page, getpagesize(), 0, VM_PROT_READ | VM_PROT_WRITE | VM_PROT_COPY) != KERN_SUCCESS) continue;
                slots[e] = repl;
                if (!strcmp(sg->segname, "__DATA_CONST")) vm_protect(mach_task_self(), page, getpagesize(), 0, VM_PROT_READ);
                changed++;
            }
        }
    }
    return changed;
}

INSTANCE_FNS(DECL) DEVICE_FNS(DECL)
#undef DECL
#define LOAD_I(f) do { p##f = (PFN_##f)pvkGetInstanceProcAddr(g_inst, #f); if (!p##f) { nvlog("vk: missing %s", #f); return -1; } } while (0);
#define LOAD_D(f) do { p##f = (PFN_##f)pvkGetDeviceProcAddr(g_dev, #f);   if (!p##f) { nvlog("vk: missing %s", #f); return -1; } } while (0);

_Static_assert(sizeof(VkBuffer) == sizeof(void *) && _Alignof(VkBuffer) == _Alignof(void *), "VkBuffer bridge ABI");
static VkResult nvmtl_opaque_CreateBuffer(VkDevice dev, const VkBufferCreateInfo *info, const VkAllocationCallbacks *allocator, void **out)
{
    VkBuffer handle = VK_NULL_HANDLE;
    VkResult result = pvkCreateBuffer(dev, info, allocator, &handle);
    if (result == VK_SUCCESS) *out = handle;
    return result;
}
_Static_assert(sizeof(VkDeviceMemory) == sizeof(void *) && _Alignof(VkDeviceMemory) == _Alignof(void *), "VkDeviceMemory bridge ABI");
static VkResult nvmtl_opaque_AllocateMemory(VkDevice dev, const VkMemoryAllocateInfo *info, const VkAllocationCallbacks *allocator, void **out)
{
    VkDeviceMemory handle = VK_NULL_HANDLE;
    VkResult result = pvkAllocateMemory(dev, info, allocator, &handle);
    if (result == VK_SUCCESS) *out = handle;
    return result;
}
_Static_assert(sizeof(VkImage) == sizeof(void *) && _Alignof(VkImage) == _Alignof(void *), "VkImage bridge ABI");
static VkImageCreateFlags nvmtl_sample_depth_flags(const VkImageCreateInfo *info)
{
    if (!g_sample_locations || info->samples <= VK_SAMPLE_COUNT_1_BIT || info->tiling != VK_IMAGE_TILING_OPTIMAL ||
        !(info->usage & VK_IMAGE_USAGE_DEPTH_STENCIL_ATTACHMENT_BIT)) return info->flags;
    switch (info->format) {
    case VK_FORMAT_D16_UNORM: case VK_FORMAT_X8_D24_UNORM_PACK32: case VK_FORMAT_D32_SFLOAT:
    case VK_FORMAT_D16_UNORM_S8_UINT: case VK_FORMAT_D24_UNORM_S8_UINT: case VK_FORMAT_D32_SFLOAT_S8_UINT:
        return info->flags | VK_IMAGE_CREATE_SAMPLE_LOCATIONS_COMPATIBLE_DEPTH_BIT_EXT;
    default: return info->flags;
    }
}
static VkResult nvmtl_typed_CreateImage(VkDevice dev, const VkImageCreateInfo *info, const VkAllocationCallbacks *allocator, VkImage *out)
{
    if (!info || !out) return VK_ERROR_UNKNOWN;
    VkImageCreateInfo adjusted = *info;
    adjusted.flags = nvmtl_sample_depth_flags(info);
    adjusted.usage = nvmtl_coverage_feedback_usage(info);
    VkImage handle = VK_NULL_HANDLE;
    VkResult result = pvkCreateImage(dev, &adjusted, allocator, &handle);
    if (result != VK_SUCCESS) return result;
    if (g_sample_locations &&
        (adjusted.flags & VK_IMAGE_CREATE_SAMPLE_LOCATIONS_COMPATIBLE_DEPTH_BIT_EXT)) {
        uint32_t flags = 0;
        result = pnvk_sample_depth_image ? pnvk_sample_depth_image(dev, handle, &flags) : VK_ERROR_FEATURE_NOT_PRESENT;
        if (result != VK_SUCCESS || (flags & NVMTL_SAMPLE_DEPTH_CONTRACT_REQUIRED) != NVMTL_SAMPLE_DEPTH_CONTRACT_REQUIRED) {
            pvkDestroyImage(dev, handle, allocator);
            return result != VK_SUCCESS ? result : VK_ERROR_FEATURE_NOT_PRESENT;
        }
    }
    *out = handle;
    return VK_SUCCESS;
}
static VkResult nvmtl_opaque_CreateImage(VkDevice dev, const VkImageCreateInfo *info, const VkAllocationCallbacks *allocator, void **out)
{
    VkImage handle = VK_NULL_HANDLE;
    VkResult result = nvmtl_typed_CreateImage(dev, info, allocator, &handle);
    if (result == VK_SUCCESS) *out = handle;
    return result;
}
_Static_assert(sizeof(VkImageView) == sizeof(void *) && _Alignof(VkImageView) == _Alignof(void *), "VkImageView bridge ABI");
static VkResult nvmtl_opaque_CreateImageView(VkDevice dev, const VkImageViewCreateInfo *info, const VkAllocationCallbacks *allocator, void **out)
{
    VkImageView handle = VK_NULL_HANDLE;
    VkResult result = pvkCreateImageView(dev, info, allocator, &handle);
    if (result == VK_SUCCESS) *out = handle;
    return result;
}
_Static_assert(sizeof(VkPipelineLayout) == sizeof(void *) && _Alignof(VkPipelineLayout) == _Alignof(void *), "VkPipelineLayout bridge ABI");
static VkResult nvmtl_opaque_CreatePipelineLayout(VkDevice dev, const VkPipelineLayoutCreateInfo *info, const VkAllocationCallbacks *allocator, void **out)
{
    VkPipelineLayout handle = VK_NULL_HANDLE;
    VkResult result = pvkCreatePipelineLayout(dev, info, allocator, &handle);
    if (result == VK_SUCCESS) *out = handle;
    return result;
}
_Static_assert(sizeof(VkCommandPool) == sizeof(void *) && _Alignof(VkCommandPool) == _Alignof(void *), "VkCommandPool bridge ABI");
static VkResult nvmtl_opaque_CreateCommandPool(VkDevice dev, const VkCommandPoolCreateInfo *info, const VkAllocationCallbacks *allocator, void **out)
{
    VkCommandPool handle = VK_NULL_HANDLE;
    VkResult result = pvkCreateCommandPool(dev, info, allocator, &handle);
    if (result == VK_SUCCESS) *out = handle;
    return result;
}
static VkResult nvmtl_opaque_CreateGraphicsPipelines(VkDevice dev, VkPipelineCache cache, uint32_t count, const VkGraphicsPipelineCreateInfo *info, const VkAllocationCallbacks *allocator, void **out)
{
    if (count != 1) return VK_ERROR_INITIALIZATION_FAILED;
    VkPipeline handle = VK_NULL_HANDLE;
    VkGraphicsPipelineCreateInfo pinfo;
    if (g_pstat) { pinfo = *info; pinfo.flags |= VK_PIPELINE_CREATE_CAPTURE_STATISTICS_BIT_KHR; info = &pinfo; }
    const uint64_t t0 = clock_gettime_nsec_np(CLOCK_UPTIME_RAW); const uint64_t c0 = NVMTL_CPU_NS();
    VkResult result = pvkCreateGraphicsPipelines(dev, cache, count, info, allocator, &handle);
    bs_trace_compile(NVMTL_CL_PIPE, -1, clock_gettime_nsec_np(CLOCK_UPTIME_RAW) - t0, NULL, c0);
    if (result == VK_SUCCESS) { *out = handle; bs_init_first_pipeline(); }
    else if (handle) pvkDestroyPipeline(dev, handle, allocator);
    return result;
}
int nvmtl_vk_pipeline_stats(void *pipe, char *out, size_t n)
{
    if (!n) return -1; out[0] = 0;
    if (!g_pstat || !pipe || !p_pstat_props || !p_pstat_stats) return -1;
    VkPipelineInfoKHR pi = { VK_STRUCTURE_TYPE_PIPELINE_INFO_KHR, NULL, (VkPipeline)pipe };
    uint32_t ne = 0; if (p_pstat_props(g_dev, &pi, &ne, NULL) != VK_SUCCESS || !ne) return -1;
    VkPipelineExecutablePropertiesKHR ep[4]; if (ne > 4) ne = 4;
    for (uint32_t i = 0; i < ne; i++) ep[i] = (VkPipelineExecutablePropertiesKHR){ VK_STRUCTURE_TYPE_PIPELINE_EXECUTABLE_PROPERTIES_KHR };
    if (p_pstat_props(g_dev, &pi, &ne, ep) < 0) return -1;
    static const char *lname[] = { "Instruction count", "Static cycle count", "Max warps/SM", "Number of GPRs", "Spills to memory",
                                   "Fills from memory", "Spills to reg", "Fills from reg", "Code size", "SLM size" };
    static const char *sname[] = { "instr", "cyc", "warps", "gpr", "spillM", "fillM", "spillR", "fillR", "code", "slm" };
    size_t w = 0;
    for (uint32_t e = 0; e < ne && w + 1 < n; e++) {
        int k = snprintf(out + w, n - w, "%s%s:", e ? " | " : "", ep[e].name); if (k > 0) w += (size_t)k < n - w ? (size_t)k : n - w - 1;
        VkPipelineExecutableInfoKHR ei = { VK_STRUCTURE_TYPE_PIPELINE_EXECUTABLE_INFO_KHR, NULL, (VkPipeline)pipe, e };
        VkPipelineExecutableStatisticKHR st[16]; uint32_t ns = 16;
        for (uint32_t i = 0; i < ns; i++) st[i] = (VkPipelineExecutableStatisticKHR){ VK_STRUCTURE_TYPE_PIPELINE_EXECUTABLE_STATISTIC_KHR };
        if (p_pstat_stats(g_dev, &ei, &ns, st) < 0) continue;
        for (uint32_t i = 0; i < ns && w + 1 < n; i++) {
            const char *nm = st[i].name; for (unsigned j = 0; j < sizeof lname / sizeof *lname; j++) if (!strcmp(nm, lname[j])) { nm = sname[j]; break; }
            unsigned long long v = st[i].format == VK_PIPELINE_EXECUTABLE_STATISTIC_FORMAT_INT64_KHR ? (unsigned long long)st[i].value.i64
                                 : st[i].format == VK_PIPELINE_EXECUTABLE_STATISTIC_FORMAT_FLOAT64_KHR ? (unsigned long long)st[i].value.f64
                                 : st[i].format == VK_PIPELINE_EXECUTABLE_STATISTIC_FORMAT_BOOL32_KHR ? (unsigned long long)st[i].value.b32 : st[i].value.u64;
            k = snprintf(out + w, n - w, " %s %llu", nm, v); if (k > 0) w += (size_t)k < n - w ? (size_t)k : n - w - 1;
        }
    }
    return 0;
}
static VkResult nvmtl_opaque_CreateComputePipelines(VkDevice dev, VkPipelineCache cache, uint32_t count, const VkComputePipelineCreateInfo *info, const VkAllocationCallbacks *allocator, void **out)
{
    if (count != 1) return VK_ERROR_INITIALIZATION_FAILED;
    VkPipeline handle = VK_NULL_HANDLE;
    const uint64_t t0 = clock_gettime_nsec_np(CLOCK_UPTIME_RAW); const uint64_t c0 = NVMTL_CPU_NS();
    VkResult result = pvkCreateComputePipelines(dev, cache, count, info, allocator, &handle);
    bs_trace_compile(NVMTL_CL_PIPE, -1, clock_gettime_nsec_np(CLOCK_UPTIME_RAW) - t0, NULL, c0);
    if (result == VK_SUCCESS) { *out = handle; bs_init_first_pipeline(); }
    else if (handle) pvkDestroyPipeline(dev, handle, allocator);
    return result;
}
_Static_assert(sizeof(VkPipeline) == sizeof(void *) && _Alignof(VkPipeline) == _Alignof(void *), "VkPipeline bridge ABI");
_Static_assert(sizeof(VkCommandBuffer) == sizeof(void *) && _Alignof(VkCommandBuffer) == _Alignof(void *), "VkCommandBuffer bridge ABI");
static VkResult nvmtl_opaque_AllocateCommandBuffers(VkDevice dev, const VkCommandBufferAllocateInfo *info, void **out)
{
    if (info->commandBufferCount != 1) return VK_ERROR_INITIALIZATION_FAILED;
    VkCommandBuffer handle = VK_NULL_HANDLE;
    VkResult result = pvkAllocateCommandBuffers(dev, info, &handle);
    if (result == VK_SUCCESS) *out = handle;
    return result;
}

#define VKCK(x, what) do { VkResult r_ = (x); if (r_ != VK_SUCCESS) { nvlog("vk: %s -> %d", what, r_); return -1; } } while (0)
#include <fcntl.h>
typedef struct { uint32_t version, surfaceID, plane, pad; uint64_t size_B; } nvmtl_vram_rec;
static void (*pnvk_stage_import)(const nvmtl_vram_rec *);
static uint32_t (*pnvk_surface_dirty)(VkDevice, uint32_t, uint32_t);
static int (*pnvk_sparse)(void);
static VkResult (*pbs_surface_write_fence)(VkDevice, VkFence, uint32_t);
static VkResult (*pbs_replace_queues)(VkDevice);   /* #624: Mesa patch 9008; NULL in a userland before 017 */
static void (*pbs_exec_enomem_once)(VkDevice, VkBool32);   /* #1055: Mesa patch 9014; NULL in a userland without it */
static void (*pbs_trim_slab_spares)(VkDevice);
static int g_exec_enomem_once;   /* the export was called on g_dev: the submit path recovers from ENOMEM itself */
static int g_qsparse, g_sparse;
static int g_extfd;

int nvmtl_vk_format_block(uint32_t f, uint32_t *bw, uint32_t *bh, uint32_t *block_bytes)
{
    if (f >= 131 && f <= 146) { *bw = *bh = 4; *block_bytes = (f <= 134 || f == 139 || f == 140) ? 8 : 16; return 1; }
    *bw = *bh = 1; *block_bytes = 0; return 0;
}
static inline uint32_t nvmtl_blocks(uint32_t v, uint32_t b) { return b > 1 ? (v + b - 1) / b : v; }

static int nvmtl_spirv_bands_ok(const void *p, size_t n, const char *what);
static int nvmtl_spirv_ok(const void *p, size_t n, const char *what)
{
    if (!p || n < 20 || (n & 3u)) {
        nvlog("vk: %s is not SPIR-V (%zu bytes) — refusing to build a pipeline from it", what, n);
        return 0;
    }
    uint32_t magic = ((const uint32_t *)p)[0];
    if (magic != 0x07230203u) {
        nvlog("vk: %s is not SPIR-V (first word 0x%08x, %zu bytes) — refusing to build a pipeline from it",
              what, magic, n);
        return 0;
    }
    if (!(g_atomic64_buffer && g_atomic64_shared)) {
        const uint32_t *w = p;
        size_t words = n / sizeof *w;
        for (size_t i = 5; i < words; ) {
            uint32_t count = w[i] >> 16, op = w[i] & 0xffffu;
            if (!count || count > words - i) return 0;
            if (op == 17 && count == 2 && w[i + 1] == 12) {
                nvlog("vk: %s requires integer atomic64 features unavailable on this device", what);
                return 0;
            }
            i += count;
        }
    }
    {
        const uint32_t *w = p; size_t words = n / sizeof *w;
        for (size_t i = 5; i < words; ) {
            uint32_t count = w[i] >> 16, op = w[i] & 0xffffu;
            if (!count || count > words - i) return 0;
            if (op == 17 && count == 2) {
                uint32_t cap = w[i + 1];
                int supported = cap == 9 ? g_float16 : cap == 4433 ? g_storage16 : cap == 4434 ? g_uniform_storage16 :
                                cap == 5345 ? g_vulkan_memory_model : cap == 5346 ? g_vulkan_memory_device_scope :
                                cap == 6022 ? g_coop_matrix : 1;
                if (!supported) { nvlog("vk: %s requires unavailable enabled capability %u", what, cap); return 0; }
            }
            i += count;
        }
    }
    return nvmtl_spirv_bands_ok(p, n, what);
}

#define NVMTL_VKMSG_SITES    128
#define NVMTL_VKMSG_VERBATIM 8
#define NVMTL_VKMSG_EVERY    4096
static struct { uint64_t key, n; } g_vkmsg_sites[NVMTL_VKMSG_SITES];
static uint64_t g_vkmsg_over;
static int g_vkmsg_want;
static VkDebugUtilsMessengerEXT g_vkmsg;
static pthread_mutex_t g_vkmsg_lock = PTHREAD_MUTEX_INITIALIZER;
static uint64_t nvmtl_vkmsg_key(const char *id, const char *m)
{
    uint64_t h = 1469598103934665603ull; int dig = 0;
    for (const char *s = id; *s; s++) { h ^= (unsigned char)*s; h *= 1099511628211ull; }
    h ^= 0xff; h *= 1099511628211ull;
    for (const char *s = m; *s; s++) {
        int d = *s >= '0' && *s <= '9'; if (d && dig) continue; dig = d;
        h ^= d ? (unsigned char)'#' : (unsigned char)*s; h *= 1099511628211ull;
    }
    return h ? h : 1;
}
static int nvmtl_vkmsg_budget(uint64_t key, uint64_t *rep, int *full)
{
    *rep = 0; *full = 0; uint64_t n; int i = 0;
    pthread_mutex_lock(&g_vkmsg_lock);
    for (; i < NVMTL_VKMSG_SITES; i++) {
        if (g_vkmsg_sites[i].key == key) break;
        if (!g_vkmsg_sites[i].key) { g_vkmsg_sites[i].key = key; break; }
    }
    if (i < NVMTL_VKMSG_SITES) n = ++g_vkmsg_sites[i].n; else { n = ++g_vkmsg_over; *full = 1; }
    pthread_mutex_unlock(&g_vkmsg_lock);
    if (n <= NVMTL_VKMSG_VERBATIM) return 1;
    if (n % NVMTL_VKMSG_EVERY == 0) { *rep = n; return 1; }
    return 0;
}
static VkBool32 VKAPI_PTR nvmtl_vkmsg_cb(VkDebugUtilsMessageSeverityFlagBitsEXT sev, VkDebugUtilsMessageTypeFlagsEXT type,
                                         const VkDebugUtilsMessengerCallbackDataEXT *d, void *user)
{
    (void)type; (void)user;
    const char *id = d && d->pMessageIdName ? d->pMessageIdName : "?", *m = d && d->pMessage ? d->pMessage : "(no message)";
    uint64_t rep; int full;
    if (!nvmtl_vkmsg_budget(nvmtl_vkmsg_key(id, m), &rep, &full)) return VK_FALSE;
    const char *b = strrchr(id, '/'); b = b ? b + 1 : id;
    char t[600]; snprintf(t, sizeof t, "nvk-reason: %s %s: %s", (sev & VK_DEBUG_UTILS_MESSAGE_SEVERITY_ERROR_BIT_EXT) ? "E" : "W", b, m);
    for (char *c = t; *c; c++) if ((unsigned char)*c < 0x20) *c = ' ';
    extern const char *nvmtl_log_path(void);
    FILE *f = fopen(nvmtl_log_path(), "a");
    if (f) {
        if (rep) fprintf(f, "pid %d NVMTL: %s   [logged %llu times now%s]\n", getpid(), t, (unsigned long long)rep, full ? ", table full" : "");
        else     fprintf(f, "pid %d NVMTL: %s%s\n", getpid(), t, full ? "   [table full]" : "");
        fclose(f);
    }
    return VK_FALSE;
}
static int nvmtl_vkmsg_off_by_env(void) { const char *e = getenv("NVMTL_NVK_MESSAGES"); return e && !strcmp(e, "0"); }
static int nvmtl_vkmsg_listed(void)
{
    if (nvmtl_vkmsg_off_by_env()) return 0;
    PFN_vkEnumerateInstanceExtensionProperties en =
        (PFN_vkEnumerateInstanceExtensionProperties)pvkGetInstanceProcAddr(NULL, "vkEnumerateInstanceExtensionProperties");
    uint32_t n = 0; if (!en || en(NULL, &n, NULL) != VK_SUCCESS || !n) return 0;
    VkExtensionProperties *p = calloc(n, sizeof *p); if (!p) return 0;
    int hit = 0; VkResult r = en(NULL, &n, p);
    if (r == VK_SUCCESS || r == VK_INCOMPLETE)
        for (uint32_t i = 0; i < n; i++) if (!strcmp(p[i].extensionName, VK_EXT_DEBUG_UTILS_EXTENSION_NAME)) hit = 1;
    free(p); return hit;
}

static int nvmtl_sample_loader_diagnostic(void)
{
    if (pnvk_sample_depth_contract || pnvk_sample_depth_image) return 0;
    const char *layers = getenv("VK_INSTANCE_LAYERS");
    if (!layers || strcmp(layers, "VK_LAYER_KHRONOS_validation") ||
        getenv("VK_LOADER_LAYERS_ENABLE") || getenv("VK_LOADER_LAYERS_ALLOW") ||
        getenv("VK_LOADER_LAYERS_DISABLE")) return 0;
    PFN_vkEnumerateInstanceLayerProperties enlayer =
        (PFN_vkEnumerateInstanceLayerProperties)pvkGetInstanceProcAddr(NULL, "vkEnumerateInstanceLayerProperties");
    PFN_vkEnumerateInstanceExtensionProperties enext =
        (PFN_vkEnumerateInstanceExtensionProperties)pvkGetInstanceProcAddr(NULL, "vkEnumerateInstanceExtensionProperties");
    uint32_t n = 0;
    if (!enlayer || !enext || enlayer(&n, NULL) != VK_SUCCESS || n != 1) return 0;
    VkLayerProperties layer;
    if (enlayer(&n, &layer) != VK_SUCCESS || n != 1 ||
        strcmp(layer.layerName, "VK_LAYER_KHRONOS_validation")) return 0;
    n = 0;
    if (enext(layer.layerName, &n, NULL) != VK_SUCCESS || !n || n > 128) return 0;
    VkExtensionProperties *ext = calloc(n, sizeof *ext);
    if (!ext) return 0;
    int settings = 0, validation = 0;
    VkResult r = enext(layer.layerName, &n, ext);
    if (r == VK_SUCCESS) for (uint32_t i = 0; i < n; ++i) {
        settings |= !strcmp(ext[i].extensionName, VK_EXT_LAYER_SETTINGS_EXTENSION_NAME);
        validation |= !strcmp(ext[i].extensionName, VK_EXT_VALIDATION_FEATURES_EXTENSION_NAME);
    }
    free(ext); return settings && validation;
}
static VkResult nvmtl_vkmsg_create_instance(VkInstanceCreateInfo *ici)
{
    VkInstanceCreateInfo original = *ici;
    const char *ext[16]; uint32_t count = original.enabledExtensionCount;
    if (count > 13) return pvkCreateInstance(ici, NULL, &g_inst);
    for (uint32_t i = 0; i < count; ++i) ext[i] = original.ppEnabledExtensionNames[i];
    g_vkmsg_want = nvmtl_vkmsg_listed();
    const uint32_t diagnostic_count = count;
    if (g_vkmsg_want) ext[count++] = VK_EXT_DEBUG_UTILS_EXTENSION_NAME;
    g_sample_loader_unwrapped = !original.enabledLayerCount && nvmtl_sample_loader_diagnostic();
    VkBool32 wrap = VK_FALSE;
    VkLayerSettingEXT setting = { "VK_LAYER_KHRONOS_validation", "unique_handles",
        VK_LAYER_SETTING_TYPE_BOOL32_EXT, 1, &wrap };
    VkValidationFeatureEnableEXT sync = VK_VALIDATION_FEATURE_ENABLE_SYNCHRONIZATION_VALIDATION_EXT;
    VkValidationFeaturesEXT validation = { VK_STRUCTURE_TYPE_VALIDATION_FEATURES_EXT,
        original.pNext, 1, &sync, 0, NULL };
    VkLayerSettingsCreateInfoEXT settings = { VK_STRUCTURE_TYPE_LAYER_SETTINGS_CREATE_INFO_EXT,
        &validation, 1, &setting };
    const char *layer = "VK_LAYER_KHRONOS_validation";
    if (g_sample_loader_unwrapped) {
        ext[count++] = VK_EXT_LAYER_SETTINGS_EXTENSION_NAME;
        ext[count++] = VK_EXT_VALIDATION_FEATURES_EXTENSION_NAME;
        ici->pNext = &settings; ici->enabledLayerCount = 1; ici->ppEnabledLayerNames = &layer;
    }
    ici->enabledExtensionCount = count; ici->ppEnabledExtensionNames = count ? ext : NULL;
    VkResult r = pvkCreateInstance(ici, NULL, &g_inst);
    if (r != VK_SUCCESS && g_vkmsg_want) {

        for (uint32_t i = diagnostic_count; i + 1 < count; ++i) ext[i] = ext[i + 1];
        --count; g_vkmsg_want = 0;
        ici->enabledExtensionCount = count; ici->ppEnabledExtensionNames = count ? ext : NULL;
        r = pvkCreateInstance(ici, NULL, &g_inst);
    }
    if (r != VK_SUCCESS) g_sample_loader_unwrapped = 0;
    *ici = original;
    return r;
}
static void nvmtl_vkmsg_arm(void)
{
    if (!g_vkmsg_want) {
        nvlog("vk: NVK messages OFF: %s", nvmtl_vkmsg_off_by_env() ? "NVMTL_NVK_MESSAGES=0" : "the instance has no VK_EXT_debug_utils");
        return;
    }
    PFN_vkCreateDebugUtilsMessengerEXT c = (PFN_vkCreateDebugUtilsMessengerEXT)pvkGetInstanceProcAddr(g_inst, "vkCreateDebugUtilsMessengerEXT");
    VkDebugUtilsMessengerCreateInfoEXT mi = { VK_STRUCTURE_TYPE_DEBUG_UTILS_MESSENGER_CREATE_INFO_EXT, NULL, 0,
        VK_DEBUG_UTILS_MESSAGE_SEVERITY_WARNING_BIT_EXT | VK_DEBUG_UTILS_MESSAGE_SEVERITY_ERROR_BIT_EXT,
        VK_DEBUG_UTILS_MESSAGE_TYPE_GENERAL_BIT_EXT | VK_DEBUG_UTILS_MESSAGE_TYPE_VALIDATION_BIT_EXT | VK_DEBUG_UTILS_MESSAGE_TYPE_PERFORMANCE_BIT_EXT,
        nvmtl_vkmsg_cb, NULL };
    VkResult r = c ? c(g_inst, &mi, NULL, &g_vkmsg) : VK_ERROR_EXTENSION_NOT_PRESENT;
    if (r != VK_SUCCESS) { g_vkmsg = VK_NULL_HANDLE; nvlog("vk: NVK messages OFF: vkCreateDebugUtilsMessengerEXT %s %d", c ? "returned" : "is missing,", r); return; }
    nvlog("vk: NVK messages ON: its own warnings and errors land here as \"nvk-reason:\"");
    const char *e = getenv("NVMTL_NVK_MESSAGES");
    if (e && !strcmp(e, "probe")) {
        PFN_vkSubmitDebugUtilsMessageEXT s = (PFN_vkSubmitDebugUtilsMessageEXT)pvkGetInstanceProcAddr(g_inst, "vkSubmitDebugUtilsMessageEXT");
        VkDebugUtilsMessengerCallbackDataEXT cd = { VK_STRUCTURE_TYPE_DEBUG_UTILS_MESSENGER_CALLBACK_DATA_EXT, NULL, 0,
            "apps-vkmsg/probe:1", 0, "probe delivered by the ICD", 0, NULL, 0, NULL, 0, NULL };
        if (s) s(g_inst, VK_DEBUG_UTILS_MESSAGE_SEVERITY_WARNING_BIT_EXT, VK_DEBUG_UTILS_MESSAGE_TYPE_GENERAL_BIT_EXT, &cd);
        else nvlog("vk: NVK messages probe: vkSubmitDebugUtilsMessageEXT is missing");
    }
}

/* R3: BigSurfInit's parts; the start of the part being timed (nvmtl_vk_initialize, then the first ensure_descriptors). */
static uint64_t g_init_t;
static void nvmtl_init_mark(unsigned phase) { const uint64_t now = bs_init_now(); bs_init_phase(phase, now - g_init_t); g_init_t = now; }
static int memtype(uint32_t bits, VkMemoryPropertyFlags want);
/* Once, with the device up: the buffer (host-visible, coherent, with a device address), named to BigSurfXe on a DRM
   file of our own (libdrm's drmNmxOpen, which ANV opens its node with; the kernel keys the name by process). Without
   VK_AMD_buffer_marker, the memory, the address or the ioctl there is no breadcrumb and nothing else changes. */
static void nvmtl_crumb_setup(int have_marker)
{
    const char *what = "VK_AMD_buffer_marker absent";
    if (have_marker) pvkCmdWriteBufferMarkerAMD = (PFN_vkCmdWriteBufferMarkerAMD)pvkGetDeviceProcAddr(g_dev, "vkCmdWriteBufferMarkerAMD");
    int (*nmx_open)(const char *, int) = (int (*)(const char *, int))dlsym(RTLD_DEFAULT, "drmNmxOpen");
    int (*nmx_ioctl)(int, unsigned long, void *) = (int (*)(int, unsigned long, void *))dlsym(RTLD_DEFAULT, "drmNmxIoctl");
    int (*nmx_close)(int) = (int (*)(int))dlsym(RTLD_DEFAULT, "drmNmxClose");
    VkBuffer buf = VK_NULL_HANDLE; VkDeviceMemory mem = VK_NULL_HANDLE; void *map = NULL; uint64_t va = 0;
    int err = 0;
    if (!pvkCmdWriteBufferMarkerAMD) goto out;
    what = "libdrm's drmNmxOpen/Ioctl/Close not loaded";
    if (!nmx_open || !nmx_ioctl || !nmx_close) goto out;
    what = "buffer";
    VkBufferCreateInfo bci = { VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO, NULL, 0, sizeof(struct bsxe_tdr_crumb),
        VK_BUFFER_USAGE_TRANSFER_DST_BIT | VK_BUFFER_USAGE_SHADER_DEVICE_ADDRESS_BIT, VK_SHARING_MODE_EXCLUSIVE, 0, NULL };
    if (pvkCreateBuffer(g_dev, &bci, NULL, &buf) != VK_SUCCESS) goto out;
    VkMemoryRequirements mr; pvkGetBufferMemoryRequirements(g_dev, buf, &mr);
    const int mt = memtype(mr.memoryTypeBits, VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT);
    VkMemoryAllocateFlagsInfo fi = { VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_FLAGS_INFO, NULL, VK_MEMORY_ALLOCATE_DEVICE_ADDRESS_BIT, 0 };
    VkMemoryAllocateInfo mai = { VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO, &fi, mr.size, (uint32_t)mt };
    what = "memory";
    if (mt < 0 || pvkAllocateMemory(g_dev, &mai, NULL, &mem) != VK_SUCCESS) goto out;
    if (pvkBindBufferMemory(g_dev, buf, mem, 0) != VK_SUCCESS || pvkMapMemory(g_dev, mem, 0, VK_WHOLE_SIZE, 0, &map) != VK_SUCCESS) goto out;
    nvmtl_crumb_init((struct bsxe_tdr_crumb *)map);
    VkBufferDeviceAddressInfo ai = { VK_STRUCTURE_TYPE_BUFFER_DEVICE_ADDRESS_INFO, NULL, buf };
    what = "device address";
    if (!pvkGetBufferDeviceAddress || !(va = pvkGetBufferDeviceAddress(g_dev, &ai))) goto out;
    what = "BSXE_DRM_IOCTL_TDR_CRUMB";
    const int fd = nmx_open("/dev/dri/renderD128", O_RDWR | O_CLOEXEC);
    if (fd < 0) { err = errno; what = "drmNmxOpen"; goto out; }
    struct bsxe_tdr_crumb_register reg = { va, sizeof(struct bsxe_tdr_crumb), 0 };
    const int rc = nmx_ioctl(fd, BSXE_DRM_IOCTL_TDR_CRUMB, &reg);
    err = rc ? errno : 0;
    nmx_close(fd);
    if (rc) goto out;
    g_crumb_buf = buf; g_crumb_mem = mem; g_crumb = (struct bsxe_tdr_crumb *)map;
    nvlog("vk: job-timeout breadcrumb at GPU 0x%llx (%zu bytes), named to BigSurfXe", (unsigned long long)va, sizeof(struct bsxe_tdr_crumb));
    return;
out:
    if (map) pvkUnmapMemory(g_dev, mem);
    if (mem) pvkFreeMemory(g_dev, mem, NULL);
    if (buf) pvkDestroyBuffer(g_dev, buf, NULL);
    pvkCmdWriteBufferMarkerAMD = NULL;
    nvlog("vk: no job-timeout breadcrumb: %s failed%s%s", what, err ? " - " : "", err ? strerror(err) : "");
}
static int nvmtl_vk_initialize(void)
{
    if (g_state) return g_state == 1 ? 0 : -1;
    g_state = -1;
    if (!getenv("NVRM_FLUSH_TIMEOUT_MS")) {
        char budget[32]; snprintf(budget, sizeof budget, "%ld", nvmtl_gpu_wait_budget_ms());
        setenv("NVRM_FLUSH_TIMEOUT_MS", budget, 1);
        nvlog("vk: GPU wait budget %s ms for %s (WindowServer keeps 5000 - a frozen desktop is worse than a dropped frame)", budget, getprogname());
    }
    if (!getenv("MESA_SHADER_CACHE_DIR") && !getenv("XDG_CACHE_HOME") && !getenv("NVMTL_NO_MESA_CACHE_DIR")) {
        const char *home = getenv("HOME");
        if (!home || access(home, W_OK) != 0) {
            char ucd[PATH_MAX], dir[PATH_MAX];
            const size_t n = confstr(_CS_DARWIN_USER_CACHE_DIR, ucd, sizeof ucd);
            if (n > 0 && n <= sizeof ucd && snprintf(dir, sizeof dir, "%snvmtl-mesa", ucd) < (int)sizeof dir) {
                mkdir(dir, 0700);
                if (access(dir, W_OK) == 0) { setenv("MESA_SHADER_CACHE_DIR", dir, 1);
                    nvlog("vk: %s has no writable HOME (%s) - Mesa shader disk cache at %s", getprogname(), home ?: "unset", dir); }
                else nvlog("vk: %s: no writable Mesa cache dir (%s) - NAK recompiles every start", getprogname(), dir);
            }
        }
    }
    g_lib = dlopen(NVMTL_ICD_LIB, RTLD_NOW | RTLD_LOCAL);
    if (g_lib) {
        pvkGetInstanceProcAddr = (PFN_vkGetInstanceProcAddr)dlsym(g_lib, "vkGetInstanceProcAddr");
        if (!pvkGetInstanceProcAddr)
            pvkGetInstanceProcAddr = (PFN_vkGetInstanceProcAddr)dlsym(g_lib, "vk_icdGetInstanceProcAddr");
        if (pvkGetInstanceProcAddr) {
            char vid[1200];
            nvlog("vk: driver opened directly: %s (image %s)", NVMTL_ICD_LIB, nvmtl_image_ident((const void *)pvkGetInstanceProcAddr, vid, sizeof vid));
            { int rb = nvmtl_rebind_import((const void *)pvkGetInstanceProcAddr, "_sysconf", (void *)nvmtl_sysconf);
              if (rb <= 0) nvlog("vk: memory-size fallback missing: _sysconf not rebound in %s (%d) -- sandboxed apps may have no device", NVMTL_ICD_LIB, rb); }
            if (nvmtl_vk_vendor() == 0x10de) { int rb = nvmtl_rebind_import((const void *)pvkGetInstanceProcAddr, "_open", (void *)nvmtl_icd_open);
              if (rb <= 0) nvlog("vk: owned handle fallback missing: _open not rebound in %s (%d)", NVMTL_ICD_LIB, rb); }
            pnvk_stage_import = (void (*)(const nvmtl_vram_rec *))dlsym(g_lib, "nvmtl_nvk_stage_import");
            pnvk_surface_dirty = (uint32_t (*)(VkDevice, uint32_t, uint32_t))dlsym(g_lib, "nvmtl_nvk_surface_dirty");
            pnvk_sample_depth_contract = (VkResult (*)(VkDevice, uint32_t *, uint32_t *))dlsym(g_lib, "nvmtl_nvk_sample_depth_contract_v1");
            pnvk_sample_depth_image = (VkResult (*)(VkDevice, VkImage, uint32_t *))dlsym(g_lib, "nvmtl_nvk_sample_depth_image_v1");
            pnvk_sparse = (int (*)(void))dlsym(g_lib, "nvmtl_nvk_sparse_bind_v1");
            pbs_surface_write_fence = (VkResult (*)(VkDevice, VkFence, uint32_t))dlsym(g_lib, "bigsurf_anv_surface_write_fence");
            pbs_replace_queues = (VkResult (*)(VkDevice))dlsym(g_lib, "bigsurf_anv_replace_queues");
            pbs_trim_slab_spares = (void (*)(VkDevice))dlsym(g_lib, "bigsurf_anv_trim_slab_spares");
            pbs_exec_enomem_once = (void (*)(VkDevice, VkBool32))dlsym(g_lib, "bigsurf_anv_exec_enomem_once");
        }
        else { nvlog("vk: %s has no vkGetInstanceProcAddr", NVMTL_ICD_LIB); dlclose(g_lib); g_lib = NULL; }
    } else {
        nvlog("vk: dlopen(%s): %s", NVMTL_ICD_LIB, dlerror());
    }
    if (!pvkGetInstanceProcAddr) {
        if (!getenv("VK_ICD_FILENAMES")) setenv("VK_ICD_FILENAMES", NVMTL_ICD, 1);
        g_lib = dlopen(NVMTL_LOADER, RTLD_NOW | RTLD_LOCAL);
        if (!g_lib) { nvlog("vk: dlopen(%s): %s", NVMTL_LOADER, dlerror()); return -1; }
        pvkGetInstanceProcAddr = (PFN_vkGetInstanceProcAddr)dlsym(g_lib, "vkGetInstanceProcAddr");
        if (!pvkGetInstanceProcAddr) { nvlog("vk: no vkGetInstanceProcAddr"); return -1; }
        nvlog("vk: fell back to the loader at %s", NVMTL_LOADER);
    }
    nvmtl_init_mark(BS_INIT_ICD);
    pvkCreateInstance = (PFN_vkCreateInstance)pvkGetInstanceProcAddr(NULL, "vkCreateInstance");
    if (!pvkCreateInstance) { nvlog("vk: no vkCreateInstance"); return -1; }

    VkApplicationInfo ai = { VK_STRUCTURE_TYPE_APPLICATION_INFO, NULL, "NVMTLDriver", 1, "NVMTL", 1, VK_API_VERSION_1_3 };
    VkInstanceCreateInfo ici = { VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO, NULL, 0, &ai, 0, NULL, 0, NULL };
    VKCK(nvmtl_vkmsg_create_instance(&ici), "vkCreateInstance");
    nvmtl_vkmsg_arm();
    INSTANCE_FNS(LOAD_I)

    uint32_t n = 0; VkResult er = pvkEnumeratePhysicalDevices(g_inst, &n, NULL);
    if (er != VK_SUCCESS || !n) {
        nvlog("vk: zero physical devices through this ICD — vkEnumeratePhysicalDevices -> VkResult %d, count %u, in %s (uid %u euid %u): %s",
              (int)er, n, getprogname(), (unsigned)getuid(), (unsigned)geteuid(),
              er != VK_SUCCESS ? "the ENUMERATION failed, so NVK could not reach the device (not an absent GPU)"
                               : "the enumeration SUCCEEDED and found no device through this ICD");
        return -1; }
    nvlog("vk: pdev %u physical device(s) through this ICD (VkResult %d)", n, (int)er);
    VkPhysicalDevice pds[8]; if (n > 8) n = 8; pvkEnumeratePhysicalDevices(g_inst, &n, pds); g_pdev = pds[0];
    VkPhysicalDeviceProperties pp; pvkGetPhysicalDeviceProperties(g_pdev, &pp);
    g_fence_completes = pp.vendorID == NVMTL_MM_VK_VENDOR_INTEL;
    snprintf(g_name, sizeof g_name, "%s", pp.deviceName);
    memcpy(g_cache_uuid, pp.pipelineCacheUUID, sizeof g_cache_uuid);
    g_lim = pp.limits;
    { VkPhysicalDeviceShaderSMBuiltinsPropertiesNV sm = { VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_SHADER_SM_BUILTINS_PROPERTIES_NV };
      VkPhysicalDeviceProperties2 p2 = { VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PROPERTIES_2, &sm };
      pvkGetPhysicalDeviceProperties2(g_pdev, &p2); g_sm_count = sm.shaderSMCount;
      nvlog("vk: limits — image array layers %u, shared memory %u B, workgroup %ux%ux%u (%u invocations), SMs %u",
            g_lim.maxImageArrayLayers, g_lim.maxComputeSharedMemorySize, g_lim.maxComputeWorkGroupSize[0], g_lim.maxComputeWorkGroupSize[1],
            g_lim.maxComputeWorkGroupSize[2], g_lim.maxComputeWorkGroupInvocations, g_sm_count); }
    pvkGetPhysicalDeviceMemoryProperties(g_pdev, &g_memp);
    for (uint32_t i = 0; i < g_memp.memoryTypeCount && i < VK_MAX_MEMORY_TYPES; i++) {
        g_mt_flags[i] = g_memp.memoryTypes[i].propertyFlags; g_mt_heaps[i] = g_memp.memoryTypes[i].heapIndex; }
    /* The options of this device, fixed here because the memory model and the #123 mask shape every allocation and
       descriptor layout after this point. ANV holds the DRM node open by now (the physical device above), so when
       the sysctl is denied the driver query behind nvmtl_boot_args opens the node as ANV did; only a refused second
       open leaves it undecided, and the device then runs on the options of an empty boot line. bs_load_flags is
       the retry of the +load switches. */
    bs_load_flags();
    { char args[NVMTL_BOOT_ARGS_BYTES];
      const int have = nvmtl_boot_args(args, sizeof args) == NVMTL_BOOT_READ;
      g_mm = nvmtl_mm_decide((uint32_t)pp.deviceType, getenv("NVMTL_MANAGED_SHADOW"), getenv("NVMTL_UNIFIED"),
                             getenv("NVMTL_MANAGED_SYSMEM"), have ? args : NULL);
      nvlog("vk: memory model (#117): device type %u (%s), %u heap(s), %u memory type(s); Managed buffers %s; hasUnifiedMemory %s",
            (unsigned)pp.deviceType, g_mm.integrated ? "integrated" : "not integrated", g_memp.memoryHeapCount, g_memp.memoryTypeCount,
            g_mm.managed_single ? "are one host-visible allocation (no shadow, no copies)"
                                : "are device-local with a host-visible shadow (NVMTL_MANAGED_SHADOW=1 / bigsurf-metal-shadow=1 on an integrated GPU)",
            g_mm.unified ? "YES" : g_mm.integrated ? "NO (NVMTL_UNIFIED=0 / bigsurf-metal-unified=0)" : "NO");
      g_mm.ccs = nvmtl_mm_decide_ccs(&g_mm, pp.vendorID, getenv("NVMTL_CCS"), have ? args : NULL);
      nvlog("vk: Xe2 compression (#716): single-sample render targets %s",
            g_mm.ccs ? "ask for the compressed memory type (NVMTL_CCS=0 / bigsurf-metal-ccs=0 turns it off)"
                     : g_mm.integrated && pp.vendorID == NVMTL_MM_VK_VENDOR_INTEL
                           ? "stay on plain memory (NVMTL_CCS=0 / bigsurf-metal-ccs=0)" : "stay on plain memory (no Intel integrated GPU)");
      g_gl_native = nvmtl_gl_native_decide(have ? args : NULL, getenv("NVMTL_GL_NATIVE"));   /* #971 */
      g_opt = nvmtl_opt_decide(have ? args : NULL, getenv("NVMTL_OPT"));
      nvlog("vk: #123 optimisations bigsurf-metal-opt=0x%02x (NVMTL_OPT): framebuffer cache %s, widened Clear pass %s, fence reuse %s, "
            "sampler arrays %s, setRenderPipelineState skip %s, scheduled handlers on the committing thread %s, lean descriptor sets %s, "
            "NIR textures through the heap %s, table by push constant %s, sampler heap %s, CoreAnimation throttle finish returns at submit %s, "
            "texture memory by size bucket %s, NIR fast-math contraction %s, "
            "NIR constant buffers as reorderable loads %s, NIR fp16 float controls only with half arithmetic %s", g_opt,
            g_opt & NVMTL_OPT_FB_CACHE ? "ON" : "off", g_opt & NVMTL_OPT_WIDE_CLEAR ? "ON" : "off", g_opt & NVMTL_OPT_FENCE_REUSE ? "ON" : "off",
            g_opt & NVMTL_OPT_SAMPLER_ARRAYS ? "ON" : "off", g_opt & NVMTL_OPT_PSO_SKIP ? "ON" : "off",
            g_opt & NVMTL_OPT_SCHED_SYNC ? "ON" : "off", g_opt & NVMTL_OPT_SET_LEAN ? "ON" : "off", g_opt & NVMTL_OPT_HEAP_TEX ? "ON" : "off",
            g_opt & NVMTL_OPT_TAB_PUSH ? "ON" : "off", g_opt & NVMTL_OPT_SAMP_HEAP ? "ON" : "off",
            g_opt & NVMTL_OPT_FINISH_THROTTLE ? (bs_trial_process() ? "ON" : "set, not this process") : "off",
            g_opt & NVMTL_OPT_MEM_BUCKET ? "ON" : "off", g_opt & NVMTL_OPT_FP_CONTRACT ? "ON" : "off",
            g_opt & NVMTL_OPT_CONST_REORDER ? "ON" : "off", g_opt & NVMTL_OPT_FP16_MODE_ON_USE ? "ON" : "off");
      { const char *ee = getenv("NVMTL_EMPTY");
        const int em = nvmtl_empty_mask_of(ee ? ee : nvmtl_early_boot_value(have ? args : NULL, "bigsurf-metal-empty="));
        g_empty_on = em >= 0 && (g_opt & NVMTL_OPT_SET_LEAN);
        atomic_store_explicit(&g_empty_mask, g_empty_on ? (uint32_t)em : 0u, memory_order_relaxed);
        if (em >= 0) nvlog("empty667: switch %s, class mask 0x%02x (bigsurf-metal-empty / NVMTL_EMPTY; 0x01 vertex 0x02 fragment "
                           "0x04 bsn 0x08 spirv 0x10 plain 0x20 linked/custom_effect 0x40 storage textures)%s",
                           g_empty_on ? "ON" : "OFF (needs bigsurf-metal-opt 0x40)", (unsigned)em,
                           g_empty_on && bs_trial_process() ? "; this process re-reads " NVMTL_EMPTY_FILE : ""); }
      g_early = nvmtl_early_decide(have ? args : NULL, getenv("NVMTL_EARLY"), getenv("NVMTL_EARLY_PASSES"), bs_trial_process());
      nvlog("vk: early submit (#123): mode %u (%s), first part after %u render passes, then every %u (bigsurf-metal-early / NVMTL_EARLY)",
            g_early.mode, g_early.mode == 3 ? "seal and submit at each early point" : g_early.mode == 2 ? "seal at each early point, submit at commit"
            : g_early.mode == 1 ? "count only" : "off", g_early.first, g_early.then); }

    uint32_t qn = 0; pvkGetPhysicalDeviceQueueFamilyProperties(g_pdev, &qn, NULL);
    VkQueueFamilyProperties qf[16]; if (qn > 16) qn = 16; pvkGetPhysicalDeviceQueueFamilyProperties(g_pdev, &qn, qf);
    for (uint32_t i = 0; i < qn; i++)
        if ((qf[i].queueFlags & VK_QUEUE_GRAPHICS_BIT) && (qf[i].queueFlags & VK_QUEUE_COMPUTE_BIT)) { g_qfam = i; g_qsparse = (qf[i].queueFlags & VK_QUEUE_SPARSE_BINDING_BIT) != 0; break; }
    if (g_qfam == UINT32_MAX) { nvlog("vk: no graphics+compute queue family"); return -1; }
    g_timestamp_bits = qf[g_qfam].timestampValidBits;

    float prio = 1.0f;
    VkDeviceQueueCreateInfo qci = { VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO, NULL, 0, g_qfam, 1, &prio };

    static const char *kWant[] = { "VK_EXT_extended_dynamic_state3", "VK_EXT_depth_clip_enable", "VK_EXT_memory_budget",
                                    "VK_KHR_acceleration_structure", "VK_KHR_ray_query", "VK_KHR_deferred_host_operations",
                                    "VK_EXT_external_memory_host",
                                    "VK_EXT_image_drm_format_modifier",
                                    "VK_KHR_external_memory_fd",
                                    "VK_EXT_mutable_descriptor_type", "VK_KHR_cooperative_matrix", "VK_EXT_calibrated_timestamps", "VK_EXT_sample_locations", "VK_KHR_pipeline_executable_properties",
                                    VK_EXT_ATTACHMENT_FEEDBACK_LOOP_LAYOUT_EXTENSION_NAME, "VK_AMD_buffer_marker",
                                    "VK_EXT_provoking_vertex" };
    enum { feedback_extension = 14, provoking_extension = 16, extension_count = sizeof kWant / sizeof *kWant };
    const char *exts[extension_count]; uint32_t next = 0; int have[extension_count] = {0};
    uint32_t na = 0;
    if (pvkEnumerateDeviceExtensionProperties &&
        pvkEnumerateDeviceExtensionProperties(g_pdev, NULL, &na, NULL) == VK_SUCCESS && na) {
        VkExtensionProperties *props = calloc(na, sizeof *props);
        if (props && pvkEnumerateDeviceExtensionProperties(g_pdev, NULL, &na, props) == VK_SUCCESS)
            for (uint32_t i = 0; i < na; i++)
                for (int w = 0; w < extension_count; w++)
                    if (!have[w] && !strcmp(props[i].extensionName, kWant[w])) { have[w] = 1; exts[next++] = kWant[w]; }
        free(props);
    }
    /* Single-sample rendering uses its fixed center; only MSAA needs this extension. */
    if (have[12]) {
        PFN_vkGetPhysicalDeviceProperties2 props2 = (PFN_vkGetPhysicalDeviceProperties2)pvkGetInstanceProcAddr(g_inst, "vkGetPhysicalDeviceProperties2");
        g_sample_props = (VkPhysicalDeviceSampleLocationsPropertiesEXT){ VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_SAMPLE_LOCATIONS_PROPERTIES_EXT };
        VkPhysicalDeviceProperties2 pp = { VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PROPERTIES_2, &g_sample_props };
        if (props2) props2(g_pdev, &pp);
        g_sample_locations = props2 && g_lim.maxPushConstantsSize >= NVMTL_SAMPLE_POSITION_OFFSET + NVMTL_SAMPLE_POSITION_BYTES && g_sample_props.variableSampleLocations &&
            g_sample_props.maxSampleLocationGridSize.width >= 1 && g_sample_props.maxSampleLocationGridSize.height >= 1 &&
            (g_sample_props.sampleLocationSampleCounts & (VK_SAMPLE_COUNT_2_BIT | VK_SAMPLE_COUNT_4_BIT | VK_SAMPLE_COUNT_8_BIT)) == (VK_SAMPLE_COUNT_2_BIT | VK_SAMPLE_COUNT_4_BIT | VK_SAMPLE_COUNT_8_BIT) && g_sample_props.sampleLocationSubPixelBits == 4 &&
            g_sample_props.sampleLocationCoordinateRange[0] <= 0 && g_sample_props.sampleLocationCoordinateRange[1] >= 0.9375f;
    }
    g_dyn3 = have[0]; g_clip = have[0] && have[1]; g_budget_ext = have[2]; g_rt = have[3] && have[4] && have[5];
    g_host_import = have[6];
    g_linmod = have[7];
    g_extfd = have[8];
    { const char *e = getenv("NVMTL_PSTAT"); g_pstat = have[13] && e && *e == '1'; }
    g_mutable = have[9] && !getenv("NVMTL_NO_TEXBUF");
    nvlog("vk: par3 VK_EXT_mutable_descriptor_type %s — texture buffers %s", have[9] ? "present" : "ABSENT",
          g_mutable ? "ON (mutable texture/storage bands)" : have[9] ? "OFF (NVMTL_NO_TEXBUF)" : "OFF");
    nvlog("vk: VK_EXT_image_drm_format_modifier %s - a buffer texture's row pitch is %s", have[7] ? "present" : "ABSENT",
          have[7] ? "the app's own bytesPerRow (explicit DRM linear layout)" : "what LINEAR tiling picks; any other bytesPerRow is refused");
    nvlog("vk: VK_EXT_memory_budget %s — VRAM budget is %s", have[2] ? "present" : "ABSENT", have[2] ? "MEASURED" : "estimated at 70 %% of the card");
    nvlog("vk: %s %s · %s %s", kWant[0], have[0] ? "present" : "ABSENT", kWant[1], have[1] ? "present" : "ABSENT");
    VkPhysicalDevicePipelineCreationCacheControlFeatures cache_control = {
        VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PIPELINE_CREATION_CACHE_CONTROL_FEATURES };
    VkPhysicalDeviceRayQueryFeaturesKHR rqf = { VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_RAY_QUERY_FEATURES_KHR, NULL, VK_TRUE };
    VkPhysicalDeviceAccelerationStructureFeaturesKHR asf = { VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_ACCELERATION_STRUCTURE_FEATURES_KHR, &rqf,
                                                            VK_TRUE, VK_FALSE, VK_FALSE, VK_FALSE, VK_TRUE };
    VkPhysicalDeviceVulkan12Features v12 = { VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_2_FEATURES, g_rt ? (void *)&asf : NULL };
    v12.bufferDeviceAddress = VK_TRUE;
    VkPhysicalDeviceVulkan11Features v11 = { VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_1_FEATURES, &v12 };
    VkPhysicalDeviceAttachmentFeedbackLoopLayoutFeaturesEXT feedback = {
        VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_ATTACHMENT_FEEDBACK_LOOP_LAYOUT_FEATURES_EXT };
    VkPhysicalDeviceCooperativeMatrixFeaturesKHR cmf = { VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_COOPERATIVE_MATRIX_FEATURES_KHR };
    static VkPhysicalDeviceMutableDescriptorTypeFeaturesEXT mdf;
    if (g_mutable) { mdf = (VkPhysicalDeviceMutableDescriptorTypeFeaturesEXT){ VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_MUTABLE_DESCRIPTOR_TYPE_FEATURES_EXT, v12.pNext, VK_TRUE }; v12.pNext = &mdf; }
    static VkPhysicalDevicePipelineExecutablePropertiesFeaturesKHR pef;
    if (g_pstat) { pef = (VkPhysicalDevicePipelineExecutablePropertiesFeaturesKHR){ VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PIPELINE_EXECUTABLE_PROPERTIES_FEATURES_KHR, v12.pNext, VK_TRUE }; v12.pNext = &pef; }
    VkPhysicalDeviceDepthClipEnableFeaturesEXT clipf = {
        VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_DEPTH_CLIP_ENABLE_FEATURES_EXT, NULL, VK_TRUE };
    if (g_clip) clipf.pNext = &v11;
    VkPhysicalDeviceExtendedDynamicState3FeaturesEXT dyn3 = {
        VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_EXTENDED_DYNAMIC_STATE_3_FEATURES_EXT, g_clip ? (void *)&clipf : (void *)&v11 };
    dyn3.extendedDynamicState3PolygonMode = VK_TRUE;
    if (g_clip) dyn3.extendedDynamicState3DepthClipEnable = VK_TRUE;
    /* #971: last-vertex provoking mode as dynamic state. GL's default convention is the last vertex; Apple's
       GL-over-Metal renderer passes it through the encoder SPI setProvokingVertexMode: once its capability table says
       the encoder takes it (nvmtl_gl_native.h). */
    VkPhysicalDeviceProvokingVertexFeaturesEXT pvf = { VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PROVOKING_VERTEX_FEATURES_EXT };
    if (g_dyn3 && have[provoking_extension]) {
        PFN_vkGetPhysicalDeviceFeatures2 gpf2p = (PFN_vkGetPhysicalDeviceFeatures2)pvkGetInstanceProcAddr(g_inst, "vkGetPhysicalDeviceFeatures2");
        VkPhysicalDeviceProvokingVertexFeaturesEXT qpv = { VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PROVOKING_VERTEX_FEATURES_EXT };
        VkPhysicalDeviceExtendedDynamicState3FeaturesEXT qd3 = { VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_EXTENDED_DYNAMIC_STATE_3_FEATURES_EXT, &qpv };
        VkPhysicalDeviceFeatures2 qf2 = { VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2, &qd3 };
        if (gpf2p) gpf2p(g_pdev, &qf2);
        /* The renderer changes the mode between draws of one pass (a converted draw is first-vertex), so the device
           must allow different modes within a render pass instance. */
        PFN_vkGetPhysicalDeviceProperties2 gpp2p = (PFN_vkGetPhysicalDeviceProperties2)pvkGetInstanceProcAddr(g_inst, "vkGetPhysicalDeviceProperties2");
        VkPhysicalDeviceProvokingVertexPropertiesEXT ppv = { VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PROVOKING_VERTEX_PROPERTIES_EXT };
        VkPhysicalDeviceProperties2 qp2 = { VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PROPERTIES_2, &ppv };
        if (gpp2p) gpp2p(g_pdev, &qp2);
        if (qpv.provokingVertexLast && qd3.extendedDynamicState3ProvokingVertexMode && ppv.provokingVertexModePerPipeline) {
            pvf.pNext = dyn3.pNext; pvf.provokingVertexLast = VK_TRUE;
            dyn3.pNext = &pvf; dyn3.extendedDynamicState3ProvokingVertexMode = VK_TRUE;
            g_provoke = 1;
        }
    }
    {
        PFN_vkGetPhysicalDeviceFeatures2 gpf2 = (PFN_vkGetPhysicalDeviceFeatures2)pvkGetInstanceProcAddr(g_inst, "vkGetPhysicalDeviceFeatures2");
        VkPhysicalDeviceVulkan12Features q12 = { VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_2_FEATURES };
        VkPhysicalDeviceCooperativeMatrixFeaturesKHR qcm = { VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_COOPERATIVE_MATRIX_FEATURES_KHR };
        VkPhysicalDeviceVulkan11Features q11 = { VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_1_FEATURES, have[10] ? (void *)&qcm : NULL };
        q12.pNext = &q11;
        if (have[feedback_extension]) {
            feedback.pNext = q11.pNext;
            q11.pNext = &feedback;
        }
        cache_control.pNext = &q12;
        VkPhysicalDeviceFeatures2 f2 = { VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2, &cache_control };
        if (gpf2) gpf2(g_pdev, &f2);
        g_pipeline_cache_control = cache_control.pipelineCreationCacheControl;
        if (g_pipeline_cache_control) { cache_control.pNext = v12.pNext; v12.pNext = &cache_control; }
        g_coverage_feedback = feedback.attachmentFeedbackLoopLayout;
        if (g_coverage_feedback) { feedback.pNext = v12.pNext; v12.pNext = &feedback; }
        v12.shaderFloat16 = q12.shaderFloat16;
        v12.shaderInt8 = q12.shaderInt8;
        v12.vulkanMemoryModel = q12.vulkanMemoryModel;
        v12.vulkanMemoryModelDeviceScope = q12.vulkanMemoryModelDeviceScope;
        v11.storageBuffer16BitAccess = q11.storageBuffer16BitAccess;
        v11.uniformAndStorageBuffer16BitAccess = q11.uniformAndStorageBuffer16BitAccess;
        v11.shaderDrawParameters = q11.shaderDrawParameters;  /* [[base_vertex]] / [[base_instance]] (Blender 4.2) */
        g_float16 = q12.shaderFloat16 == VK_TRUE;
        g_vulkan_memory_model = q12.vulkanMemoryModel == VK_TRUE;
        g_vulkan_memory_device_scope = q12.vulkanMemoryModelDeviceScope == VK_TRUE;
        g_storage16 = q11.storageBuffer16BitAccess == VK_TRUE;
        g_uniform_storage16 = q11.uniformAndStorageBuffer16BitAccess == VK_TRUE;
        unsigned tile_mask = 0;
        VkPhysicalDeviceCooperativeMatrixPropertiesKHR cp = { VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_COOPERATIVE_MATRIX_PROPERTIES_KHR };
        if (have[10] && pvkGetPhysicalDeviceProperties2) {
            VkPhysicalDeviceProperties2 p2 = { VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PROPERTIES_2, &cp };
            pvkGetPhysicalDeviceProperties2(g_pdev, &p2);
            PFN_vkGetPhysicalDeviceCooperativeMatrixPropertiesKHR get_tiles =
                (PFN_vkGetPhysicalDeviceCooperativeMatrixPropertiesKHR)pvkGetInstanceProcAddr(g_inst, "vkGetPhysicalDeviceCooperativeMatrixPropertiesKHR");
            uint32_t count = 0;
            if (get_tiles && get_tiles(g_pdev, &count, NULL) == VK_SUCCESS && count) {
                VkCooperativeMatrixPropertiesKHR *tiles = calloc(count, sizeof *tiles);
                if (tiles) {
                    for (uint32_t i = 0; i < count; ++i) tiles[i].sType = VK_STRUCTURE_TYPE_COOPERATIVE_MATRIX_PROPERTIES_KHR;
                    if (get_tiles(g_pdev, &count, tiles) == VK_SUCCESS)
                        for (uint32_t i = 0; i < count; ++i) {
                            const VkCooperativeMatrixPropertiesKHR *t = &tiles[i];
                            if (t->MSize != 16 || t->NSize != 8 || (t->KSize != 8 && t->KSize != 16) ||
                                t->AType != VK_COMPONENT_TYPE_FLOAT16_KHR || t->BType != VK_COMPONENT_TYPE_FLOAT16_KHR ||
                                t->CType != t->ResultType || (t->CType != VK_COMPONENT_TYPE_FLOAT16_KHR && t->CType != VK_COMPONENT_TYPE_FLOAT32_KHR) ||
                                t->scope != VK_SCOPE_SUBGROUP_KHR || t->saturatingAccumulation) continue;
                            unsigned bit = (t->KSize == 16 ? 2u : 0u) + (t->CType == VK_COMPONENT_TYPE_FLOAT32_KHR ? 1u : 0u);
                            tile_mask |= 1u << bit;
                        }
                    free(tiles);
                }
            }
        }
        g_coop_matrix = have[10] && qcm.cooperativeMatrix && g_float16 && g_vulkan_memory_model &&
                        (cp.cooperativeMatrixSupportedStages & VK_SHADER_STAGE_COMPUTE_BIT) && tile_mask == 15;
        if (g_coop_matrix) { cmf.cooperativeMatrix = VK_TRUE; cmf.pNext = v12.pNext; v12.pNext = &cmf; }
        nvlog("vk: cooperative matrix %d, half arithmetic %d, storage16 %d/%d, Vulkan memory model %d/%d, tiles 0x%x",
              g_coop_matrix, g_float16, g_storage16, g_uniform_storage16, g_vulkan_memory_model, g_vulkan_memory_device_scope, tile_mask);
        v12.shaderBufferInt64Atomics = q12.shaderBufferInt64Atomics;
        v12.shaderSharedInt64Atomics = q12.shaderSharedInt64Atomics;
        g_atomic64_buffer = q12.shaderBufferInt64Atomics == VK_TRUE;
        g_atomic64_shared = q12.shaderSharedInt64Atomics == VK_TRUE;
        nvlog("vk: integer atomic64 buffer %d, shared %d", g_atomic64_buffer, g_atomic64_shared);
        v12.hostQueryReset = q12.hostQueryReset;
        g_host_query_reset = q12.hostQueryReset == VK_TRUE;
        v12.samplerMirrorClampToEdge = q12.samplerMirrorClampToEdge;
        g_sampler_mirror_clamp = q12.samplerMirrorClampToEdge == VK_TRUE;
        v12.scalarBlockLayout = q12.scalarBlockLayout; g_scalar_layout = q12.scalarBlockLayout == VK_TRUE;
        v12.shaderOutputLayer = q12.shaderOutputLayer; v12.shaderOutputViewportIndex = q12.shaderOutputViewportIndex;
        nvlog("vk: par1 shaderOutputLayer %d, shaderOutputViewportIndex %d", q12.shaderOutputLayer, q12.shaderOutputViewportIndex);
        const char *off = getenv("NVMTL_NO_BINDLESS");
        g_bindless = gpf2 && !(off && *off == '1') && q12.descriptorIndexing && q12.runtimeDescriptorArray &&
                     q12.shaderSampledImageArrayNonUniformIndexing && q12.descriptorBindingPartiallyBound &&
                     q12.descriptorBindingSampledImageUpdateAfterBind && q12.descriptorBindingUpdateUnusedWhilePending;
        if (g_bindless) {
            v12.descriptorIndexing = v12.runtimeDescriptorArray = v12.shaderSampledImageArrayNonUniformIndexing = VK_TRUE;
            v12.descriptorBindingPartiallyBound = v12.descriptorBindingSampledImageUpdateAfterBind = VK_TRUE;
            v12.descriptorBindingUpdateUnusedWhilePending = VK_TRUE;
        }
        nvlog("vk: descriptor indexing %s - bindless textures %s", g_bindless ? "present" : (off && *off == '1') ? "DISABLED by NVMTL_NO_BINDLESS" : "ABSENT",
              g_bindless ? "ON (set 2)" : "OFF");
    }
    VkPhysicalDeviceFeatures supported; pvkGetPhysicalDeviceFeatures(g_pdev, &supported);
    if (!supported.shaderInt64) { nvlog("vk: 64-bit shader addresses unavailable"); return -1; }
    VkPhysicalDeviceFeatures enabled = {0}; enabled.shaderInt64 = VK_TRUE;
    enabled.sampleRateShading = supported.sampleRateShading;
    enabled.occlusionQueryPrecise = supported.occlusionQueryPrecise;
    g_occlusion_precise = supported.occlusionQueryPrecise == VK_TRUE;
    enabled.samplerAnisotropy = supported.samplerAnisotropy;
    enabled.imageCubeArray = supported.imageCubeArray;   // texturecube_array storage writes / sampled cube arrays (ImageCubeArray, SampledCubeArray)
    // Metal apps read past buffer ends and Apple GPUs tolerate it; on NVK an unchecked load off the end of a
    // mapping is an MMU FAULT_PTE that kills the channel (WoW at the login screen). Bounds-checked buffer and
    // vertex-fetch access turns those reads into zeros instead.
    enabled.robustBufferAccess = supported.robustBufferAccess;
    nvlog("vk: robustBufferAccess %s", supported.robustBufferAccess ? "ON (out-of-range buffer reads return zeros)" : "ABSENT - out-of-range buffer reads can fault the channel");
    g_sampler_anisotropy = supported.samplerAnisotropy == VK_TRUE;
    nvlog("vk: sampler anisotropy %d (max %g), mirror-clamp-to-edge %d", g_sampler_anisotropy,
          (double)g_lim.maxSamplerAnisotropy, g_sampler_mirror_clamp);
    enabled.tessellationShader = supported.tessellationShader; g_tess = supported.tessellationShader == VK_TRUE;
    enabled.vertexPipelineStoresAndAtomics = supported.vertexPipelineStoresAndAtomics;
    enabled.independentBlend = supported.independentBlend; g_indep = supported.independentBlend == VK_TRUE;
    enabled.alphaToOne = supported.alphaToOne; g_a2one = supported.alphaToOne == VK_TRUE;
    enabled.dualSrcBlend = supported.dualSrcBlend; g_dual = supported.dualSrcBlend == VK_TRUE;
    enabled.wideLines = supported.wideLines; g_wide = supported.wideLines == VK_TRUE;
    nvlog("vk: sel1 wideLines %s (range %g..%g)", g_wide ? "AVAILABLE" : "ABSENT", (double)g_lim.lineWidthRange[0], (double)g_lim.lineWidthRange[1]);
    nvlog("vk: par2 dualSrcBlend %s", g_dual ? "AVAILABLE" : "ABSENT");
    if (pnvk_sparse && pnvk_sparse() == 1 && supported.sparseBinding) { enabled.sparseBinding = VK_TRUE; g_sparse = 1; }
    nvlog("vk: alphaToCoverage always, alphaToOne %s", g_a2one ? "AVAILABLE" : "ABSENT");
    nvlog("vk: tessellation %s, vertex-stage stores %s", g_tess ? "AVAILABLE" : "ABSENT", supported.vertexPipelineStoresAndAtomics ? "on" : "off");
    VkDeviceCreateInfo dci = { VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO, g_dyn3 ? (const void *)&dyn3 : (const void *)&v11, 0,
                               1, &qci, 0, NULL, next, next ? exts : NULL, &enabled };
    nvmtl_init_mark(BS_INIT_INSTANCE);
    VKCK(pvkCreateDevice(g_pdev, &dci, NULL, &g_dev), "vkCreateDevice");
    DEVICE_FNS(LOAD_D)
    if (g_pstat) { p_pstat_props = (PFN_vkGetPipelineExecutablePropertiesKHR)pvkGetDeviceProcAddr(g_dev, "vkGetPipelineExecutablePropertiesKHR");
                   p_pstat_stats = (PFN_vkGetPipelineExecutableStatisticsKHR)pvkGetDeviceProcAddr(g_dev, "vkGetPipelineExecutableStatisticsKHR");
                   if (!p_pstat_props || !p_pstat_stats) g_pstat = 0;
                   nvlog("pstat: per-pipeline compile statistics %s", g_pstat ? "ON (NVMTL_PSTAT=1)" : "unavailable"); }
    { extern void nvmtl_bl_hook_destroy(void); nvmtl_bl_hook_destroy(); }
    if (g_sample_locations) {
        pvkCmdSetSampleLocationsEXT = (PFN_vkCmdSetSampleLocationsEXT)pvkGetDeviceProcAddr(g_dev, "vkCmdSetSampleLocationsEXT");
        if (!pvkCmdSetSampleLocationsEXT) g_sample_locations = 0;
    }
    if (g_sample_loader_unwrapped) {
        pnvk_sample_depth_contract = (VkResult (*)(VkDevice, uint32_t *, uint32_t *))
            pvkGetDeviceProcAddr(g_dev, "vkNVMTLGetSampleDepthContractV1");
        pnvk_sample_depth_image = (VkResult (*)(VkDevice, VkImage, uint32_t *))
            pvkGetDeviceProcAddr(g_dev, "vkNVMTLVerifySampleDepthImageV1");
        nvlog("vk: sample-depth loader diagnostic unique_handles=false; synchronization/core validation retained");
    }

    if (g_sample_locations && (!pnvk_sample_depth_contract || !pnvk_sample_depth_image ||
        pnvk_sample_depth_contract(g_dev, &g_sample_depth_flags, &g_sample_depth_counts) != VK_SUCCESS ||
        (g_sample_depth_flags & NVMTL_SAMPLE_DEPTH_CONTRACT_REQUIRED) != NVMTL_SAMPLE_DEPTH_CONTRACT_REQUIRED ||
        (g_sample_depth_counts & 0xf) != 0xf)) g_sample_locations = 0;
    nvlog("vk: sample locations backend %d; Metal capability pending native qualification", g_sample_locations);
    if (have[11] && g_timestamp_bits && g_timestamp_bits <= 64 &&
        isfinite(g_lim.timestampPeriod) && g_lim.timestampPeriod > 0) {
        PFN_vkGetPhysicalDeviceCalibrateableTimeDomainsEXT domains =
            (PFN_vkGetPhysicalDeviceCalibrateableTimeDomainsEXT)pvkGetInstanceProcAddr(g_inst, "vkGetPhysicalDeviceCalibrateableTimeDomainsEXT");
        uint32_t n = 0;
        if (domains && domains(g_pdev, &n, NULL) == VK_SUCCESS && n && n <= 16) {
            VkTimeDomainEXT list[16];
            if (domains(g_pdev, &n, list) == VK_SUCCESS) {
                for (uint32_t i = 0; i < n; ++i) if (list[i] == VK_TIME_DOMAIN_DEVICE_EXT)
                    pvkGetCalibratedTimestampsEXT = (PFN_vkGetCalibratedTimestampsEXT)
                        pvkGetDeviceProcAddr(g_dev, "vkGetCalibratedTimestampsEXT");
            }
        }
    }
    pvkCmdSetLineWidth = (PFN_vkCmdSetLineWidth)pvkGetDeviceProcAddr(g_dev, "vkCmdSetLineWidth");
    if (g_wide && !pvkCmdSetLineWidth) { nvlog("vk: sel1 vkCmdSetLineWidth missing - wide lines OFF"); g_wide = 0; }
    if (g_rt) {
#define LOAD_RT(f) p##f = (PFN_##f)pvkGetDeviceProcAddr(g_dev, #f);
        LOAD_RT(vkCreateAccelerationStructureKHR) LOAD_RT(vkDestroyAccelerationStructureKHR) LOAD_RT(vkGetAccelerationStructureBuildSizesKHR)
        LOAD_RT(vkCmdBuildAccelerationStructuresKHR) LOAD_RT(vkGetAccelerationStructureDeviceAddressKHR) LOAD_RT(vkCmdCopyAccelerationStructureKHR)
        if (!pvkCreateAccelerationStructureKHR || !pvkGetAccelerationStructureBuildSizesKHR || !pvkCmdBuildAccelerationStructuresKHR ||
            !pvkGetAccelerationStructureDeviceAddressKHR) { nvlog("vk: ray tracing entry points missing — ray tracing OFF"); g_rt = 0; }
    }
    nvlog("vk: ray tracing %s", g_rt ? "AVAILABLE (acceleration structures + ray queries on NVK's software BVH)" : "ABSENT on this NVK");
    if (g_host_import) {
        pvkGetMemoryHostPointerPropertiesEXT = (PFN_vkGetMemoryHostPointerPropertiesEXT)
            pvkGetDeviceProcAddr(g_dev, "vkGetMemoryHostPointerPropertiesEXT");
        VkPhysicalDeviceExternalMemoryHostPropertiesEXT hp = {
            VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_EXTERNAL_MEMORY_HOST_PROPERTIES_EXT, NULL, 0 };
        VkPhysicalDeviceProperties2 hp2 = { VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PROPERTIES_2, &hp };
        pvkGetPhysicalDeviceProperties2(g_pdev, &hp2);
        g_host_align = (size_t)hp.minImportedHostPointerAlignment;
        if (!pvkGetMemoryHostPointerPropertiesEXT || !g_host_align || (g_host_align & (g_host_align - 1))) {
            nvlog("vk: host-pointer import OFF — entry point %s, alignment %zu (must be a power of two)",
                  pvkGetMemoryHostPointerPropertiesEXT ? "present" : "MISSING", g_host_align);
            g_host_import = 0; g_host_align = 0;
        }
    }
    nvlog("vk: newBufferWithBytesNoCopy: %s", g_host_import
          ? "imports the caller's pages (VK_EXT_external_memory_host)" : "must COPY — no host-pointer import on this device");
    if (g_dyn3) {
        VkPhysicalDeviceExtendedDynamicState3PropertiesEXT p3 = { VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_EXTENDED_DYNAMIC_STATE_3_PROPERTIES_EXT };
        VkPhysicalDeviceProperties2 p2 = { VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PROPERTIES_2, &p3 };
        pvkGetPhysicalDeviceProperties2(g_pdev, &p2); g_topo_any = p3.dynamicPrimitiveTopologyUnrestricted ? 1 : 0;
    }
    nvlog("vk: G14 primitive topology is dynamic; points/lines on a triangle-class pipeline: %s", g_topo_any ? "yes" : "NO");
    if (g_dyn3) {
        pvkCmdSetPolygonModeEXT = (PFN_vkCmdSetPolygonModeEXT)pvkGetDeviceProcAddr(g_dev, "vkCmdSetPolygonModeEXT");
        if (!pvkCmdSetPolygonModeEXT) { nvlog("vk: the extension is enabled but vkCmdSetPolygonModeEXT is missing — fill mode stays static"); g_dyn3 = 0; }
    }
    if (g_provoke) {
        pvkCmdSetProvokingVertexModeEXT = (PFN_vkCmdSetProvokingVertexModeEXT)pvkGetDeviceProcAddr(g_dev, "vkCmdSetProvokingVertexModeEXT");
        if (!pvkCmdSetProvokingVertexModeEXT || !g_dyn3) g_provoke = 0;
    }
    nvlog("vk: #971 last-vertex provoking mode %s; GL renderer draws bigsurf-gl-native=%d (NVMTL_GL_NATIVE): setProvokingVertexMode: %s, "
          "fans, quads and quad strips %s", g_provoke ? "dynamic" : "ABSENT", g_gl_native,
          (g_gl_native & NVMTL_GLN_PROVOKING) && g_provoke ? "ON" : "off", g_gl_native & NVMTL_GLN_PRIMS ? "ON" : "off");
    if (g_clip) {
        pvkCmdSetDepthClipEnableEXT = (PFN_vkCmdSetDepthClipEnableEXT)pvkGetDeviceProcAddr(g_dev, "vkCmdSetDepthClipEnableEXT");
        if (!pvkCmdSetDepthClipEnableEXT) { nvlog("vk: vkCmdSetDepthClipEnableEXT is missing — depth clip mode stays static"); g_clip = 0; }
    }
    pvkCmdBindVertexBuffers2 = (PFN_vkCmdBindVertexBuffers2)pvkGetDeviceProcAddr(g_dev, "vkCmdBindVertexBuffers2");
    pvkCreateRenderPass2 = (PFN_vkCreateRenderPass2)pvkGetDeviceProcAddr(g_dev, "vkCreateRenderPass2");
    pvkCreateBufferView = (PFN_vkCreateBufferView)pvkGetDeviceProcAddr(g_dev, "vkCreateBufferView");
    pvkDestroyBufferView = (PFN_vkDestroyBufferView)pvkGetDeviceProcAddr(g_dev, "vkDestroyBufferView");
    { VkPhysicalDeviceDepthStencilResolveProperties dsp = { VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_DEPTH_STENCIL_RESOLVE_PROPERTIES };
      VkPhysicalDeviceProperties2 pp2 = { VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PROPERTIES_2, &dsp };
      pvkGetPhysicalDeviceProperties2(g_pdev, &pp2);
      g_dsr_depth_modes = dsp.supportedDepthResolveModes; g_dsr_stencil_modes = dsp.supportedStencilResolveModes;
      g_dsr_indep = dsp.independentResolve; g_dsr_indep_none = dsp.independentResolveNone;
      nvlog("vk: par1 vkCreateRenderPass2 %s; depth resolve modes 0x%x, stencil 0x%x, independent %u/%u", pvkCreateRenderPass2 ? "loaded" : "ABSENT",
            g_dsr_depth_modes, g_dsr_stencil_modes, g_dsr_indep, g_dsr_indep_none); }
    nvlog("vk: apps-dyn dynamic vertex strides (vkCmdBindVertexBuffers2): %s", pvkCmdBindVertexBuffers2 ? "yes" : "NO — MTLBufferLayoutStrideDynamic pipelines are refused");
    pvkGetDeviceQueue(g_dev, g_qfam, 0, &g_queue);
    nvmtl_crumb_setup(have[15]);   /* #731 */
    /* Before the first submit: an exec the kernel refuses for want of memory comes back after one attempt
       (nvmtl_vk_exec_enomem) instead of ANV's 80 retries */
    if (pbs_exec_enomem_once) { pbs_exec_enomem_once(g_dev, VK_TRUE); g_exec_enomem_once = 1; }
    nvlog("vk: exec ENOMEM %s", g_exec_enomem_once ? "comes back after one attempt; the texture park empties and the submit goes once more"
          : "retried inside ANV (no bigsurf_anv_exec_enomem_once export)");

    g_state = 1;
    nvmtl_init_mark(BS_INIT_DEVICE);
    nvlog("vk: UP in this Metal process — \"%s\" api %u.%u.%u, queue family %u", g_name,
          VK_VERSION_MAJOR(pp.apiVersion), VK_VERSION_MINOR(pp.apiVersion), VK_VERSION_PATCH(pp.apiVersion), g_qfam);
    return 0;
}
static pthread_once_t g_vk_once = PTHREAD_ONCE_INIT;
static void nvmtl_vk_initialize_once(void)
{
    g_init_t = bs_init_now();
    if (bs_init_load_at) bs_init_phase(BS_INIT_LOAD, g_init_t - bs_init_load_at);
    if (nvmtl_vk_initialize() == 0) nvmtl_cache_warm();   /* R2-W */
    bs_init_vk_done();
}
int nvmtl_vk_init(void) {
    pthread_once(&g_vk_once, nvmtl_vk_initialize_once);
    return g_state == 1 ? 0 : -1;
}
const char *nvmtl_vk_device_name(void) { return g_state == 1 ? g_name : "(vulkan down)"; }
// ANV's pipelineCacheUUID (its shader_binary_uuid), part of bigsurf-shaderfill's stamp. 0 when Vulkan is up.
int nvmtl_vk_pipeline_cache_uuid(uint8_t out[16]) {
    if (g_state != 1) return -1;
    memcpy(out, g_cache_uuid, 16);
    return 0;
}
// Probe-only, one-shot process teardown. Caller owns the backend exclusively and must first
// destroy every object it created. pthread_once deliberately prevents a subsequent restart.
static void tpark_wait_retired(void);
int bsmtl_backend_probe_shutdown(void) {
    if (g_state != 1) return -1;
    tpark_wait_retired();
    if (g_buf_made != g_buf_gone || g_img_made != g_img_gone || g_alloc_bytes) return -1;
    PFN_vkDestroyDevice destroy_device = (PFN_vkDestroyDevice)pvkGetDeviceProcAddr(g_dev, "vkDestroyDevice");
    PFN_vkDestroyInstance destroy_instance = (PFN_vkDestroyInstance)pvkGetInstanceProcAddr(g_inst, "vkDestroyInstance");
    if (!destroy_device || !destroy_instance) return -1;
    g_state = -1;
    for (void *f; (f = nvmtl_fpool_take(&g_fpool)) != NULL; ) pvkDestroyFence(g_dev, (VkFence)f, NULL);
    if (g_crumb) { pvkUnmapMemory(g_dev, g_crumb_mem); pvkFreeMemory(g_dev, g_crumb_mem, NULL); pvkDestroyBuffer(g_dev, g_crumb_buf, NULL); g_crumb = NULL; }
    destroy_device(g_dev, NULL);
    destroy_instance(g_inst, NULL);
    g_dev = VK_NULL_HANDLE; g_inst = VK_NULL_HANDLE;
    return 0;
}
void nvmtl_vk_limits(uint32_t *layers, uint32_t *shared_bytes, uint32_t wg[3], uint32_t *wg_inv, uint32_t *sm) {
    int up = g_state == 1;
    if (layers) *layers = up ? g_lim.maxImageArrayLayers : 0;
    if (shared_bytes) *shared_bytes = up ? g_lim.maxComputeSharedMemorySize : 0;
    if (wg) { wg[0] = up ? g_lim.maxComputeWorkGroupSize[0] : 0; wg[1] = up ? g_lim.maxComputeWorkGroupSize[1] : 0; wg[2] = up ? g_lim.maxComputeWorkGroupSize[2] : 0; }
    if (wg_inv) *wg_inv = up ? g_lim.maxComputeWorkGroupInvocations : 0;
    if (sm) *sm = up ? g_sm_count : 0;
}

void nvmtl_vk_pubcaps(uint32_t *color_samples, uint32_t *depth_samples, uint64_t *max_storage_range, uint64_t *linear_align) {
    int up = g_state == 1;
    if (color_samples) *color_samples = up ? (uint32_t)(g_lim.framebufferColorSampleCounts & g_lim.sampledImageColorSampleCounts) : 0;
    if (depth_samples) *depth_samples = up ? (uint32_t)(g_lim.framebufferDepthSampleCounts & g_lim.sampledImageDepthSampleCounts) : 0;
    if (max_storage_range) *max_storage_range = up ? (uint64_t)g_lim.maxStorageBufferRange : 0;
    if (linear_align) {
        uint64_t a = up ? (uint64_t)g_lim.optimalBufferCopyRowPitchAlignment : 0;
        uint64_t t = up ? (uint64_t)g_lim.minTexelBufferOffsetAlignment : 0;
        *linear_align = a > t ? a : t;
    }
}

static int memtype(uint32_t bits, VkMemoryPropertyFlags want)
{
    if (want & VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT)
        for (uint32_t i = 0; i < g_memp.memoryTypeCount; i++)
            if ((bits & (1u << i)) && (g_memp.memoryTypes[i].propertyFlags & want) == want
                && !(g_memp.memoryTypes[i].propertyFlags & VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT)) return (int)i;
    for (uint32_t i = 0; i < g_memp.memoryTypeCount; i++)
        if ((bits & (1u << i)) && (g_memp.memoryTypes[i].propertyFlags & want) == want) return (int)i;
    return -1;
}

#define NVMTL_POOL_BLOCK (32u << 20)
#define NVMTL_POOL_MAX   (4u << 20)
#define NVMTL_POOL_KEEP  2
static size_t g_bar1_bytes; static int g_bar1_off;
static int bar1_on(void)
{
    static int env = -1;
    if (env < 0) { const char *e = getenv("NVMTL_SHARED_VRAM"); env = e && e[0] == '1';
        if (!env) nvlog("vk: shared-in-VRAM off - Shared stays in system RAM at every size (batch 56 default; NVMTL_SHARED_VRAM=1 opts in)"); }
    return env;
}
static int bar1_memtype(uint32_t bits, VkDeviceSize size)
{
    if (g_bar1_off) return -1;
    if (!bar1_on()) { g_bar1_off = 1; return -1; }
    const VkMemoryPropertyFlags want = VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT | VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT;
    for (uint32_t i = 0; i < g_memp.memoryTypeCount; i++) {
        if (!(bits & (1u << i)) || (g_memp.memoryTypes[i].propertyFlags & want) != want) continue;
        VkDeviceSize heap = g_memp.memoryHeaps[g_memp.memoryTypes[i].heapIndex].size;
        VkDeviceSize budget = heap > (256ull << 20) ? heap - (256ull << 20) : 0;
        { static long long cap = -2; if (cap == -2) { const char *e = getenv("NVMTL_SHARED_VRAM_BUDGET_MB"); cap = (e && *e) ? atoll(e) : -1; }
          if (cap >= 0 && ((VkDeviceSize)cap << 20) < budget) budget = (VkDeviceSize)cap << 20; }
        { static int said; if (!said++) nvlog("vk: shared-in-VRAM: memory type %u flags 0x%x heap %u of %llu MB, budget %llu MB",
              i, g_memp.memoryTypes[i].propertyFlags, g_memp.memoryTypes[i].heapIndex, (unsigned long long)(heap >> 20), (unsigned long long)(budget >> 20)); }
        if (g_bar1_bytes + size > budget) { static int full; if (!full++) nvlog("vk: shared-in-VRAM budget full (%zu + %llu > %llu bytes) - system RAM from here", g_bar1_bytes, (unsigned long long)size, (unsigned long long)budget); return -1; }
        return (int)i;
    }
    { static int said; if (!said++) nvlog("vk: shared-in-VRAM: no DEVICE_LOCAL|HOST_VISIBLE|HOST_COHERENT type in bits 0x%x", bits); }
    return -1;
}
static int  pool_buffer_create(size_t size, nvk_buffer *out);
static int  pool_buffer_create_in(int vram, size_t size, nvk_buffer *out);
static int  vpool_on(void);
static void pool_buffer_release(nvk_buffer *b);
#define NVMTL_BUFPARK_N     32
#define NVMTL_BUFPARK_BYTES (256ull << 20)
#define NVMTL_BUFPARK_MAX1  (64ull << 20)
static pthread_mutex_t g_bpark_lock = PTHREAD_MUTEX_INITIALIZER;
static nvk_buffer g_bpark[NVMTL_BUFPARK_N];
static unsigned g_bpark_n;
static uint64_t g_bpark_bytes;
static _Atomic uint64_t g_bpark_parked, g_bpark_reused, g_bpark_evicted, g_bpark_drained;
static void tpark_drain(void);   /* the texture park (R6) */
static int bpark_on(void)
{
    static int on = -1;
    if (on < 0) { on = !getenv("NVMTL_NO_BUFREUSE");
        nvlog("buffer park: %s (NVMTL_NO_BUFREUSE=%s)", on ? "a dead MTLBuffer's memory is reused by the next create of its exact size and placement"
              : "OFF - every dead buffer is freed", getenv("NVMTL_NO_BUFREUSE") ?: "unset"); }
    return on;
}
static int bpark_kind(const nvk_buffer *b) { return b->bar1 ? 2 : b->map ? 1 : 0; }
static void bpark_census(const char *what)
{
    const uint64_t n = atomic_load(&g_bpark_parked) + atomic_load(&g_bpark_reused);
    if (n & (n - 1)) return;
    nvlog("buffer park (%s): %llu parked, %llu reused, %llu evicted, %llu drained; %u held, %llu bytes", what,
          (unsigned long long)atomic_load(&g_bpark_parked), (unsigned long long)atomic_load(&g_bpark_reused),
          (unsigned long long)atomic_load(&g_bpark_evicted), (unsigned long long)atomic_load(&g_bpark_drained),
          g_bpark_n, (unsigned long long)g_bpark_bytes);
}
static void bpark_free(nvk_buffer *b)
{
    pvkDestroyBuffer(g_dev, (VkBuffer)b->buf, NULL);
    if (b->map && pvkUnmapMemory) pvkUnmapMemory(g_dev, (VkDeviceMemory)b->mem);
    if (b->bar1) g_bar1_bytes -= b->alloc;
    pvkFreeMemory(g_dev, (VkDeviceMemory)b->mem, NULL); g_alloc_bytes -= b->alloc; ab_move(ab_buf(b), 0, b->alloc);
    memset(b, 0, sizeof *b);
}
static int bpark_take(size_t size, int host_visible, nvk_buffer *out)
{
    if (!bpark_on()) return -1;
    const int want = host_visible == 2 ? 2 : host_visible ? 1 : 0;
    int hit = -1; nvk_buffer got;
    pthread_mutex_lock(&g_bpark_lock);
    for (unsigned k = g_bpark_n; k-- > 0; ) {
        const int kind = bpark_kind(&g_bpark[k]);
        if (g_bpark[k].size == size && (kind == want || (want == 2 && kind == 1 && g_bar1_off))) { hit = (int)k; break; } }
    if (hit >= 0) {
        got = g_bpark[hit]; g_bpark_bytes -= got.alloc;
        memmove(&g_bpark[hit], &g_bpark[hit + 1], (g_bpark_n - (unsigned)hit - 1) * sizeof got); g_bpark_n--;
    }
    atomic_store_explicit(&g_ab[NVMTL_AB_BPARK], g_bpark_bytes, memory_order_relaxed); pthread_mutex_unlock(&g_bpark_lock);
    if (hit < 0) return -1;
    *out = got; g_buf_made++;
    { const unsigned k = host_visible ? NVMTL_AB_BUF_SHARED : NVMTL_AB_BUF_PRIVATE;   /* the bucket of a new one (#117 split) */
      if (ab_buf(out) != k) { ab_move(ab_buf(out), 0, out->alloc); ab_move(k, out->alloc, 0); out->ab = k + 1; } }
    atomic_fetch_add(&g_bpark_reused, 1); bpark_census("reuse");
    return 0;
}
static void bpark_drain(int all_placements)
{
    nvk_buffer out[NVMTL_BUFPARK_N]; unsigned nout = 0;
    pthread_mutex_lock(&g_bpark_lock);
    unsigned w = 0;
    for (unsigned k = 0; k < g_bpark_n; k++) {
        if (all_placements || bpark_kind(&g_bpark[k]) == 0) { g_bpark_bytes -= g_bpark[k].alloc; out[nout++] = g_bpark[k]; }
        else g_bpark[w++] = g_bpark[k]; }
    g_bpark_n = w;
    atomic_store_explicit(&g_ab[NVMTL_AB_BPARK], g_bpark_bytes, memory_order_relaxed); pthread_mutex_unlock(&g_bpark_lock);
    for (unsigned k = 0; k < nout; k++) bpark_free(&out[k]);
    if (nout) { atomic_fetch_add(&g_bpark_drained, nout);
        nvlog("buffer park: drained %u parked buffers (%s)", nout, all_placements ? "all placements" : "Private"); }
}
static int nvmtl_vk_buffer_create_body(size_t size, int host_visible, nvk_buffer *out);
static pthread_mutex_t nvmtl_submit_mutex;
static int nvmtl_vk_queue_recover(uint32_t fgen, int cause, const char *what, unsigned extra);
static _Atomic uint32_t g_queue_gen;   /* #624: the exec-queue generation; +1 per replacement, under nvmtl_submit_mutex */
static uint64_t g_res3_made, g_res3_madesys, g_res3_off, g_res3_on, g_res3_off_b, g_res3_on_b;
void nvmtl_vk_res3_stats(uint64_t out[6]) { out[0] = g_res3_made; out[1] = g_res3_madesys; out[2] = g_res3_off; out[3] = g_res3_on;
    out[4] = g_res3_off_b >> 20; out[5] = g_res3_on_b >> 20; }
static int nvmtl_vk_sparse_on(void)
{
    static int on = -1;
    if (on < 0) {
        const char *e = getenv("NVMTL_NO_SPARSE_BUF"), *r = getenv("NVMTL_NO_RES2");
        on = g_sparse && g_qsparse && !(e && e[0] == '1') && !(r && r[0] == '1');
        nvlog("residency (res3): Private buffers >= 1 MiB %s (NVK sparse bind %s, queue sparse %s, NVMTL_NO_SPARSE_BUF=%s)",
              on ? "get a STABLE GPU address whose memory pages" : "as before (fixed memory)",
              g_sparse ? "present" : "ABSENT", g_qsparse ? "yes" : "no", e ? e : "unset");
    }
    return on;
}
static int nvmtl_vk_sparse_bind(VkBuffer b, int unbind_first, VkDeviceMemory mem, VkDeviceSize size)
{
    VkSparseMemoryBind mb[2]; uint32_t n = 0;
    if (unbind_first) mb[n++] = (VkSparseMemoryBind){ 0, size, VK_NULL_HANDLE, 0, 0 };
    if (mem) mb[n++] = (VkSparseMemoryBind){ 0, size, mem, 0, 0 };
    VkSparseBufferMemoryBindInfo bbi = { b, n, mb };
    VkBindSparseInfo bsi = { VK_STRUCTURE_TYPE_BIND_SPARSE_INFO, NULL, 0, NULL, 1, &bbi, 0, NULL, 0, NULL, 0, NULL };
    VkFenceCreateInfo fci = { VK_STRUCTURE_TYPE_FENCE_CREATE_INFO, NULL, 0 }; VkFence f = VK_NULL_HANDLE;
    if (pvkCreateFence(g_dev, &fci, NULL, &f) != VK_SUCCESS) return -1;
    pthread_mutex_lock(&nvmtl_submit_mutex);
    const uint32_t gen = atomic_load(&g_queue_gen);
    const int on = g_state == 1;
    VkResult r = on ? pvkQueueBindSparse(g_queue, 1, &bsi, f) : VK_ERROR_DEVICE_LOST;
    pthread_mutex_unlock(&nvmtl_submit_mutex);
    if (r == VK_SUCCESS) r = pvkWaitForFences(g_dev, 1, &f, VK_TRUE, 5000000000ull);
    if (r != VK_SUCCESS) nvlog("residency (res3): vkQueueBindSparse(%s%s, %llu MB) -> %d", unbind_first ? "unbind + " : "",
                               mem ? "bind" : "nothing", (unsigned long long)(size >> 20), r);
    /* #624: a lost queue is replaced (its jobs are killed, so the fence is destroyed after); without the export the
       backend stays up as before and only the loss is counted. */
    if (r == VK_ERROR_DEVICE_LOST) {
        const int loss = on && pbs_replace_queues ? nvmtl_vk_queue_recover(gen, NVMTL_CAUSE_SPARSE, "-4", 0) : NVMTL_LOSS_OFF;
        if (loss == NVMTL_LOSS_OFF) nvmtl_route_device_lost("vk: residency vkQueueBindSparse or its fence wait -> VK_ERROR_DEVICE_LOST");
    }
    pvkDestroyFence(g_dev, f, NULL);
    return r == VK_SUCCESS ? 0 : -1;
}
static int nvmtl_vk_sysmem_type(uint32_t bits)
{
    for (uint32_t k = 0; k < g_memp.memoryTypeCount; k++)
        if ((bits & (1u << k)) && !(g_memp.memoryTypes[k].propertyFlags & VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT)) return (int)k;
    return -1;
}
static int nvmtl_vk_buffer_create_sparse(size_t size, nvk_buffer *out)
{
    VkBufferCreateInfo bci = { VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO, NULL, VK_BUFFER_CREATE_SPARSE_BINDING_BIT, size,
        VK_BUFFER_USAGE_STORAGE_BUFFER_BIT | VK_BUFFER_USAGE_UNIFORM_BUFFER_BIT | VK_BUFFER_USAGE_VERTEX_BUFFER_BIT |
        VK_BUFFER_USAGE_INDEX_BUFFER_BIT | VK_BUFFER_USAGE_TRANSFER_SRC_BIT | VK_BUFFER_USAGE_TRANSFER_DST_BIT |
        VK_BUFFER_USAGE_INDIRECT_BUFFER_BIT | VK_BUFFER_USAGE_SHADER_DEVICE_ADDRESS_BIT | NVMTL_RT_BUFFER_USAGE,
        VK_SHARING_MODE_EXCLUSIVE, 0, NULL };
    VkBuffer b = VK_NULL_HANDLE;
    if (pvkCreateBuffer(g_dev, &bci, NULL, &b) != VK_SUCCESS) return -1;
    VkMemoryRequirements mr; pvkGetBufferMemoryRequirements(g_dev, b, &mr);
    uint64_t bfree = 0, bbud = 0, bused = 0; int bmeas = 0;
    int sys = nvmtl_vk_vram_wall(mr.size, &bfree, &bbud, &bused, &bmeas);
    VkMemoryAllocateFlagsInfo mafi = { VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_FLAGS_INFO, NULL, VK_MEMORY_ALLOCATE_DEVICE_ADDRESS_BIT, 0 };
    VkMemoryAllocateInfo mai = { VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO, &mafi, mr.size, 0 };
    VkDeviceMemory m = VK_NULL_HANDLE; VkResult ar = VK_ERROR_OUT_OF_DEVICE_MEMORY;
    if (!sys) { int mt = memtype(mr.memoryTypeBits, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT);
                if (mt >= 0) { mai.memoryTypeIndex = (uint32_t)mt; ar = pvkAllocateMemory(g_dev, &mai, NULL, &m); } }
    if (ar != VK_SUCCESS) { int same = 0; int mt = nvmtl_vk_spill_type(mr.memoryTypeBits, &same); sys = !same;
                            if (mt >= 0) { mai.memoryTypeIndex = (uint32_t)mt; ar = pvkAllocateMemory(g_dev, &mai, NULL, &m); } }
    if (ar != VK_SUCCESS || nvmtl_vk_sparse_bind(b, 0, m, mr.size)) {
        if (m) pvkFreeMemory(g_dev, m, NULL);
        pvkDestroyBuffer(g_dev, b, NULL);
        static unsigned n; if (n++ < 4) nvlog("residency (res3): a %zu-byte stable-address buffer was refused (alloc %d) - the old path", size, ar);
        return -1;
    }
    out->buf = b; out->mem = m; out->size = size; out->alloc = mr.size; out->sparse = 1; out->sysmem = sys;
    g_alloc_bytes += mr.size; ab_move(NVMTL_AB_BUF_PRIVATE, mr.size, 0); g_buf_made++; g_res3_made++;
    if (!sys) nvmtl_vk_budget_charge(mr.size);
    else { g_res3_madesys++; g_buf_vram_refused++;
           nvlog("vk: private buffer of %zu bytes REFUSED VRAM (our soft gate) -> system memory under a stable address (res3): %llu MB free, "
                 "heapUsage %llu of budget %llu MB, %llu refused so far", size, (unsigned long long)(bfree >> 20),
                 (unsigned long long)(bused >> 20), (unsigned long long)(bbud >> 20), (unsigned long long)g_buf_vram_refused); }
    return 0;
}

int nvmtl_vk_buffer_create(size_t size, int host_visible, nvk_buffer *out)
{
    const uint64_t t0 = nvmtl_perf_now();
    nvk_buffer pending = {0};
    const int r = nvmtl_vk_buffer_create_body(size, host_visible, &pending);
    if (r) {
        if (pending.buf) pvkDestroyBuffer(g_dev, (VkBuffer)pending.buf, NULL);
        if (pending.mem) {
            if (pending.map) pvkUnmapMemory(g_dev, (VkDeviceMemory)pending.mem);
            pvkFreeMemory(g_dev, (VkDeviceMemory)pending.mem, NULL);
            if (!host_visible) g_budget_stale = 1;
        }
        memset(out, 0, sizeof *out);
    } else *out = pending;
    nvmtl_perf_note(r == 0 && out->pool ? NVP_BUFPOOL : NVP_BUFNEW, t0, size);
    return r;
}
static int nvmtl_vk_buffer_create_body(size_t size, int host_visible, nvk_buffer *out)
{
    if (nvmtl_vk_init()) return -1;
    // host_visible 3: a readback staging buffer. The CPU reads it, so it takes the HOST_CACHED type (write-back on a
    // GPU without LLC, where the plain coherent type is write-combined); it never comes from a pool or the park,
    // which hold write-combined memory.
    const int cached = host_visible == 3;
    if (cached) host_visible = 1;
    memset(out, 0, sizeof *out); out->size = size;
    if (host_visible == 2 && size <= NVMTL_POOL_MAX && vpool_on() && pool_buffer_create_in(1, size, out) == 0) return 0;
    memset(out, 0, sizeof *out); out->size = size;
    if (!cached && host_visible && size <= NVMTL_POOL_MAX && pool_buffer_create(size, out) == 0) return 0;
    memset(out, 0, sizeof *out); out->size = size;
    if (!cached && bpark_take(size, host_visible, out) == 0) return 0;
    memset(out, 0, sizeof *out); out->size = size;
    if (!host_visible && size >= (1u << 20) && nvmtl_vk_sparse_on() && nvmtl_vk_buffer_create_sparse(size, out) == 0) return 0;
    memset(out, 0, sizeof *out); out->size = size;
    VkBufferCreateInfo bci = { VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO, NULL, 0, size,
        VK_BUFFER_USAGE_STORAGE_BUFFER_BIT | VK_BUFFER_USAGE_UNIFORM_BUFFER_BIT | VK_BUFFER_USAGE_VERTEX_BUFFER_BIT |
        VK_BUFFER_USAGE_INDEX_BUFFER_BIT | VK_BUFFER_USAGE_TRANSFER_SRC_BIT | VK_BUFFER_USAGE_TRANSFER_DST_BIT |
        VK_BUFFER_USAGE_INDIRECT_BUFFER_BIT | VK_BUFFER_USAGE_SHADER_DEVICE_ADDRESS_BIT | NVMTL_RT_BUFFER_USAGE,
        VK_SHARING_MODE_EXCLUSIVE, 0, NULL };
    VKCK(nvmtl_opaque_CreateBuffer(g_dev, &bci, NULL, &out->buf), "vkCreateBuffer");
    VkMemoryRequirements mr; pvkGetBufferMemoryRequirements(g_dev, out->buf, &mr);
    int mt = cached ? memtype(mr.memoryTypeBits, VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT
                              | VK_MEMORY_PROPERTY_HOST_CACHED_BIT) : -1;   // a device without a cached type reads through the coherent one
    if (mt < 0) mt = memtype(mr.memoryTypeBits, host_visible
        ? (VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT) : VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT);
    if (mt < 0) { nvlog("vk: no memory type for buffer (host_visible=%d)", host_visible); return -1; }
    if (host_visible == 2 && size > NVMTL_POOL_MAX) { int bt = bar1_memtype(mr.memoryTypeBits, mr.size); if (bt >= 0) {
        VkMemoryAllocateFlagsInfo bf = { VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_FLAGS_INFO, NULL, VK_MEMORY_ALLOCATE_DEVICE_ADDRESS_BIT, 0 };
        VkMemoryAllocateInfo bi = { VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO, &bf, mr.size, (uint32_t)bt };
        VkDeviceMemory bm = VK_NULL_HANDLE; void *bp = NULL;
        VkResult r1 = pvkAllocateMemory(g_dev, &bi, NULL, &bm);
        VkResult r2 = r1 == VK_SUCCESS ? pvkMapMemory(g_dev, bm, 0, VK_WHOLE_SIZE, 0, &bp) : r1;
        VkResult r3 = r2 == VK_SUCCESS ? pvkBindBufferMemory(g_dev, out->buf, bm, 0) : r2;
        if (r3 == VK_SUCCESS) {
            out->mem = bm; out->map = bp; out->alloc = mr.size; out->bar1 = 1; out->mtype1 = bt + 1; out->ab = NVMTL_AB_BUF_SHARED + 1; g_alloc_bytes += mr.size; ab_move(NVMTL_AB_BUF_SHARED, mr.size, 0); g_bar1_bytes += mr.size; g_buf_made++;
            { static int said; if (!said++) nvlog("vk: shared buffer of %zu bytes placed in VRAM through BAR1 (type %d)", size, bt); }
            return 0; }
        if (bp) pvkUnmapMemory(g_dev, bm);
        if (bm) pvkFreeMemory(g_dev, bm, NULL);
        g_bar1_off = 1;
        nvlog("vk: shared-in-VRAM REFUSED (alloc %d, map %d, bind %d) at %zu BAR bytes - system RAM for this process", r1, r2, r3, g_bar1_bytes); } }
    VkMemoryAllocateFlagsInfo mafi = { VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_FLAGS_INFO, NULL,
                                       VK_MEMORY_ALLOCATE_DEVICE_ADDRESS_BIT, 0 };
    VkMemoryAllocateInfo mai = { VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO, &mafi, mr.size, (uint32_t)mt };
    if (!host_visible) {
        uint64_t bbud = 0, bused = 0, bfree = 0; int bmeas = 0;
        int bgate = nvmtl_vk_vram_wall(mr.size, &bfree, &bbud, &bused, &bmeas);
        VkResult br = bgate ? VK_ERROR_OUT_OF_DEVICE_MEMORY
                            : nvmtl_opaque_AllocateMemory(g_dev, &mai, NULL, &out->mem);
        if (br != VK_SUCCESS) {
            g_buf_vram_refused++;
            bpark_drain(0); tpark_drain();
            nvlog("vk: private buffer of %zu bytes REFUSED VRAM (%s) -> %d: %llu MB free, %llu MB headroom, "
                  "heapUsage %llu of budget %llu MB (%s), %llu buffers live, %llu refused so far "
                  "- the caller places it in system memory",
                  size, bgate ? "our soft gate" : "RM refused it", br,
                  (unsigned long long)(bfree >> 20), (unsigned long long)(NVMTL_VRAM_HEADROOM >> 20),
                  (unsigned long long)(bused >> 20), (unsigned long long)(bbud >> 20),
                  bmeas ? "measured" : "estimated",
                  (unsigned long long)(g_buf_made - g_buf_gone),
                  (unsigned long long)g_buf_vram_refused);
            return -1;
        }
    } else VKCK(nvmtl_opaque_AllocateMemory(g_dev, &mai, NULL, &out->mem), "vkAllocateMemory(buffer)");
    out->alloc = mr.size; out->mtype1 = mt + 1;
    if (!host_visible) nvmtl_vk_budget_charge(mr.size);
    VKCK(pvkBindBufferMemory(g_dev, out->buf, out->mem, 0), "vkBindBufferMemory");
    if (host_visible) { VkResult mr_ = pvkMapMemory(g_dev, out->mem, 0, VK_WHOLE_SIZE, 0, &out->map); if (mr_ != VK_SUCCESS) {
        nvlog("vk: vkMapMemory -> %d with %llu buffers live (%llu made, %llu gone), %zu bytes allocated, memory type %d", mr_,
              (unsigned long long)(g_buf_made - g_buf_gone), (unsigned long long)g_buf_made, (unsigned long long)g_buf_gone, g_alloc_bytes, mt);
        return -1; } }
    out->ab = 1 + (host_visible ? NVMTL_AB_BUF_SHARED : NVMTL_AB_BUF_PRIVATE);   /* newBufferWithLength: retags a Managed one */
    g_alloc_bytes += mr.size; ab_move(out->ab - 1, mr.size, 0);
    g_buf_made++;
    if ((g_buf_made & 0xFFF) == 0) nvlog("buffer census: %llu made, %llu gone, %llu live, %zu bytes allocated; pool %llu blocks, %llu pooled live, %llu bytes in ranges",
        (unsigned long long)g_buf_made, (unsigned long long)g_buf_gone, (unsigned long long)(g_buf_made - g_buf_gone), g_alloc_bytes,
        (unsigned long long)g_pool_blocks, (unsigned long long)g_pool_live, (unsigned long long)g_pool_bytes);
    { static int said[3]; const int k = cached ? 2 : !!host_visible; if (!said[k]) { said[k] = 1;
        nvlog("vk: buffers (host_visible=%d%s) take memory type %d flags 0x%x heap %u", host_visible, cached ? ", readback" : "", mt,
              g_memp.memoryTypes[mt].propertyFlags, g_memp.memoryTypes[mt].heapIndex); } }
    return 0;
}

size_t nvmtl_vk_host_import_align(void) { return g_host_align; }
const char *nvmtl_image_ident(const void *addr, char *out, size_t n)
{
    Dl_info di;
    if (!out || !n) return "";
    snprintf(out, n, "?");
    if (!addr || !dladdr(addr, &di) || !di.dli_fbase) return out;
    const char *path = di.dli_fname ? di.dli_fname : "?";
    const struct mach_header_64 *mh = (const struct mach_header_64 *)di.dli_fbase;
    if (mh->magic != MH_MAGIC_64) { snprintf(out, n, "not-64-bit %s", path); return out; }
    const struct load_command *lc = (const struct load_command *)(mh + 1);
    for (uint32_t i = 0; i < mh->ncmds && lc->cmdsize; i++, lc = (const struct load_command *)((const char *)lc + lc->cmdsize)) {
        if (lc->cmd != LC_UUID) continue;
        const uint8_t *u = ((const struct uuid_command *)lc)->uuid;
        snprintf(out, n, "%02X%02X%02X%02X-%02X%02X-%02X%02X-%02X%02X-%02X%02X%02X%02X%02X%02X %s", u[0], u[1], u[2], u[3], u[4], u[5],
                 u[6], u[7], u[8], u[9], u[10], u[11], u[12], u[13], u[14], u[15], path);
        return out;
    }
    snprintf(out, n, "no-uuid %s", path);
    return out;
}

// #676: xe wires a writable userptr binding for writing and refuses pages the task may only read (EPERM, as Linux's
// hmm_range_fault). ANV (mesa 9009) binds such a range read-only, decided by this same walk; the plugin keeps the GPU
// from writing it. A hole in the range is not read-only: the import fails as before.
int nvmtl_host_range_readonly(const void *ptr, size_t size)
{
    mach_vm_address_t addr = (uintptr_t)ptr; const mach_vm_address_t end = addr + size;
    while (addr < end) {
        mach_vm_address_t region = addr; mach_vm_size_t rsize = 0;
        vm_region_basic_info_data_64_t info; mach_msg_type_number_t count = VM_REGION_BASIC_INFO_COUNT_64; mach_port_t obj = MACH_PORT_NULL;
        if (mach_vm_region(mach_task_self(), &region, &rsize, VM_REGION_BASIC_INFO_64, (vm_region_info_t)&info, &count, &obj) != KERN_SUCCESS
            || region > addr) return 0;
        if (!(info.protection & VM_PROT_WRITE)) return 1;
        addr = region + rsize;
    }
    return 0;
}
static _Atomic uint64_t g_import_rw, g_import_ro;
void nvmtl_vk_host_import_counts(uint64_t out[2]) { out[0] = atomic_load(&g_import_rw); out[1] = atomic_load(&g_import_ro); }
int nvmtl_vk_buffer_import_host(void *ptr, size_t size, nvk_buffer *out)
{
    if (nvmtl_vk_init()) return -1;
    memset(out, 0, sizeof *out);
    if (!g_host_import || !pvkGetMemoryHostPointerPropertiesEXT || !g_host_align || !ptr || !size) return -1;
    if (((uintptr_t)ptr & (g_host_align - 1)) || (size & (g_host_align - 1))) {
        static int said; if (!said++) nvlog("vk: host-pointer import refused — ptr %p / size %zu are not both a multiple of %zu; that buffer is COPIED",
                                            ptr, size, g_host_align);
        return -1;
    }
    VkMemoryHostPointerPropertiesEXT mhp = { VK_STRUCTURE_TYPE_MEMORY_HOST_POINTER_PROPERTIES_EXT, NULL, 0 };
    if (pvkGetMemoryHostPointerPropertiesEXT(g_dev, VK_EXTERNAL_MEMORY_HANDLE_TYPE_HOST_ALLOCATION_BIT_EXT, ptr, &mhp) != VK_SUCCESS
        || !mhp.memoryTypeBits) { nvlog("vk: this pointer reports no importable memory type"); return -1; }
    out->size = size;
    const int ro = nvmtl_host_range_readonly(ptr, size);
    VkExternalMemoryBufferCreateInfo emb = { VK_STRUCTURE_TYPE_EXTERNAL_MEMORY_BUFFER_CREATE_INFO, NULL,
                                             VK_EXTERNAL_MEMORY_HANDLE_TYPE_HOST_ALLOCATION_BIT_EXT };
    VkBufferCreateInfo bci = { VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO, &emb, 0, size,
        VK_BUFFER_USAGE_STORAGE_BUFFER_BIT | VK_BUFFER_USAGE_UNIFORM_BUFFER_BIT | VK_BUFFER_USAGE_VERTEX_BUFFER_BIT |
        VK_BUFFER_USAGE_INDEX_BUFFER_BIT | VK_BUFFER_USAGE_TRANSFER_SRC_BIT | VK_BUFFER_USAGE_TRANSFER_DST_BIT |
        VK_BUFFER_USAGE_INDIRECT_BUFFER_BIT | VK_BUFFER_USAGE_SHADER_DEVICE_ADDRESS_BIT | NVMTL_RT_BUFFER_USAGE,
        VK_SHARING_MODE_EXCLUSIVE, 0, NULL };
    if (nvmtl_opaque_CreateBuffer(g_dev, &bci, NULL, &out->buf) != VK_SUCCESS) {
        nvlog("vk: vkCreateBuffer refused an external-memory buffer of %zu bytes", size); out->buf = NULL; return -1; }
    VkMemoryRequirements mr; pvkGetBufferMemoryRequirements(g_dev, (VkBuffer)out->buf, &mr);
    int mt = memtype(mr.memoryTypeBits & mhp.memoryTypeBits,
                     VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT);
    if (mt < 0) { nvlog("vk: no host-visible memory type is both importable and valid for this buffer");
                  pvkDestroyBuffer(g_dev, (VkBuffer)out->buf, NULL); out->buf = NULL; return -1; }
    VkMemoryAllocateFlagsInfo mafi = { VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_FLAGS_INFO, NULL,
                                       VK_MEMORY_ALLOCATE_DEVICE_ADDRESS_BIT, 0 };
    VkImportMemoryHostPointerInfoEXT imp = { VK_STRUCTURE_TYPE_IMPORT_MEMORY_HOST_POINTER_INFO_EXT, &mafi,
                                             VK_EXTERNAL_MEMORY_HANDLE_TYPE_HOST_ALLOCATION_BIT_EXT, ptr };
    VkMemoryAllocateInfo mai = { VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO, &imp, size, (uint32_t)mt };
    if (nvmtl_opaque_AllocateMemory(g_dev, &mai, NULL, &out->mem) != VK_SUCCESS) {
        nvlog("vk: vkAllocateMemory refused the imported host pointer %p (%zu bytes, memory type %d)", ptr, size, mt);
        pvkDestroyBuffer(g_dev, (VkBuffer)out->buf, NULL); out->buf = NULL; out->mem = NULL; return -1; }
    if (pvkBindBufferMemory(g_dev, (VkBuffer)out->buf, (VkDeviceMemory)out->mem, 0) != VK_SUCCESS) {
        nvlog("vk: vkBindBufferMemory refused the imported allocation");
        pvkFreeMemory(g_dev, (VkDeviceMemory)out->mem, NULL); pvkDestroyBuffer(g_dev, (VkBuffer)out->buf, NULL);
        out->buf = NULL; out->mem = NULL; return -1; }
    out->map = ptr; out->alloc = size; out->imported = 1; out->readonly = ro; out->mtype1 = mt + 1;
    g_alloc_bytes += size; ab_move(NVMTL_AB_IMPORT, size, 0); g_buf_made++;
    const uint64_t nrw = ro ? atomic_load(&g_import_rw) : atomic_fetch_add(&g_import_rw, 1) + 1,
                   nro = ro ? atomic_fetch_add(&g_import_ro, 1) + 1 : atomic_load(&g_import_ro);
    { static int said; if (!said++) nvlog("vk: imported the caller's pages as device memory — %zu bytes at %p, memory type %d", size, ptr, mt); }
    if (ro && (nro <= 8 || nro % 2000 == 0))
        nvlog("#676: %zu bytes at %p are mapped read-only: imported and bound read-only (read-only %llu, writable %llu)",
              size, ptr, (unsigned long long)nro, (unsigned long long)nrw);
    return 0;
}

// Per thread: [0] stages uploads (write-combined), [1] stages readbacks (host-cached, see nvmtl_vk_buffer_create_body).
static pthread_key_t g_stage_key[2]; static pthread_once_t g_stage_once = PTHREAD_ONCE_INIT;
static void nvmtl_stage_free(void *p) { nvk_buffer *b = p; nvmtl_vk_buffer_destroy(b); free(b); }
static void nvmtl_stage_key_make(void) { for (int k = 0; k < 2; k++) if (pthread_key_create(&g_stage_key[k], nvmtl_stage_free)) nvlog("stage: pthread_key_create FAILED"); }
static int nvmtl_vk_stage(nvk_queue *q, size_t size, int readback, nvk_buffer *out)
{
    (void)q; pthread_once(&g_stage_once, nvmtl_stage_key_make);
    const pthread_key_t key = g_stage_key[!!readback];
    nvk_buffer *s = pthread_getspecific(key);
    if (!s) { s = calloc(1, sizeof *s); if (!s) return -1; if (pthread_setspecific(key, s)) { free(s); nvlog("stage: pthread_setspecific FAILED"); return -1; } }
    if (s->buf && s->size >= size) { *out = *s; return 0; }
    nvmtl_vk_buffer_destroy(s); memset(s, 0, sizeof *s);
    if (nvmtl_vk_buffer_create(size, readback ? 3 : 1, s)) { memset(s, 0, sizeof *s); return -1; }
    *out = *s;
    return 0;
}

int nvmtl_vk_format_is_storage(uint32_t vkfmt)
{
    static void (*fp)(VkPhysicalDevice, VkFormat, VkFormatProperties *); static int tried;
    if (nvmtl_vk_init()) return 0;
    if (!tried) { tried = 1; fp = (void (*)(VkPhysicalDevice, VkFormat, VkFormatProperties *))pvkGetInstanceProcAddr(g_inst, "vkGetPhysicalDeviceFormatProperties");
                  if (!fp) nvlog("vk: vkGetPhysicalDeviceFormatProperties is missing — NO texture can be a storage image"); }
    if (!fp) return 0;
    VkFormatProperties fpz; memset(&fpz, 0, sizeof fpz); fp(g_pdev, (VkFormat)vkfmt, &fpz);
    return (fpz.optimalTilingFeatures & VK_FORMAT_FEATURE_STORAGE_IMAGE_BIT) != 0;
}
// #128: an optimal image of the format renders, blends and filters, and a linear one (an IOSurface alias) renders and
// samples.
int nvmtl_vk_format_renderable(uint32_t vkfmt)
{
    if (nvmtl_vk_init()) return 0;
    PFN_vkGetPhysicalDeviceFormatProperties gfp = (PFN_vkGetPhysicalDeviceFormatProperties)pvkGetInstanceProcAddr(g_inst, "vkGetPhysicalDeviceFormatProperties");
    if (!gfp) return 0;
    VkFormatProperties fp; memset(&fp, 0, sizeof fp); gfp(g_pdev, (VkFormat)vkfmt, &fp);
    const VkFormatFeatureFlags opt = VK_FORMAT_FEATURE_COLOR_ATTACHMENT_BIT | VK_FORMAT_FEATURE_COLOR_ATTACHMENT_BLEND_BIT
        | VK_FORMAT_FEATURE_SAMPLED_IMAGE_BIT | VK_FORMAT_FEATURE_SAMPLED_IMAGE_FILTER_LINEAR_BIT;
    const VkFormatFeatureFlags lin = VK_FORMAT_FEATURE_COLOR_ATTACHMENT_BIT | VK_FORMAT_FEATURE_SAMPLED_IMAGE_BIT;
    return (fp.optimalTilingFeatures & opt) == opt && (fp.linearTilingFeatures & lin) == lin;
}
static int nvmtl_vk_cube_compat(uint32_t mtl_type, uint32_t w, uint32_t h, uint32_t layers)
{ return mtl_type == 3 && w == h && w <= 0x8000 && layers >= 6; }
static int nvmtl_vk_3d_slice_ok(VkFormat fmt, VkImageUsageFlags usage)
{
    static PFN_vkGetPhysicalDeviceImageFormatProperties2 gif; static int tried;
    if (!tried) { tried = 1;
        gif = (PFN_vkGetPhysicalDeviceImageFormatProperties2)pvkGetInstanceProcAddr(g_inst, "vkGetPhysicalDeviceImageFormatProperties2");
        if (!gif) nvlog("vk: vkGetPhysicalDeviceImageFormatProperties2 is MISSING — no 3D texture can take a per-slice attachment view"); }
    if (!gif) return 0;
    VkPhysicalDeviceImageFormatInfo2 in = { VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_IMAGE_FORMAT_INFO_2, NULL, fmt,
        VK_IMAGE_TYPE_3D, VK_IMAGE_TILING_OPTIMAL, usage,
        VK_IMAGE_CREATE_MUTABLE_FORMAT_BIT | VK_IMAGE_CREATE_2D_ARRAY_COMPATIBLE_BIT };
    VkImageFormatProperties2 props = { VK_STRUCTURE_TYPE_IMAGE_FORMAT_PROPERTIES_2 };
    VkResult r = gif(g_pdev, &in, &props);
    static int said;
    if (r != VK_SUCCESS && said++ < 4)
        nvlog("vk: a 3D VkFormat %u usage 0x%x cannot take 2D_ARRAY_COMPATIBLE (VkResult %d) — its depthPlane attachments stay REFUSED",
              (unsigned)fmt, (unsigned)usage, (int)r);
    return r == VK_SUCCESS;
}
static void nvmtl_vk_image_mutable(VkImageCreateInfo *ici, nvk_image *out)
{
    ici->flags |= VK_IMAGE_CREATE_MUTABLE_FORMAT_BIT;
    if (ici->imageType == VK_IMAGE_TYPE_2D && ici->samples == VK_SAMPLE_COUNT_1_BIT
        && nvmtl_vk_cube_compat(out->mtl_type, ici->extent.width, ici->extent.height, ici->arrayLayers))
        ici->flags |= VK_IMAGE_CREATE_CUBE_COMPATIBLE_BIT;
    if (ici->imageType == VK_IMAGE_TYPE_3D && (ici->usage & VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT)
        && nvmtl_vk_3d_slice_ok(ici->format, ici->usage))
        ici->flags |= VK_IMAGE_CREATE_2D_ARRAY_COMPATIBLE_BIT;
    out->vkflags = (uint32_t)ici->flags; out->usage = nvmtl_coverage_feedback_usage(ici);
}
static int nvmtl_vk_view_guard(const nvk_image *img, uint32_t vkfmt, int a8, VkImageViewType vt, uint32_t levelCount,
                               VkImageViewUsageCreateInfo *uci, const char *who)
{
    const uint32_t t = img->mtl_type;
    int ok;
    switch (vt) {
        case VK_IMAGE_VIEW_TYPE_1D: case VK_IMAGE_VIEW_TYPE_1D_ARRAY: ok = t <= 1; break;
        case VK_IMAGE_VIEW_TYPE_2D: case VK_IMAGE_VIEW_TYPE_2D_ARRAY:
            ok = (t >= 2 && t <= 6) || t == 8
              || (t == 7 && (img->vkflags & VK_IMAGE_CREATE_2D_ARRAY_COMPATIBLE_BIT) && levelCount == 1); break;
        case VK_IMAGE_VIEW_TYPE_3D: ok = t == 7; break;
        case VK_IMAGE_VIEW_TYPE_CUBE: case VK_IMAGE_VIEW_TYPE_CUBE_ARRAY:
            ok = t == 5 || t == 6 || (img->vkflags & VK_IMAGE_CREATE_CUBE_COMPATIBLE_BIT) != 0; break;
        default: ok = 0; break;
    }
    if (!ok) { nvlog("%s: view type %d of a textureType-%u image refused (NVK asserts on it)", who, (int)vt, t); return -1; }
    if (vkfmt == img->fmt) return 0;
    if (!(img->vkflags & VK_IMAGE_CREATE_MUTABLE_FORMAT_BIT)) {
        nvlog("%s: view format %u of a format-%u image that is not mutable (depth / buffer texture) refused", who, vkfmt, img->fmt); return -1; }
    if (img->vpair && vkfmt != img->vpair) {
        nvlog("%s: view format %u of a buffer texture (format %u) refused - its image lists only its sRGB/linear pair %u", who, vkfmt, img->fmt, img->vpair); return -1; }
    uint32_t bw = 1, bh = 1, bb = 0;
    if (img->bw > 1 && !nvmtl_vk_format_block(vkfmt, &bw, &bh, &bb) && levelCount != 1) {
        nvlog("%s: uncompressed view of a block-compressed image over %u levels refused (NVK allows 1)", who, levelCount); return -1; }
    if (!(img->usage & VK_IMAGE_USAGE_STORAGE_BIT) || (!a8 && nvmtl_vk_format_is_storage(vkfmt))) return 0;
    *uci = (VkImageViewUsageCreateInfo){ VK_STRUCTURE_TYPE_IMAGE_VIEW_USAGE_CREATE_INFO, NULL,
                                         (VkImageUsageFlags)(img->usage & ~(uint32_t)VK_IMAGE_USAGE_STORAGE_BIT) };
    return 1;
}
static uint32_t nvmtl_spirv_stex_hi(const void *p, size_t n)
{
    enum { STEX0 = 480, NSTEX = 128 };
    const uint32_t *w = (const uint32_t *)p; size_t nw = n / 4; uint32_t hi = 0;
    if (!p || nw < 5 || w[0] != 0x07230203u) return 0;
    for (size_t i = 5; i < nw; ) {
        uint32_t wc = w[i] >> 16, op = w[i] & 0xffffu;
        if (!wc || i + wc > nw) break;
        if (op == 71 && wc == 4 && w[i + 2] == 33) {
            uint32_t b = w[i + 3];
            if (b >= STEX0 && b < STEX0 + NSTEX && b - STEX0 + 1 > hi) hi = b - STEX0 + 1;
        }
        i += wc;
    }
    return hi;
}
int nvmtl_vk_image_create_mips(uint32_t w, uint32_t h, int bgra, uint32_t mips, nvk_image *out)
{
    return nvmtl_vk_image_create_ex(w, h, bgra ? VK_FORMAT_B8G8R8A8_UNORM : VK_FORMAT_R8G8B8A8_UNORM, 4, 0, mips, out);
}
int nvmtl_vk_image_create_ex(uint32_t w, uint32_t h, uint32_t vkfmt, uint32_t bpp, int a8, uint32_t mips, nvk_image *out)
{
    return nvmtl_vk_image_create_ex2(w, h, vkfmt, bpp, a8, mips, 0, out);
}
int nvmtl_vk_image_create_ex2(uint32_t w, uint32_t h, uint32_t vkfmt, uint32_t bpp, int a8, uint32_t mips, int storage, nvk_image *out)
{
    return nvmtl_vk_image_create_typed(w, h, vkfmt, bpp, a8, mips, storage, 2, 1, out);
}
uint64_t nvmtl_vk_vram_bytes(void)
{
    uint64_t best = 0;
    for (uint32_t i = 0; i < g_memp.memoryHeapCount; i++)
        if ((g_memp.memoryHeaps[i].flags & VK_MEMORY_HEAP_DEVICE_LOCAL_BIT) && g_memp.memoryHeaps[i].size > best) best = g_memp.memoryHeaps[i].size;
    return best;
}
void nvmtl_vk_mem_split(uint64_t *vram, uint64_t *sys) { if (vram) *vram = g_vram_bytes; if (sys) *sys = g_sys_bytes; }
static int nvmtl_vk_vram_budget(uint64_t *budget, uint64_t *used)
{
    static uint64_t cb, cu, when; static int measured;
    uint64_t now = clock_gettime_nsec_np(CLOCK_MONOTONIC_RAW);
    if (!when || g_budget_stale || now - when > 50000000ull) {
        g_budget_stale = 0;
        uint32_t heap = 0; uint64_t best = 0;
        for (uint32_t i = 0; i < g_memp.memoryHeapCount; i++)
            if ((g_memp.memoryHeaps[i].flags & VK_MEMORY_HEAP_DEVICE_LOCAL_BIT) && g_memp.memoryHeaps[i].size > best) { best = g_memp.memoryHeaps[i].size; heap = i; }
        measured = 0; cb = best * 7 / 10; cu = g_vram_bytes;
        if (g_budget_ext && pvkGetPhysicalDeviceMemoryProperties2) {
            VkPhysicalDeviceMemoryBudgetPropertiesEXT b = { VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_MEMORY_BUDGET_PROPERTIES_EXT, NULL, { 0 }, { 0 } };
            VkPhysicalDeviceMemoryProperties2 mp = { VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_MEMORY_PROPERTIES_2, &b, { 0 } };
            pvkGetPhysicalDeviceMemoryProperties2(g_pdev, &mp);
            if (b.heapBudget[heap]) { cb = b.heapBudget[heap]; cu = b.heapUsage[heap]; measured = 1; }
        }
        when = now;
        g_budget_delta = 0;
    }
    *budget = cb; *used = cu; return measured;
}
static int nvmtl_vk_vram_wall0(uint64_t want, uint64_t *freev_out, uint64_t *bud_out, uint64_t *used_out, int *measured_out);
uint64_t (*nvmtl_reclaim_hook)(uint64_t need);
void (*nvmtl_res2_pressure_hook)(uint64_t want);
uint64_t (*nvmtl_res2_evict_hook)(uint64_t want);
static uint64_t g_res2_evict_calls, g_res2_evict_won;
static int nvmtl_res2_evict_off(void) {
    static int off = -1;
    if (off < 0) { const char *e = getenv("NVMTL_NO_RES2_EVICT"); off = (e && *e && *e != '0') ? 1 : 0; }
    return off;
}
static __thread int t_in_reclaim;
static uint64_t g_res1_calls, g_res1_credit, g_res1_seen_free, g_res1_admit;
static int nvmtl_vk_vram_wall(uint64_t want, uint64_t *freev_out, uint64_t *bud_out, uint64_t *used_out, int *measured_out)
{
    uint64_t fv = 0, bd = 0, us = 0; int ms = 0;
    int gate = nvmtl_vk_vram_wall0(want, &fv, &bd, &us, &ms);
    if (fv > g_res1_seen_free) { uint64_t up = fv - g_res1_seen_free; g_res1_credit = g_res1_credit > up ? g_res1_credit - up : 0; }
    g_res1_seen_free = fv;
    if (gate && nvmtl_reclaim_hook && !t_in_reclaim && nvmtl_vk_can_spill()) {
        uint64_t need = want + NVMTL_VRAM_HEADROOM > fv + g_res1_credit ? want + NVMTL_VRAM_HEADROOM - fv - g_res1_credit : 0;
        if (need) {
            t_in_reclaim = 1; g_res1_calls++;
            g_res1_credit += nvmtl_reclaim_hook(need);
            t_in_reclaim = 0;
        }
        if (ms && want + NVMTL_VRAM_HEADROOM <= fv + g_res1_credit) {
            g_res1_credit = g_res1_credit > want ? g_res1_credit - want : 0; g_res1_admit++; gate = 0;
            { static unsigned said; if (said++ < 8 || said % 1000 == 0)
                nvlog("residency (res1): %llu MB admitted to VRAM on purged bytes RM has not shown yet (free %llu MB, credit left %llu MB, %llu admitted)",
                      (unsigned long long)(want >> 20), (unsigned long long)(fv >> 20), (unsigned long long)(g_res1_credit >> 20),
                      (unsigned long long)g_res1_admit); }
        }
    }
    if (gate && nvmtl_res2_pressure_hook && !t_in_reclaim && nvmtl_vk_can_spill()) nvmtl_res2_pressure_hook(want);
    if (gate && nvmtl_res2_evict_hook && !t_in_reclaim && !nvmtl_res2_evict_off() && nvmtl_vk_can_spill()) {
        t_in_reclaim = 1;
        const uint64_t freed = nvmtl_res2_evict_hook(want);
        t_in_reclaim = 0;
        if (freed) {
            g_budget_stale = 1;
            const int g2 = nvmtl_vk_vram_wall0(want, &fv, &bd, &us, &ms);
            if (!g2) { gate = 0; g_res2_evict_won++;
                { static unsigned said; if (said++ < 8 || said % 4096 == 0)
                    nvlog("residency (res2): evicted %llu MB on the allocating thread and ADMITTED a %llu MB "
                          "resource to VRAM (free now %llu MB; Apple's order - the newest wins the card; %llu admitted)",
                          (unsigned long long)(freed >> 20), (unsigned long long)(want >> 20),
                          (unsigned long long)(fv >> 20), (unsigned long long)g_res2_evict_won); } }
            g_res2_evict_calls++;
        }
    }
    if (freev_out) *freev_out = fv;
    if (bud_out) *bud_out = bd;
    if (used_out) *used_out = us;
    if (measured_out) *measured_out = ms;
    return gate;
}
static int nvmtl_vk_vram_wall0(uint64_t want, uint64_t *freev_out, uint64_t *bud_out, uint64_t *used_out, int *measured_out)
{
    uint64_t bud = 0, used = 0;
    int measured = nvmtl_vk_vram_budget(&bud, &used);
    uint64_t card = nvmtl_vk_vram_bytes();
    uint64_t inv = bud / 9 * 10;
    uint64_t freev = card;
    uint64_t head = NVMTL_VRAM_HEADROOM;
    int gate;
    const uint64_t delta = atomic_load_explicit(&g_budget_delta, memory_order_relaxed);
    if (!measured || !bud) gate = (used + delta + want + head > bud);
    else if (inv >= card) gate = 0;
    else { freev = inv > used ? inv - used : 0;

           freev = freev > delta ? freev - delta : 0;
           gate = (want + head > freev); }
    if (freev_out) *freev_out = freev;
    if (bud_out) *bud_out = bud;
    if (used_out) *used_out = used;
    if (measured_out) *measured_out = measured;
    return gate;
}
static uint64_t nvmtl_vk_working_set_discrete(void);
/* #117: recommendedMaxWorkingSetSize. On unified memory the one heap's measured budget, no card reserves
   (nvmtl_mm_working_set); otherwise, and with bigsurf-metal-unified=0, the discrete formula below. */
uint64_t nvmtl_vk_working_set(void)
{
    if (nvmtl_vk_init()) return 2ull << 30;
    const nvmtl_mem_model *m = nvmtl_vk_mem_model();
    if (!m->unified) return nvmtl_vk_working_set_discrete();
    uint64_t b = 0, u = 0; const int ms = nvmtl_vk_vram_budget(&b, &u);
    return nvmtl_mm_working_set(m, nvmtl_vk_vram_bytes(), b, ms, 0);
}
/* The inputs of both figures, for the device's start line: heap size, measured budget and use, the discrete figure. */
void nvmtl_vk_mem_figures(uint64_t *heap, uint64_t *budget, uint64_t *used, int *measured, uint64_t *ws_discrete)
{
    *heap = *budget = *used = *ws_discrete = 0; *measured = 0;
    if (nvmtl_vk_init()) return;
    *measured = nvmtl_vk_vram_budget(budget, used);
    *heap = nvmtl_vk_vram_bytes();
    *ws_discrete = nvmtl_vk_working_set_discrete();
}
static uint64_t nvmtl_vk_working_set_discrete(void)
{
    uint64_t b = 0, u = 0;
    { static int res2 = -1; if (res2 < 0) { const char *e = getenv("NVMTL_NO_RES2"), *w = getenv("NVMTL_RES2_WS");
          res2 = !(w && w[0] == '0') && g_sparse && !(e && e[0] == '1'); }
      if (res2 && nvmtl_vk_vram_bytes()) return nvmtl_vk_vram_bytes(); }
    nvmtl_vk_vram_budget(&b, &u);
    static long long ovr = -2; if (ovr == -2) { const char *e = getenv("NVMTL_VRAM_WS_NONIMAGE_MB"); ovr = (e && *e) ? atoll(e) : -1; }
    uint64_t nonimg = ovr >= 0 ? (uint64_t)ovr << 20 : NVMTL_VRAM_NONIMAGE;
    const uint64_t vram = atomic_load_explicit(&g_vram_bytes, memory_order_relaxed);
    if (u > vram && u - vram > nonimg) nonimg = u - vram;
    uint64_t reserve = NVMTL_VRAM_HEADROOM + nonimg;
    uint64_t room = b > reserve ? b - reserve : 0;
    { static long long pct = -2; if (pct == -2) { const char *e = getenv("NVMTL_WS_FILL_PCT"); pct = (e && *e) ? atoll(e) : 92;
          if (pct < 50 || pct > 100) pct = 92; }
      room = room / 100 * (uint64_t)pct; }
    return room > (1ull << 30) ? room : (1ull << 30);
}
unsigned long long nvmtl_tex_objs_live(void);
unsigned long long nvmtl_tex_objs_released(void);
static void nvmtl_vk_image_census(void)
{
    if ((g_img_made & 0xFFF) == 0)
    { uint64_t bud = 0, used = 0; int m = nvmtl_vk_vram_budget(&bud, &used);
        const uint64_t vram = atomic_load_explicit(&g_vram_bytes, memory_order_relaxed);
        const uint64_t aligned = atomic_load_explicit(&g_img_align, memory_order_relaxed);
        nvlog("image accounting: VRAM images asked %llu MB, 64K-aligned %llu MB (+%llu waste); system images %llu -> %llu MB; all our allocations %llu MB (BAR1 %llu MB); NVK charges heap0 %llu MB -> NON-IMAGE %llu MB",
              (unsigned long long)(vram >> 20), (unsigned long long)(aligned >> 20),
              (unsigned long long)((aligned > vram ? aligned - vram : 0) >> 20),
              (unsigned long long)(g_sys_bytes >> 20), (unsigned long long)(g_sys_align >> 20),
              (unsigned long long)(((uint64_t)g_alloc_bytes) >> 20), (unsigned long long)(g_bar1_bytes >> 20),
              (unsigned long long)(used >> 20),
              (unsigned long long)((used > aligned ? used - aligned : 0) >> 20));
        nvlog("image census: %llu made, %llu gone, %llu live; VRAM %llu MB, system memory %llu MB (%llu spilled); card %llu MB; budget %llu MB used %llu MB (%s); MTLTexture objects %llu live, %llu released",
              (unsigned long long)g_img_made, (unsigned long long)g_img_gone, (unsigned long long)(g_img_made - g_img_gone),
              (unsigned long long)(g_vram_bytes >> 20), (unsigned long long)(g_sys_bytes >> 20), (unsigned long long)g_spilled,
              (unsigned long long)(nvmtl_vk_vram_bytes() >> 20), (unsigned long long)(bud >> 20), (unsigned long long)(used >> 20), m ? "measured" : "estimated",
              nvmtl_tex_objs_live(), nvmtl_tex_objs_released()); }
}
static _Thread_local int t_img_mt = -1;   /* #922 SM2: the memory type nvmtl_vk_alloc_image_mem's success used */
/* Xe2 compression (#716, nvmtl_mem_model.h): the texture whose image this thread creates next asked for compressed
   memory (nvmtl_mm_tex_compressed). Set and cleared by the texture's creation around one image create call, as
   nvmtl_vk_mem_bucket_next is; every other image (depth, an IOSurface's pages, a heap's memory) is made with it 0. */
static _Thread_local int t_img_ccs;
void nvmtl_vk_image_ccs_next(int on) { t_img_ccs = on; }
static _Atomic uint64_t g_ccs_images, g_ccs_bytes;   /* images on the compressed type and their memory; nvmtl_vk_ccs_counts */
void nvmtl_vk_ccs_counts(uint64_t out[2])
{ out[0] = atomic_load_explicit(&g_ccs_images, memory_order_relaxed); out[1] = atomic_load_explicit(&g_ccs_bytes, memory_order_relaxed); }
/* The memory type for an image's own allocation, see nvmtl_mm_image_type. A refused allocation's second try
   (nvmtl_vk_spill_type) is plain memory: the image then lives without CCS, as every image does on a plain type. */
static int nvmtl_image_memtype(uint32_t bits)
{ return nvmtl_mm_image_type(g_mt_flags, g_mt_heaps, g_memp.memoryTypeCount, bits, t_img_ccs); }
static void nvmtl_ccs_note(int mt, uint32_t bits, uint64_t bytes)
{
    if (!t_img_ccs || mt < 0 || mt == nvmtl_mm_image_type(g_mt_flags, g_mt_heaps, g_memp.memoryTypeCount, bits, 0)) return;
    atomic_fetch_add_explicit(&g_ccs_bytes, bytes, memory_order_relaxed);
    const uint64_t n = atomic_fetch_add_explicit(&g_ccs_images, 1, memory_order_relaxed) + 1;
    if (n <= 4 || !(n & (n - 1)))
        nvlog("vk: Xe2 compression (#716): %llu image(s), %llu MB so far on compressed memory type %d (this one %llu KB)",
              (unsigned long long)n, (unsigned long long)(atomic_load_explicit(&g_ccs_bytes, memory_order_relaxed) >> 20), mt,
              (unsigned long long)(bytes >> 10));
}
static VkResult nvmtl_vk_alloc_image_mem(const VkMemoryRequirements *mr, VkDeviceMemory *mem, uint32_t *sysmem, const char *what)
{
    *sysmem = 0;
    int mt = nvmtl_image_memtype(mr->memoryTypeBits);
    if (mt < 0) { nvlog("vk: no device-local memory type for the %s image", what); return VK_ERROR_OUT_OF_DEVICE_MEMORY; }
    VkMemoryAllocateInfo mai = { VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO, NULL, mr->size, (uint32_t)mt };
    uint64_t bud = 0, used = 0, freev = 0; int measured = 0;
    int gate = nvmtl_vk_vram_wall(mr->size, &freev, &bud, &used, &measured);
    VkResult r = VK_ERROR_OUT_OF_DEVICE_MEMORY;
    t_img_mt = -1;
    if (!gate) r = pvkAllocateMemory(g_dev, &mai, NULL, mem);
    else nvlog("vk: soft VRAM gate: %llu MB free on the card, this %s image wants %llu MB + %llu MB headroom -> SYSTEM MEMORY (heapUsage %llu of budget %llu MB, %s)",
               (unsigned long long)(freev >> 20), what, (unsigned long long)(mr->size >> 20),
               (unsigned long long)(NVMTL_VRAM_HEADROOM >> 20), (unsigned long long)(used >> 20),
               (unsigned long long)(bud >> 20), measured ? "measured" : "estimated");
    if (r == VK_ERROR_OUT_OF_DEVICE_MEMORY && nvmtl_res2_evict_hook && !t_in_reclaim && !nvmtl_res2_evict_off() && nvmtl_vk_can_spill()) {
        t_in_reclaim = 1;
        const uint64_t freed = nvmtl_res2_evict_hook(mr->size | (1ull << 63));
        t_in_reclaim = 0;
        if (freed) {
            mai.memoryTypeIndex = (uint32_t)mt;
            r = pvkAllocateMemory(g_dev, &mai, NULL, mem);
            g_res2_evict_calls++; if (r == VK_SUCCESS) g_res2_evict_won++;
            { static unsigned said; if (said++ < 8 || said % 4096 == 0)
                nvlog("residency (res2): evicted %llu MB on the allocating thread for a %llu MB %s image -> %s "
                      "(%llu of %llu retries won the card)",
                      (unsigned long long)(freed >> 20), (unsigned long long)(mr->size >> 20), what,
                      r == VK_SUCCESS ? "VRAM" : "still system memory",
                      (unsigned long long)g_res2_evict_won, (unsigned long long)g_res2_evict_calls); }
        }
    }
    if (r == VK_ERROR_OUT_OF_DEVICE_MEMORY) tpark_drain();   /* R6: this image goes to system memory; the parked ones leave VRAM */
    if (r == VK_ERROR_OUT_OF_DEVICE_MEMORY) {
        int same = 0; const int mt2 = nvmtl_vk_spill_type(mr->memoryTypeBits, &same);
        if (mt2 >= 0) { mai.memoryTypeIndex = (uint32_t)mt2; r = pvkAllocateMemory(g_dev, &mai, NULL, mem); if (r == VK_SUCCESS) *sysmem = !same; }
        if (r == VK_SUCCESS && same) {
            /* #117: one heap - "system memory" is the heap the gate refused; the image stays device-local. */
            static unsigned said; if (said++ < 4 || said % 4096 == 0)
                nvlog("vk: %s image of %llu MB placed in the only heap after our soft gate refused it (heapUsage %llu of budget %llu MB, %u so far)",
                      what, (unsigned long long)(mr->size >> 20), (unsigned long long)(used >> 20), (unsigned long long)(bud >> 20), said);
        } else if (r == VK_SUCCESS) { g_spilled++;
            if (nvmtl_purge_report_hook) nvmtl_purge_report_hook(what);
            nvlog("vk: %s image SPILLED to system memory (%s): images hold %llu MB VRAM + %llu MB system, heapUsage %llu MB, %llu MB free, %llu spilled so far",
                  what, gate ? "our soft gate" : "RM refused it",
                  (unsigned long long)(g_vram_bytes >> 20), (unsigned long long)(g_sys_bytes >> 20),
                  (unsigned long long)(used >> 20), (unsigned long long)(freev >> 20),
                  (unsigned long long)g_spilled); }
        else nvlog("vk: %s image: VRAM full and no system-memory type takes it (bits 0x%x) -> %d", what, mr->memoryTypeBits, r);
    }
    if (r == VK_SUCCESS) { t_img_mt = (int)mai.memoryTypeIndex; nvmtl_ccs_note(t_img_mt, mr->memoryTypeBits, mr->size); }
    return r;
}
/* #920 (SM0): image memory taken from the kernel (ANV makes a BO per vkAllocateMemory), for WindowServer's cpu: line */
static _Atomic uint64_t g_kmem_n, g_kmem_ticks, g_kmem_max, g_kmem_reused;
static void tpark_trace_report(void);
static void tpark_trace_foreground(const nvmtl_kmem_slow *event);
void nvmtl_vk_kmem_take(uint64_t out[4])
{
    tpark_trace_report();
    out[0] = atomic_exchange_explicit(&g_kmem_n, 0, memory_order_relaxed);
    out[1] = atomic_exchange_explicit(&g_kmem_ticks, 0, memory_order_relaxed);
    out[2] = atomic_exchange_explicit(&g_kmem_max, 0, memory_order_relaxed);
    out[3] = atomic_exchange_explicit(&g_kmem_reused, 0, memory_order_relaxed);
}
/* #970: the class of each allocation (nvmtl_vk.h NVMTL_KC_*). made: allocations of a (bucket, memory type) so far;
   freed: its memory freed and not taken back yet. big: bytes << 3 | class of the largest since the last take. */
static _Atomic uint64_t g_kmem_class[NVMTL_KC_N], g_kmem_big;
static _Atomic uint32_t g_mb_made[NVMTL_TEX_PARK_BS * NVMTL_TEX_PARK_MT], g_mb_freed[NVMTL_TEX_PARK_BS * NVMTL_TEX_PARK_MT];
void nvmtl_vk_kmem_class_take(uint64_t out[NVMTL_KC_N + 2])
{
    for (unsigned k = 0; k < NVMTL_KC_N; k++) out[k] = atomic_exchange_explicit(&g_kmem_class[k], 0, memory_order_relaxed);
    const uint64_t big = atomic_exchange_explicit(&g_kmem_big, 0, memory_order_relaxed);
    out[NVMTL_KC_N] = big >> 3; out[NVMTL_KC_N + 1] = big & 7;
}
static void kmem_class(unsigned cls, uint64_t bytes)
{
    atomic_fetch_add_explicit(&g_kmem_class[cls], 1, memory_order_relaxed);
    const uint64_t v = bytes << 3 | cls;
    uint64_t m = atomic_load_explicit(&g_kmem_big, memory_order_relaxed);
    while (v > m && !atomic_compare_exchange_weak_explicit(&g_kmem_big, &m, v, memory_order_relaxed, memory_order_relaxed)) {}
}
/* New memory of bucket b and memory type mtype1 - 1 from the kernel: FIRST, AGAIN or GROWTH. */
static unsigned kmem_bucket_class(uint64_t b, uint32_t mtype1)
{
    const uint32_t s = nvmtl_tex_park_bslot(b, mtype1);
    if (!atomic_fetch_add_explicit(&g_mb_made[s], 1, memory_order_relaxed)) return NVMTL_KC_FIRST;
    uint32_t f = atomic_load_explicit(&g_mb_freed[s], memory_order_relaxed);
    while (f && !atomic_compare_exchange_weak_explicit(&g_mb_freed[s], &f, f - 1, memory_order_relaxed, memory_order_relaxed)) {}
    return f ? NVMTL_KC_AGAIN : NVMTL_KC_GROWTH;
}
/* An image's own memory goes back to the kernel: one of its bucket's less, when it is bucket memory. */
static void kmem_bucket_freed(const nvk_image *i)
{
    if (i->mtype1 && !i->sysmem && !i->placed && i->alloc && nvmtl_tex_park_bucket(i->alloc) == i->alloc)
        atomic_fetch_add_explicit(&g_mb_freed[nvmtl_tex_park_bslot(i->alloc, i->mtype1)], 1, memory_order_relaxed);
}
#define NVMTL_KMEM_SLOW_N 8
static _Thread_local nvmtl_kmem_slow t_kmem_slow[NVMTL_KMEM_SLOW_N];
static _Thread_local unsigned t_kmem_slow_next;
static _Thread_local uint64_t t_kmem_slow_overwritten_end;
static void kmem_slow_note(const nvmtl_kmem_slow *event)
{
    static _Thread_local uint64_t threshold;
    if (!threshold) {
        mach_timebase_info_data_t tb;
        mach_timebase_info(&tb);
        threshold = 500000ull * tb.denom / tb.numer;
    }
    if (event->end - event->begin < threshold) return;
    nvmtl_kmem_slow *slot = &t_kmem_slow[t_kmem_slow_next++ % NVMTL_KMEM_SLOW_N];
    t_kmem_slow_overwritten_end = slot->end;
    *slot = *event;
}
int nvmtl_vk_kmem_slowest(uint64_t begin, uint64_t end, nvmtl_kmem_slow *out)
{
    *out = (nvmtl_kmem_slow){0};
    for (unsigned k = 0; k < NVMTL_KMEM_SLOW_N; ++k) {
        const nvmtl_kmem_slow *e = &t_kmem_slow[k];
        if (e->begin >= begin && e->end <= end && e->end - e->begin > out->end - out->begin)
            *out = *e;
    }
    return t_kmem_slow_overwritten_end >= begin && t_kmem_slow_overwritten_end <= end;
}
static VkResult nvmtl_alloc_opaque_image_mem(const VkMemoryRequirements *mr, void **out, uint32_t *sysmem,
                                                const char *what, nvmtl_kmem_slow *event)
{
    VkDeviceMemory memory = VK_NULL_HANDLE;
    const uint64_t k0 = mach_absolute_time();
    VkResult result = nvmtl_vk_alloc_image_mem(mr, &memory, sysmem, what);
    { const uint64_t end = mach_absolute_time(), d = end - k0;
      if (event) { event->begin = k0; event->end = end; }
      atomic_fetch_add_explicit(&g_kmem_n, 1, memory_order_relaxed); atomic_fetch_add_explicit(&g_kmem_ticks, d, memory_order_relaxed);
      uint64_t m = atomic_load_explicit(&g_kmem_max, memory_order_relaxed);
      while (d > m && !atomic_compare_exchange_weak_explicit(&g_kmem_max, &m, d, memory_order_relaxed, memory_order_relaxed)) {} }
    if (result == VK_SUCCESS) {
        *out = memory;
        if (!*sysmem) nvmtl_vk_budget_charge(mr->size);
    }
    return result;
}
/* #922 SM2 (bigsurf-metal-opt 0x800): a parkable texture's colour or multisample image (nvmtl_vk_mem_bucket_next) gets
   memory of its size bucket (nvmtl_tex_park_bucket, iris's bucket_for_size). A parked image of the same bucket and
   memory type gives its memory first (ANV makes a BO for every vkAllocateMemory, so reuse has to happen here, as iris
   reuses freed BOs by bucket); the new image over it is UNDEFINED and marked, and its first use clears it (R6). */
static _Thread_local int t_mbucket;
void nvmtl_vk_mem_bucket_next(int on) { t_mbucket = on; }
static int tpark_on(void);
static void tpark_note_foreground(const nvk_image *image);
static uint64_t tpark_take_bucket(uint64_t bucket, uint32_t mtype1, void **mem, nvmtl_kmem_slow *event);
static _Atomic uint64_t g_mb_reused, g_mb_new, g_mb_new_bytes, g_mb_slack_bytes;
static VkResult nvmtl_image_mem(const VkMemoryRequirements *mr, nvk_image *out, const char *what)
{
    const uint64_t b = t_mbucket && (g_opt & NVMTL_OPT_MEM_BUCKET) && tpark_on() ? nvmtl_tex_park_bucket(mr->size) : 0;
    if (!b) {
        const VkResult r = nvmtl_alloc_opaque_image_mem(mr, &out->mem, &out->sysmem, what, NULL); out->alloc = mr->size;
        kmem_class(t_mbucket ? NVMTL_KC_OWN : NVMTL_KC_UNPARKED, mr->size);   /* #970 */
        return r;
    }
    const int mt = nvmtl_image_memtype(mr->memoryTypeBits);
    nvmtl_kmem_slow event = { .requested = mr->size, .bucket = b, .wanted_type = mt, .actual_type = -1 };
    const uint64_t parked = mt >= 0 ? tpark_take_bucket(b, (uint32_t)mt + 1, &out->mem, &event) : 0;
    if (parked) {
        out->sysmem = 0; out->alloc = parked; out->mtype1 = (uint32_t)mt + 1; out->park_dirty = 1;
        nvmtl_ccs_note(mt, mr->memoryTypeBits, parked);
        atomic_fetch_add_explicit(&g_kmem_reused, 1, memory_order_relaxed); atomic_fetch_add(&g_mb_reused, 1);
        return VK_SUCCESS;
    }
    VkMemoryRequirements rb = *mr; rb.size = b;
    const VkResult r = nvmtl_alloc_opaque_image_mem(&rb, &out->mem, &out->sysmem, what, &event);
    out->alloc = b;
    if (r == VK_SUCCESS) {
        if (!out->sysmem && t_img_mt >= 0) out->mtype1 = (uint32_t)t_img_mt + 1;
        atomic_fetch_add(&g_mb_new, 1); atomic_fetch_add(&g_mb_new_bytes, b); atomic_fetch_add(&g_mb_slack_bytes, b - mr->size);
    }
    event.cls = out->mtype1 ? kmem_bucket_class(b, out->mtype1) : NVMTL_KC_OWN;
    kmem_class(event.cls, b);
    event.result = r;
    if (r == VK_SUCCESS) event.actual_type = t_img_mt;
    if (event.reservation) tpark_trace_foreground(&event);
    kmem_slow_note(&event);
    return r;
}
static void nvmtl_failed_image(nvk_image *image)
{
    if (image->view) pvkDestroyImageView(g_dev, (VkImageView)image->view, NULL);
    if (image->img) pvkDestroyImage(g_dev, (VkImage)image->img, NULL);
    if (image->mem && !image->placed) {
        pvkFreeMemory(g_dev, (VkDeviceMemory)image->mem, NULL); kmem_bucket_freed(image);

        if (!image->sysmem) g_budget_stale = 1;
    }
    memset(image, 0, sizeof *image);
}
static void nvmtl_commit_image(nvk_image *image)
{
    if (image->mem && !image->placed) {
        uint64_t aligned = (image->alloc + 65535ull) & ~65535ull;
        g_alloc_bytes += image->alloc; ab_move(ab_img(image), image->alloc, 0);
        if (image->sysmem) { g_sys_bytes += image->alloc; g_sys_align += aligned; }
        else { g_vram_bytes += image->alloc; g_img_align += aligned; }
    }
    g_img_made++;
    nvmtl_vk_image_census();
}

static int nvmtl_vk_image_create_ms_lifetime_body(uint32_t w, uint32_t h, uint32_t vkfmt, uint32_t bpp, uint32_t samples, uint32_t mtl_type, uint32_t layers, nvk_image *out);
int nvmtl_vk_image_create_ms(uint32_t w, uint32_t h, uint32_t vkfmt, uint32_t bpp, uint32_t samples, nvk_image *out)
{
    return nvmtl_vk_image_create_ms_full(w, h, vkfmt, bpp, samples, 4, 1, out);
}
int nvmtl_vk_image_create_ms_full(uint32_t w, uint32_t h, uint32_t vkfmt, uint32_t bpp, uint32_t samples, uint32_t mtl_type, uint32_t layers, nvk_image *out)
{
    nvk_image pending = {0};
    int result = nvmtl_vk_image_create_ms_lifetime_body(w, h, vkfmt, bpp, samples, mtl_type, layers, &pending);
    if (result) { nvmtl_failed_image(&pending); memset(out, 0, sizeof *out); }
    else { nvmtl_commit_image(&pending); tpark_note_foreground(&pending); *out = pending; }
    return result;
}
static int nvmtl_vk_image_create_ms_lifetime_body(uint32_t w, uint32_t h, uint32_t vkfmt, uint32_t bpp, uint32_t samples, uint32_t mtl_type, uint32_t layers, nvk_image *out)
{
    if (!w || !h || !layers || (mtl_type != 4 && mtl_type != 8) || (mtl_type == 4 && layers != 1)) return -1;
    if (samples != 2 && samples != 4 && samples != 8) { nvlog("image_create: sampleCount %u is not carried (2, 4, 8)", samples); return -1; }
    if (nvmtl_vk_init()) return -1;
    memset(out, 0, sizeof *out); out->w = w; out->h = h; out->mips = 1; out->fmt = vkfmt; out->bpp = bpp ? bpp : 4; out->mtl_type = mtl_type; out->layers = layers; out->samples = samples;
    VkImageCreateInfo ici = { VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO, NULL, 0, VK_IMAGE_TYPE_2D, (VkFormat)vkfmt, { w, h, 1 }, 1, layers,
        (VkSampleCountFlagBits)samples, VK_IMAGE_TILING_OPTIMAL, VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT | VK_IMAGE_USAGE_SAMPLED_BIT,
        VK_SHARING_MODE_EXCLUSIVE, 0, NULL, VK_IMAGE_LAYOUT_UNDEFINED };
    nvmtl_vk_image_mutable(&ici, out);
    VKCK(nvmtl_opaque_CreateImage(g_dev, &ici, NULL, &out->img), "vkCreateImage(ms)");
    VkMemoryRequirements mr; pvkGetImageMemoryRequirements(g_dev, out->img, &mr);
    VKCK(nvmtl_image_mem(&mr, out, "multisample"), "vkAllocateMemory(ms)");
    VKCK(pvkBindImageMemory(g_dev, out->img, out->mem, 0), "vkBindImageMemory(ms)");
    VkImageViewCreateInfo vci = { VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO, NULL, 0, out->img, mtl_type == 8 ? VK_IMAGE_VIEW_TYPE_2D_ARRAY : VK_IMAGE_VIEW_TYPE_2D, (VkFormat)vkfmt,
        { 0, 0, 0, 0 }, { VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, layers } };
    VKCK(nvmtl_opaque_CreateImageView(g_dev, &vci, NULL, &out->view), "vkCreateImageView(ms)");
    nvlog("image_create: %ux%u %u-sample colour target", w, h, samples);
    return 0;
}
static int nvmtl_vk_image_create_typed_lifetime_body(uint32_t w, uint32_t h, uint32_t vkfmt, uint32_t bpp, int a8, uint32_t mips, int storage, uint32_t mtl_type, uint32_t layers, nvk_image *out);
int nvmtl_vk_image_create_typed(uint32_t w, uint32_t h, uint32_t vkfmt, uint32_t bpp, int a8, uint32_t mips, int storage, uint32_t mtl_type, uint32_t layers, nvk_image *out)
{
    nvk_image pending = {0};
    int result = nvmtl_vk_image_create_typed_lifetime_body(w, h, vkfmt, bpp, a8, mips, storage, mtl_type, layers, &pending);
    if (result) { nvmtl_failed_image(&pending); memset(out, 0, sizeof *out); }
    else { nvmtl_commit_image(&pending); tpark_note_foreground(&pending); *out = pending; }
    return result;
}
static int nvmtl_vk_image_create_typed_lifetime_body(uint32_t w, uint32_t h, uint32_t vkfmt, uint32_t bpp, int a8, uint32_t mips, int storage, uint32_t mtl_type, uint32_t layers, nvk_image *out)
{
    if (!layers || (mtl_type < 2 && h != 1) || mtl_type == 4 || mtl_type > 7
        || ((mtl_type == 0 || mtl_type == 2) && layers != 1) || (mtl_type == 5 && layers != 6) || (mtl_type == 6 && layers % 6)) {
        nvlog("image_create: textureType %u with %u layer(s) is not carried", mtl_type, layers); return -1; }
    if (nvmtl_vk_init()) return -1;
    if (!mips) mips = 1;
    VkFormat fmt = (VkFormat)vkfmt;
    storage = storage && !a8 && nvmtl_vk_format_is_storage(vkfmt);
    memset(out, 0, sizeof *out); out->w = w; out->h = h; out->mips = mips; out->fmt = vkfmt; out->bpp = bpp ? bpp : 4;
    out->storage = storage ? 1 : 0; out->mtl_type = mtl_type; out->layers = layers;
    { uint32_t bb = 0; if (nvmtl_vk_format_block(vkfmt, &out->bw, &out->bh, &bb)) { out->bpp = bb; out->storage = 0; storage = 0; } }
    VkImageCreateInfo ici = { VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO, NULL, (mtl_type == 5 || mtl_type == 6) ? VK_IMAGE_CREATE_CUBE_COMPATIBLE_BIT : 0, mtl_type == 7 ? VK_IMAGE_TYPE_3D : mtl_type < 2 ? VK_IMAGE_TYPE_1D : VK_IMAGE_TYPE_2D,
        fmt, { w, h, mtl_type == 7 ? layers : 1 }, mips, mtl_type == 7 ? 1 : layers, VK_SAMPLE_COUNT_1_BIT, VK_IMAGE_TILING_OPTIMAL,
        (out->bw > 1 ? 0 : VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT) | VK_IMAGE_USAGE_TRANSFER_SRC_BIT |
        VK_IMAGE_USAGE_TRANSFER_DST_BIT | VK_IMAGE_USAGE_SAMPLED_BIT | (storage ? VK_IMAGE_USAGE_STORAGE_BIT : 0),
        VK_SHARING_MODE_EXCLUSIVE, 0, NULL, VK_IMAGE_LAYOUT_UNDEFINED };
    nvmtl_vk_image_mutable(&ici, out);
    VKCK(nvmtl_opaque_CreateImage(g_dev, &ici, NULL, &out->img), "vkCreateImage");
    VkMemoryRequirements mr; pvkGetImageMemoryRequirements(g_dev, out->img, &mr);
    VKCK(nvmtl_image_mem(&mr, out, "colour"), "vkAllocateMemory(image)");
    VKCK(pvkBindImageMemory(g_dev, out->img, out->mem, 0), "vkBindImageMemory");
    VkComponentMapping swz = a8 ? (VkComponentMapping){ VK_COMPONENT_SWIZZLE_ZERO, VK_COMPONENT_SWIZZLE_ZERO, VK_COMPONENT_SWIZZLE_ZERO, VK_COMPONENT_SWIZZLE_R }
                                : (VkComponentMapping){ 0, 0, 0, 0 };
    VkImageViewType viewType = mtl_type == 0 ? VK_IMAGE_VIEW_TYPE_1D : mtl_type == 1 ? VK_IMAGE_VIEW_TYPE_1D_ARRAY : mtl_type == 3 ? VK_IMAGE_VIEW_TYPE_2D_ARRAY
                             : mtl_type == 5 ? VK_IMAGE_VIEW_TYPE_CUBE : mtl_type == 6 ? VK_IMAGE_VIEW_TYPE_CUBE_ARRAY : mtl_type == 7 ? VK_IMAGE_VIEW_TYPE_3D : VK_IMAGE_VIEW_TYPE_2D;
    VkImageViewCreateInfo vci = { VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO, NULL, 0, out->img, viewType,
        fmt, swz, { VK_IMAGE_ASPECT_COLOR_BIT, 0, mips, 0, mtl_type == 7 ? 1 : layers } };
    VKCK(nvmtl_opaque_CreateImageView(g_dev, &vci, NULL, &out->view), "vkCreateImageView");

    return 0;
}
#include <sys/sysctl.h>
/* A GPU with no display of its own (laptops whose screen is on the Intel or AMD GPU; the kernel sets
   debug.nvaccel_headless) hands frames to that GPU's WindowServer, which reads an IOSurface from system memory and
   cannot page our VRAM copy off. Apple's two-GPU Macs copy the discrete GPU's frames the same way. So on such a GPU,
   IOSurface textures are private per process and copied out after every GPU write. */
static int nvmtl_gpu_headless(void)
{
    static int h = -1;
    /* AMD/Intel (NMXAccel): WindowServer draws into NMXGPU's framebuffer, so this device is always an app-only GPU */
    if (h < 0 && nvmtl_vk_vendor() != 0x10de) { h = 1; nvlog("AMD/Intel GPU: IOSurfaces are copied out to system memory"); }
    if (h < 0) { int v = 0; size_t n = sizeof v; h = sysctlbyname("debug.nvaccel_headless", &v, &n, NULL, 0) == 0 && v;
                 if (h) nvlog("headless GPU: the display belongs to another GPU - IOSurfaces are copied out to system memory"); }
    return h;
}
int nvmtl_vk_surface_share_on(void)
{
    static int on = -1;
    if (on < 0) {
        const char *e = getenv("NVMTL_NO_SURFACE_SHARE");
        on = pnvk_stage_import && g_extfd && g_linmod && !(e && e[0] == '1') && !nvmtl_gpu_headless();
        nvlog("item 7: IOSurface textures %s (NVK import %s, VK_KHR_external_memory_fd %s, DRM linear %s, NVMTL_NO_SURFACE_SHARE=%s)",
              on ? "live in the surface's family VRAM (one per surface, every process)" : "private per process (copies)",
              pnvk_stage_import ? "present" : "ABSENT", g_extfd ? "present" : "ABSENT", g_linmod ? "present" : "ABSENT", e ?: "unset");
    }
    return on;
}
int nvmtl_vk_surface_dirty(uint32_t surfaceID, uint32_t plane)
{
    static int on = -1;
    if (on < 0) {
        const char *e = getenv("NVMTL_NO_SURFACE_PAGEOFF");
        on = pnvk_surface_dirty && !(e && e[0] == '1') && !nvmtl_gpu_headless();
        nvlog("after a GPU write, IOSurface VRAM is %s (NVK dirty export %s, NVMTL_NO_SURFACE_PAGEOFF=%s)",
              on ? "marked newest; a CPU lock / the display pipe pages it off (Apple's page-off)" : "copied out eagerly (old)",
              pnvk_surface_dirty ? "present" : "ABSENT", e ?: "unset");
    }
    if (!on || !g_dev) return -1;
    uint32_t st = pnvk_surface_dirty(g_dev, surfaceID, plane);
    if (st) { static unsigned n; if (n++ < 8 || n % 2000 == 0) nvlog("surface %u dirty refused (%#x) - copy-out (%u so far)", surfaceID, st, n); }
    return st ? -1 : 0;
}
int nvmtl_vk_surface_vram(uint32_t surfaceID, uint32_t plane, size_t need, nvk_buffer *out)
{
    memset(out, 0, sizeof *out);
    if (!nvmtl_vk_surface_share_on() || !need) return -1;
    uint32_t all = g_memp.memoryTypeCount >= 32 ? 0xffffffffu : ((1u << g_memp.memoryTypeCount) - 1u);
    int mt = memtype(all, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT);
    if (mt < 0) return -1;
    nvmtl_vram_rec r = { 3, surfaceID, plane, 0, (uint64_t)need };
    VkImportMemoryFdInfoKHR imp = { VK_STRUCTURE_TYPE_IMPORT_MEMORY_FD_INFO_KHR, NULL, VK_EXTERNAL_MEMORY_HANDLE_TYPE_OPAQUE_FD_BIT,
                                    open("/dev/null", O_RDONLY | O_CLOEXEC) };
    if (imp.fd < 0) return -1;
    VkMemoryAllocateInfo mai = { VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO, &imp, need, (uint32_t)mt };
    VkDeviceMemory m = VK_NULL_HANDLE;
    pnvk_stage_import(&r);
    VkResult vr = pvkAllocateMemory(g_dev, &mai, NULL, &m);
    pnvk_stage_import(NULL);
    if (vr != VK_SUCCESS) {
        close(imp.fd);
        static unsigned n; if (n++ < 8 || n % 1000 == 0)
            nvlog("item 7: surface %u plane %u: family VRAM import refused (%d) - private image + copies (%u so far)", surfaceID, plane, (int)vr, n);
        return -1;
    }
    VkBufferCreateInfo bci = { VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO, NULL, 0, need,
                               VK_BUFFER_USAGE_TRANSFER_SRC_BIT | VK_BUFFER_USAGE_TRANSFER_DST_BIT, VK_SHARING_MODE_EXCLUSIVE, 0, NULL };
    VkBuffer b = VK_NULL_HANDLE;
    if (pvkCreateBuffer(g_dev, &bci, NULL, &b) != VK_SUCCESS || pvkBindBufferMemory(g_dev, b, m, 0) != VK_SUCCESS) {
        if (b) pvkDestroyBuffer(g_dev, b, NULL);
        pvkFreeMemory(g_dev, m, NULL);
        nvlog("item 7: surface %u: a buffer over the imported VRAM was refused - private", surfaceID);
        return -1;
    }
    out->buf = b; out->mem = m; out->size = need; out->alloc = 0; out->imported = 1;
    g_buf_made++;
    return 0;
}
int nvmtl_vk_image_create_fmt(uint32_t w, uint32_t h, int bgra, nvk_image *out) { return nvmtl_vk_image_create_mips(w, h, bgra, 1, out); }

int nvmtl_vk_image_create(uint32_t w, uint32_t h, nvk_image *out) { return nvmtl_vk_image_create_fmt(w, h, 0, out); }

#include "nvmtl_spirv_mask.h"
#include "nvmtl_desc_recycle.h"
#include "nvmtl_set_reuse.h"
#include "nvmtl_fb_cache.h"
#define NVMTL_SSBO_ALIGN 16
#define NVMTL_DISPATCH_PC_BYTES 48
_Static_assert(NVMTL_STEX_BINDING_NUMBER == 480 && NVMTL_NSTEX == 128, "nvmtl_spirv_stex_hi() scans for this band by value");

/* R2-P1: ANV zeroes every pool's descriptors at creation (63 MB for the 4096-set pool of R1). A process starts with
   a 256-set pool and opens NVMTL_POOL_SETS pools as it needs them; WindowServer's first pool is NVMTL_POOL_SETS,
   where a pool opened inside a frame would cost it a frame. NVMTL_POOL_SETS is 2048: with the sampler count below
   corrected, 2048 sets really fit (the 4096-set pool held about 820) and the pool zeroes less than R1's. */
#define NVMTL_POOL_SETS 2048
#define NVMTL_FIRST_SETS 256
int nvmtl_vk_dual_src(void) { return g_dual; }
int nvmtl_spirv_has_index1(const void *p, size_t n)
{
    const uint32_t *w = (const uint32_t *)p; size_t nw = n / 4;
    if (!p || nw < 5 || w[0] != 0x07230203u) return 0;
    for (size_t i = 5; i < nw; ) {
        uint32_t wc = w[i] >> 16, op = w[i] & 0xffffu;
        if (!wc || i + wc > nw) return 0;
        if (op == 71 && wc == 4 && w[i + 2] == 32 && w[i + 3] == 1) return 1;
        i += wc;
    }
    return 0;
}
static int nvmtl_spirv_bands_ok(const void *p, size_t n, const char *what)
{
    const uint32_t *w = (const uint32_t *)p; size_t nw = n / 4;
    if (!p || nw < 5 || w[0] != 0x07230203u) return 1;
    const uint32_t bound = w[3];
    uint8_t *heap = bound && bound < (1u << 24) ? (uint8_t *)calloc(bound, 1) : NULL;
    for (size_t i = 5; heap && i < nw; ) {
        uint32_t wc = w[i] >> 16, op = w[i] & 0xffffu;
        if (!wc || i + wc > nw) break;
        if (op == 71 && wc == 4 && w[i + 2] == 34 && w[i + 3] == 2 && w[i + 1] < bound) heap[w[i + 1]] = 1;
        i += wc;
    }
    int ok = 1;
    for (size_t i = 5; i < nw; ) {
        uint32_t wc = w[i] >> 16, op = w[i] & 0xffffu;
        if (!wc || i + wc > nw) break;
        if (op == 71 && wc == 4 && w[i + 2] == 33) {
            uint32_t id = w[i + 1], b = w[i + 3];
            int inheap = heap && id < bound && heap[id];
            if (!inheap && !(b < NVMTL_ADDRESS_BINDING || b == NVMTL_ADDRESS_BINDING_NUMBER ||
                             (b >= NVMTL_STEX_BINDING_NUMBER && b < NVMTL_STEX_BINDING_NUMBER + NVMTL_NSTEX))) {
                const char *band = b >= 192 && b < 200 ? "[[color(n)]] framebuffer fetch (programmable blending)"
                                 : b >= 200 && b < 480 ? "imageblock / tile memory" : "no band this driver builds";
                static _Atomic int said;
                if (said++ < 8)
                    nvlog("vk: %s declares descriptor binding %u — %s, a band this device's set layout does not have; built "
                          "(a read that survives constant folding still stops in NVK's descriptor lowering)", what, b, band);
                break;
            }
        }
        i += wc;
    }
    free(heap);
    return ok;
}
static int nvmtl_spirv_bmask(const void *p, size_t n, uint64_t out[4])
{
    return nvmtl_spirv_mask(p, n, out);
}
enum { NVMTL_SLOT_NONE = 0, NVMTL_SLOT_BUF, NVMTL_SLOT_TEX, NVMTL_SLOT_SAMP, NVMTL_SLOT_TEXBUF  };
typedef struct { uint8_t kind; void *h; size_t off; size_t size; uint64_t address; } nvmtl_slot;
#define NVMTL_EMB_KEYMAX 480
static int nvmtl_dirty_only_on(void)
{
    static int on = -1;
    if (on < 0) { const char *e = getenv("NVMTL_NO_DIRTYONLY"); on = !(e && *e && *e != '0');
        nvlog("vk: dirty-only bindings %s (NVMTL_NO_DIRTYONLY=%s)", on ? "ON - unchanged descriptors are copied, unchanged argument-buffer tables skipped" : "OFF", e ? e : "unset"); }
    return on;
}
typedef struct { nvmtl_slot s[2][NVMTL_NBIND];
                 uint8_t dirty[2]; VkDescriptorSet last[2]; unsigned last_idx[2]; uint32_t last_hi[2]; uint64_t lastw[2][4];
                 uint64_t chg[2][4]; uint64_t texgen[2]; const void *emb_fn[2]; uint64_t emb_gen[2]; uint32_t emb_n[2];
                 uint64_t emb_key[2][NVMTL_EMB_KEYMAX];
                 /* D4b DP3: the table inputs changed since last[]'s table; the page buffer last[]'s table descriptor
                    points at and its dynamic offset; the page of the newest table snapshot_set_md wrote */
                 uint8_t addr_dirty[2]; void *last_page[2], *tab_page[2]; uint32_t last_dyn[2];
                 /* #405 B3: igen counts changes of the table inputs; the newest table written for the stage, the igen
                    it reflects and whether it carries the texture heap slots (0x40 leaves them out for a stage that
                    reads no heap); last_heap: last[]'s table carries them */
                 uint32_t igen[2], tab_igen[2]; uint64_t tab_addr[2]; uint8_t tab_heap[2], last_heap[2]; } nvmtl_bindtable;

static VkDescriptorSetLayout g_setLayout;
static VkDescriptorSetLayout g_stageLayout[2];   /* #405 B1 (0x40): set 0 for vertex, tessellation and compute, set 1 for fragment and compute */
static inline VkDescriptorSetLayout nvmtl_set_layout(uint32_t which) { return nvmtl_lean() ? g_stageLayout[which & 1] : g_setLayout; }
/* #667 (switch on only, nvmtl_empty_set.h): one set of each stage layout that no command buffer owns, written once at
   device init with the dummy buffer as its address table (so the dynamic offset 0 it is bound with is in range) and
   nothing else. A capable stage whose class is in g_empty_mask is bound it instead of a new set. NULL when off. */
static VkDescriptorSet g_emptySet[2];
#define NVMTL_MAX_POOLS 64
static VkDescriptorPool      g_descPools[NVMTL_MAX_POOLS];
static unsigned              g_ndescPools;
static unsigned              g_desc_sets_total;   /* sets of all open pools */
static pthread_mutex_t       g_desc_lock = PTHREAD_MUTEX_INITIALIZER;
static unsigned              g_peak_sets, g_peak_fbs;
static nvk_buffer            g_dummyBuf;
static nvk_image             g_dummyImg;
#define NVMTL_BINDLESS_SLOTS      131072
#define NVMTL_BINDLESS_QUARANTINE 1024
static VkDescriptorSetLayout g_heapLayout; static VkDescriptorPool g_heapPool; static VkDescriptorSet g_heapSet;
static pthread_mutex_t g_heap_lock = PTHREAD_MUTEX_INITIALIZER;
static uint32_t g_heap_next = 1;
static uint32_t g_heap_fifo[NVMTL_BINDLESS_SLOTS]; static uint32_t g_heap_fifo_head, g_heap_fifo_n, g_heap_live;

static nvk_image             g_dummyStex;
static VkSampler             g_dummySampler;

#define NVMTL_SAMPLER_INTERN_CAP 4096u
#define NVMTL_SAMPLER_INTERN_BUCKETS 8192u
/* #405 B4 (0x200): binding 5 of the heap set, one SAMPLER descriptor per interned index (1..4096) and the dummy at 0 */
#define NVMTL_SAMPLER_HEAP_SLOTS (NVMTL_SAMPLER_INTERN_CAP + 1u)
static int g_sampHeap;   /* the heap set has the sampler binding; written under g_sampler_intern_lock */
static inline int nvmtl_samp_heap_on(void) { return (g_opt & NVMTL_OPT_SAMP_HEAP) != 0; }
typedef struct { uint32_t words[16]; } nvmtl_sampler_key;
typedef struct {
    nvmtl_sampler_key key;
    VkSampler handle;
    uint64_t refs;
    uint32_t state_next, handle_next;
} nvmtl_sampler_intern_entry;
static nvmtl_sampler_intern_entry g_sampler_entries[NVMTL_SAMPLER_INTERN_CAP + 1];
static uint32_t g_sampler_state_heads[NVMTL_SAMPLER_INTERN_BUCKETS];
static uint32_t g_sampler_handle_heads[NVMTL_SAMPLER_INTERN_BUCKETS];
static uint32_t g_sampler_intern_next = 1, g_sampler_intern_free, g_sampler_intern_live;
static pthread_mutex_t g_sampler_intern_lock = PTHREAD_MUTEX_INITIALIZER;

static uint32_t nvmtl_sampler_float_bits(float value)
{
    uint32_t bits;
    memcpy(&bits, &value, sizeof(bits));
    return bits;
}

static int nvmtl_sampler_make_key(const VkSamplerCreateInfo *s, nvmtl_sampler_key *key)
{

    if (!s || s->sType != VK_STRUCTURE_TYPE_SAMPLER_CREATE_INFO || s->pNext)
        return -1;
    *key = (nvmtl_sampler_key){{
        s->flags, s->magFilter, s->minFilter, s->mipmapMode,
        s->addressModeU, s->addressModeV, s->addressModeW,
        nvmtl_sampler_float_bits(s->mipLodBias), s->anisotropyEnable,
        nvmtl_sampler_float_bits(s->maxAnisotropy), s->compareEnable,
        s->compareOp, nvmtl_sampler_float_bits(s->minLod),
        nvmtl_sampler_float_bits(s->maxLod), s->borderColor,
        s->unnormalizedCoordinates
    }};
    return 0;
}

static uint32_t nvmtl_sampler_key_bucket(const nvmtl_sampler_key *key)
{
    uint32_t hash = 2166136261u;
    for (size_t i = 0; i < sizeof(key->words) / sizeof(key->words[0]); ++i)
        hash = (hash ^ key->words[i]) * 16777619u;
    hash ^= hash >> 16;
    return hash & (NVMTL_SAMPLER_INTERN_BUCKETS - 1);
}

static uint32_t nvmtl_sampler_handle_bucket(VkSampler handle)
{
    uint64_t bits = (uint64_t)(uintptr_t)handle;
    bits ^= bits >> 33;
    bits *= UINT64_C(0xff51afd7ed558ccd);
    bits ^= bits >> 33;
    return (uint32_t)bits & (NVMTL_SAMPLER_INTERN_BUCKETS - 1);
}

/* #405 B4: the interned sampler's heap slot. A slot is rewritten only when its index is handed to a new sampler,
   after the old one's last reference went with the sampler states and pipelines that the command buffers using it
   keep until they complete (BigSurfMTLResSet), as the VkSampler itself is destroyed then. */
static void nvmtl_samp_heap_write(uint32_t slot, VkSampler handle)
{
    VkDescriptorImageInfo ii = { handle, VK_NULL_HANDLE, VK_IMAGE_LAYOUT_UNDEFINED };
    VkWriteDescriptorSet w = { VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, NULL, g_heapSet, BSN_HEAP_SAMPLER_BINDING, slot, 1,
                               VK_DESCRIPTOR_TYPE_SAMPLER, &ii, NULL, NULL };
    pthread_mutex_lock(&g_heap_lock);   /* the heap set's texture writes hold it too */
    pvkUpdateDescriptorSets(g_dev, 1, &w, 0, NULL);
    pthread_mutex_unlock(&g_heap_lock);
}
static uint32_t nvmtl_sampler_slot_of(VkSampler handle)
{
    if (!nvmtl_samp_heap_on() || handle == VK_NULL_HANDLE) return 0;
    pthread_mutex_lock(&g_sampler_intern_lock);
    uint32_t i = g_sampler_handle_heads[nvmtl_sampler_handle_bucket(handle)];
    while (i && g_sampler_entries[i].handle != handle) i = g_sampler_entries[i].handle_next;
    pthread_mutex_unlock(&g_sampler_intern_lock);
    return i;
}
static VkResult nvmtl_sampler_acquire(const VkSamplerCreateInfo *info, VkSampler *out)
{
    if (!out) return VK_ERROR_INITIALIZATION_FAILED;
    *out = VK_NULL_HANDLE;
    nvmtl_sampler_key key;
    if (nvmtl_sampler_make_key(info, &key)) return VK_ERROR_FEATURE_NOT_PRESENT;
    const uint32_t state_bucket = nvmtl_sampler_key_bucket(&key);
    pthread_mutex_lock(&g_sampler_intern_lock);
    for (uint32_t i = g_sampler_state_heads[state_bucket]; i; i = g_sampler_entries[i].state_next) {
        nvmtl_sampler_intern_entry *entry = &g_sampler_entries[i];
        if (memcmp(&entry->key, &key, sizeof(key)) != 0) continue;
        if (entry->refs == UINT64_MAX) {
            pthread_mutex_unlock(&g_sampler_intern_lock);
            return VK_ERROR_TOO_MANY_OBJECTS;
        }
        ++entry->refs;
        *out = entry->handle;
        pthread_mutex_unlock(&g_sampler_intern_lock);
        return VK_SUCCESS;
    }
    uint32_t capacity = g_lim.maxSamplerAllocationCount;
    if (capacity > NVMTL_SAMPLER_INTERN_CAP) capacity = NVMTL_SAMPLER_INTERN_CAP;
    if (g_sampler_intern_live >= capacity) {
        pthread_mutex_unlock(&g_sampler_intern_lock);
        return VK_ERROR_TOO_MANY_OBJECTS;
    }
    VkSampler handle = VK_NULL_HANDLE;
    VkResult result = pvkCreateSampler(g_dev, info, NULL, &handle);
    if (result != VK_SUCCESS || handle == VK_NULL_HANDLE) {
        pthread_mutex_unlock(&g_sampler_intern_lock);
        return result == VK_SUCCESS ? VK_ERROR_INITIALIZATION_FAILED : result;
    }
    uint32_t index;
    /* #405 B4: a freed index is reused only when no fresh one is left, so a heap slot is rewritten as late as possible */
    if (g_sampler_intern_free && !(nvmtl_samp_heap_on() && g_sampler_intern_next <= NVMTL_SAMPLER_INTERN_CAP)) {
        index = g_sampler_intern_free;
        g_sampler_intern_free = g_sampler_entries[index].state_next;
    } else {
        index = g_sampler_intern_next++;
    }
    uint32_t handle_bucket = nvmtl_sampler_handle_bucket(handle);
    g_sampler_entries[index] = (nvmtl_sampler_intern_entry){
        .key = key, .handle = handle, .refs = 1,
        .state_next = g_sampler_state_heads[state_bucket],
        .handle_next = g_sampler_handle_heads[handle_bucket]
    };
    g_sampler_state_heads[state_bucket] = index;
    g_sampler_handle_heads[handle_bucket] = index;
    ++g_sampler_intern_live;
    if (g_sampHeap) nvmtl_samp_heap_write(index, handle);
    *out = handle;
    pthread_mutex_unlock(&g_sampler_intern_lock);
    return VK_SUCCESS;
}

static void nvmtl_sampler_release(VkSampler handle)
{
    if (handle == VK_NULL_HANDLE) return;
    pthread_mutex_lock(&g_sampler_intern_lock);
    uint32_t *handle_link = &g_sampler_handle_heads[nvmtl_sampler_handle_bucket(handle)];
    while (*handle_link && g_sampler_entries[*handle_link].handle != handle)
        handle_link = &g_sampler_entries[*handle_link].handle_next;
    if (!*handle_link) {
        pthread_mutex_unlock(&g_sampler_intern_lock);
        nvlog("sampler release: handle is not owned by the sampler interner");
        return;
    }
    uint32_t index = *handle_link;
    nvmtl_sampler_intern_entry *entry = &g_sampler_entries[index];
    if (--entry->refs == 0) {
        *handle_link = entry->handle_next;
        uint32_t *state_link = &g_sampler_state_heads[nvmtl_sampler_key_bucket(&entry->key)];
        while (*state_link != index)
            state_link = &g_sampler_entries[*state_link].state_next;
        *state_link = entry->state_next;

        pvkDestroySampler(g_dev, handle, NULL);
        *entry = (nvmtl_sampler_intern_entry){ .state_next = g_sampler_intern_free };
        g_sampler_intern_free = index;
        --g_sampler_intern_live;
    }
    pthread_mutex_unlock(&g_sampler_intern_lock);
}

static int nvmtl_table_ubo(void)
{
    static int v = -1;
    if (v < 0) {
        (void)nvmtl_xlate_ready();
        const char *e = getenv("NVMTL_TABLE_SSBO");
        v = g_scalar_layout && xlate_lower_ex && !(e && e[0] == '1');
        nvlog("G1: address table (binding 640) is %s (NVMTL_TABLE_SSBO=%s, scalarBlockLayout %d, translator lower_ex %s)",
              v ? "a UNIFORM_BUFFER_DYNAMIC - an NVK constant bank, read with ldc" : "a STORAGE buffer (as before)", e ? e : "unset",
              g_scalar_layout, xlate_lower_ex ? "yes" : "NO");
    }
    return v;
}
/* The table's place in its page is passed as the dynamic offset (D4b DP3); before, the offset was 0 and each table
   had its own descriptor. A storage-buffer table keeps that. */
static int nvmtl_table_dyn(void) { return nvmtl_table_ubo(); }
static VkDescriptorType binding_type(uint32_t i)
{
    if (i == NVMTL_ADDRESS_BINDING && nvmtl_table_ubo()) return VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER_DYNAMIC;
    if (i >= NVMTL_STEX_BASE) return VK_DESCRIPTOR_TYPE_STORAGE_IMAGE;
    if (i < NVMTL_NBUF || i == NVMTL_ADDRESS_BINDING) return VK_DESCRIPTOR_TYPE_STORAGE_BUFFER;
    if (i < NVMTL_NBUF + NVMTL_NTEX) return VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE;
    return VK_DESCRIPTOR_TYPE_SAMPLER;
}

static uint32_t nvmtl_first_pool_sets(void)
{
    const char *me = getprogname();
    return me && !strcmp(me, "WindowServer") ? NVMTL_POOL_SETS : NVMTL_FIRST_SETS;
}
/* A descriptor pool of `sets` sets of the stage layouts */
static VkResult nvmtl_desc_pool_make(uint32_t sets, VkDescriptorPool *out)
{
    VkDescriptorPoolSize sizes[5] = {
        { VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER_DYNAMIC, sets },
        { VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, (NVMTL_NBUF + 1) * sets },
        { VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE,  NVMTL_NTEX  * sets },
        { VK_DESCRIPTOR_TYPE_SAMPLER,        NVMTL_NSAMP * sets },
        { VK_DESCRIPTOR_TYPE_STORAGE_IMAGE,  NVMTL_NSTEX * sets } };
    VkDescriptorPoolCreateInfo pci = { VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO, NULL,
        VK_DESCRIPTOR_POOL_CREATE_FREE_DESCRIPTOR_SET_BIT, sets, 5, sizes };
    static const VkDescriptorType mut4[4] = { VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE, VK_DESCRIPTOR_TYPE_UNIFORM_TEXEL_BUFFER,
                                              VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, VK_DESCRIPTOR_TYPE_STORAGE_TEXEL_BUFFER };
    VkMutableDescriptorTypeListEXT plists[5] = { { 0, NULL }, { 0, NULL }, { 4, mut4 }, { 0, NULL }, { 4, mut4 } };
    VkMutableDescriptorTypeCreateInfoEXT pmi = { VK_STRUCTURE_TYPE_MUTABLE_DESCRIPTOR_TYPE_CREATE_INFO_EXT, NULL, 5, plists };
    /* ANV looks up a layout binding's mutable type list by binding number (anv_descriptor_set.c, the
       anv_descriptor_size_for_mutable_type(..., mutable_info, b, ...) call of the layout), not by its index in
       pBindings. The storage-texture band's numbers (480-607) lie past the 321 lists, so ANV sizes each of those
       descriptors for every type, a sampler state included: a set takes NSAMP + NSTEX sampler states from the pool's
       sampler heap. Sized for NSAMP only, a pool held a fifth of its maxSets. */
    if (g_mutable_layout) { sizes[2].type = VK_DESCRIPTOR_TYPE_MUTABLE_EXT; sizes[4].type = VK_DESCRIPTOR_TYPE_MUTABLE_EXT; pci.pNext = &pmi;
                            sizes[3].descriptorCount = (NVMTL_NSAMP + NVMTL_NSTEX) * sets; }
    return pvkCreateDescriptorPool(g_dev, &pci, NULL, out);
}
static int nvmtl_desc_pool_open(uint32_t sets)
{
    if (g_ndescPools == NVMTL_MAX_POOLS) {
        nvlog("vk: descriptor pool CEILING: %u pools, %u sets all live in one frame — draws are being skipped", g_ndescPools, g_desc_sets_total);
        return -1;
    }
    VKCK(nvmtl_desc_pool_make(sets, &g_descPools[g_ndescPools]), "vkCreateDescriptorPool");
    g_ndescPools++;
    if (g_ndescPools > 1)
        nvlog("vk: descriptor pool %u opened (%u sets) — one frame needed more than %u sets (%u draws)",
              g_ndescPools, sets, g_desc_sets_total, g_desc_sets_total / 2);
    g_desc_sets_total += sets;
    return 0;
}

unsigned nvmtl_vk_desc_pools(unsigned *sets)
{
    pthread_mutex_lock(&g_desc_lock);
    const unsigned n = g_ndescPools;
    if (sets) *sets = g_desc_sets_total;
    pthread_mutex_unlock(&g_desc_lock);
    return n;
}

static int g_descriptor_state;
static void nvmtl_vk_zero_dummies(void);
static int ensure_descriptors_locked(void)
{
    if (g_descriptor_state) return g_descriptor_state == 1 ? 0 : -1;
    g_init_t = bs_init_now();
    g_descriptor_state = -1;
    VkDescriptorSetLayoutBinding b[NVMTL_NBIND];
    for (uint32_t i = 0; i < NVMTL_NBIND; i++) {
        b[i].binding = NVMTL_BINDING_NUMBER(i); b[i].descriptorType = binding_type(i); b[i].descriptorCount = 1;
        b[i].stageFlags = VK_SHADER_STAGE_ALL; b[i].pImmutableSamplers = NULL;
    }
    VkDescriptorSetLayoutCreateInfo lci = { VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO, NULL, 0, NVMTL_NBIND, b };
    static const VkDescriptorType texTypes[2] = { VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE, VK_DESCRIPTOR_TYPE_UNIFORM_TEXEL_BUFFER };
    static const VkDescriptorType stexTypes[2] = { VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, VK_DESCRIPTOR_TYPE_STORAGE_TEXEL_BUFFER };
    static VkMutableDescriptorTypeListEXT mlists[NVMTL_NBIND];
    VkMutableDescriptorTypeCreateInfoEXT mci = { VK_STRUCTURE_TYPE_MUTABLE_DESCRIPTOR_TYPE_CREATE_INFO_EXT, NULL, NVMTL_NBIND, mlists };
    g_mutable_layout = g_mutable;
    if (g_mutable_layout) {
        for (uint32_t i = 0; i < NVMTL_NBIND; i++) {
            mlists[i] = (VkMutableDescriptorTypeListEXT){ 0, NULL };
            if (b[i].descriptorType == VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE) { b[i].descriptorType = VK_DESCRIPTOR_TYPE_MUTABLE_EXT; mlists[i] = (VkMutableDescriptorTypeListEXT){ 2, texTypes }; }
            else if (b[i].descriptorType == VK_DESCRIPTOR_TYPE_STORAGE_IMAGE) { b[i].descriptorType = VK_DESCRIPTOR_TYPE_MUTABLE_EXT; mlists[i] = (VkMutableDescriptorTypeListEXT){ 2, stexTypes }; }
        }
        lci.pNext = &mci;
    }
    VKCK(pvkCreateDescriptorSetLayout(g_dev, &lci, NULL, &g_setLayout), "vkCreateDescriptorSetLayout");
    if (nvmtl_lean()) {
        /* #405 B1: a layout's stages are the stages ANV marks dirty when a set of it is bound (anv_cmd_buffer.c:621-668),
           so a new fragment set no longer re-emits the vertex stage's binding table, and the reverse */
        static const VkShaderStageFlags st[2] = {
            VK_SHADER_STAGE_VERTEX_BIT | VK_SHADER_STAGE_TESSELLATION_CONTROL_BIT | VK_SHADER_STAGE_TESSELLATION_EVALUATION_BIT | VK_SHADER_STAGE_COMPUTE_BIT,
            VK_SHADER_STAGE_FRAGMENT_BIT | VK_SHADER_STAGE_COMPUTE_BIT };
        for (int k = 0; k < 2; k++) {
            for (uint32_t i = 0; i < NVMTL_NBIND; i++) b[i].stageFlags = st[k];
            VKCK(pvkCreateDescriptorSetLayout(g_dev, &lci, NULL, &g_stageLayout[k]), "vkCreateDescriptorSetLayout(stage)");
        }
    }
    nvmtl_init_mark(BS_INIT_MODEL);
    if (nvmtl_desc_pool_open(nvmtl_first_pool_sets())) return -1;
    nvmtl_init_mark(BS_INIT_POOLS);
    if (nvmtl_vk_buffer_create(256, 1, &g_dummyBuf)) return -1;
    if (nvmtl_vk_image_create_fmt(1, 1, 0, &g_dummyImg)) return -1;
    if (nvmtl_vk_image_create_ex2(1, 1, VK_FORMAT_R8G8B8A8_UNORM, 4, 0, 1, 1, &g_dummyStex) || !g_dummyStex.storage) {
        nvlog("vk: NO storage dummy image (RGBA8 storage refused) — a declared-but-unbound storage texture stays unwritten");
        g_dummyStex.view = NULL;
    }
    if (g_mutable && nvmtl_vk_texel_view_create(&g_dummyBuf, 0, 256, VK_FORMAT_R8G8B8A8_UNORM, 1, &g_dummyTexAlias, &g_dummyTexView, NULL)) {
        nvlog("vk: par3 NO texel dummy — texture buffers are turned OFF for this process (the layout stays mutable)"); g_mutable = 0; }
    VkSamplerCreateInfo sci = { VK_STRUCTURE_TYPE_SAMPLER_CREATE_INFO };
    sci.magFilter = sci.minFilter = VK_FILTER_LINEAR; sci.maxLod = VK_LOD_CLAMP_NONE;
    VKCK(nvmtl_sampler_acquire(&sci, &g_dummySampler), "sampler acquire (dummy)");
    nvmtl_vk_zero_dummies();
    if (g_empty_on && nvmtl_lean()) {   /* #667, as bdfd094 made them; only with the switch on */
        const VkDescriptorSetLayout el[2] = { g_stageLayout[0], g_stageLayout[1] };
        VkDescriptorPool ep = VK_NULL_HANDLE;   /* their own pool, so the draw pools keep their sizes */
        VkDescriptorSetAllocateInfo eai = { VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO, NULL, VK_NULL_HANDLE, 2, el };
        VkDescriptorSet es[2] = { VK_NULL_HANDLE, VK_NULL_HANDLE };
        if (nvmtl_desc_pool_make(2, &ep) == VK_SUCCESS && (eai.descriptorPool = ep, pvkAllocateDescriptorSets(g_dev, &eai, es) == VK_SUCCESS)) {
            const VkDescriptorBufferInfo eb = { (VkBuffer)g_dummyBuf.buf, 0, VK_WHOLE_SIZE };
            VkWriteDescriptorSet ew[2];
            for (int k = 0; k < 2; k++)
                ew[k] = (VkWriteDescriptorSet){ VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, NULL, es[k], NVMTL_BINDING_NUMBER(NVMTL_ADDRESS_BINDING), 0, 1,
                                                binding_type(NVMTL_ADDRESS_BINDING), NULL, &eb, NULL };
            pvkUpdateDescriptorSets(g_dev, 2, ew, 0, NULL);
            g_emptySet[0] = es[0]; g_emptySet[1] = es[1];
            nvlog("empty667: empty stage sets made (class mask 0x%02x)", (unsigned)atomic_load_explicit(&g_empty_mask, memory_order_relaxed));
        } else nvlog("empty667: empty stage sets NOT allocated - every stage takes its own set");
    }
    nvmtl_init_mark(BS_INIT_DUMMY);
    if (g_bindless) {
        VkDescriptorBindingFlags hf = VK_DESCRIPTOR_BINDING_PARTIALLY_BOUND_BIT | VK_DESCRIPTOR_BINDING_UPDATE_AFTER_BIND_BIT |
                                      VK_DESCRIPTOR_BINDING_UPDATE_UNUSED_WHILE_PENDING_BIT;
        VkDescriptorSetLayoutBindingFlagsCreateInfo hfi = { VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_BINDING_FLAGS_CREATE_INFO, NULL, 1, &hf };
        VkDescriptorSetLayoutBinding hb = { 0, VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE, NVMTL_BINDLESS_SLOTS, VK_SHADER_STAGE_ALL, NULL };
        VkDescriptorSetLayoutCreateInfo hli = { VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO, &hfi,
                                                VK_DESCRIPTOR_SET_LAYOUT_CREATE_UPDATE_AFTER_BIND_POOL_BIT, 1, &hb };
        VkDescriptorPoolSize hs = { VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE, NVMTL_BINDLESS_SLOTS };
        VkDescriptorPoolCreateInfo hpi = { VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO, NULL,
                                           VK_DESCRIPTOR_POOL_CREATE_UPDATE_AFTER_BIND_BIT, 1, 1, &hs };
        /* #405 B4 (0x200): binding 5, the interned samplers (descriptorBindingSampledImageUpdateAfterBind covers SAMPLER) */
        const VkDescriptorBindingFlags hf2[2] = { hf, hf };
        const VkDescriptorSetLayoutBinding hb2[2] = { hb, { BSN_HEAP_SAMPLER_BINDING, VK_DESCRIPTOR_TYPE_SAMPLER, NVMTL_SAMPLER_HEAP_SLOTS, VK_SHADER_STAGE_ALL, NULL } };
        const VkDescriptorPoolSize hs2[2] = { hs, { VK_DESCRIPTOR_TYPE_SAMPLER, NVMTL_SAMPLER_HEAP_SLOTS } };
        if (nvmtl_samp_heap_on()) { hfi.bindingCount = hli.bindingCount = hpi.poolSizeCount = 2; hfi.pBindingFlags = hf2; hli.pBindings = hb2; hpi.pPoolSizes = hs2; }
        VkDescriptorSetLayout hl = VK_NULL_HANDLE; VkDescriptorPool hp = VK_NULL_HANDLE; VkDescriptorSet hset = VK_NULL_HANDLE;
        VkResult hr = pvkCreateDescriptorSetLayout(g_dev, &hli, NULL, &hl);
        if (hr == VK_SUCCESS) hr = pvkCreateDescriptorPool(g_dev, &hpi, NULL, &hp);
        if (hr == VK_SUCCESS) { VkDescriptorSetAllocateInfo hai = { VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO, NULL, hp, 1, &hl };
                                hr = pvkAllocateDescriptorSets(g_dev, &hai, &hset); }
        VkDescriptorImageInfo *fill = hr == VK_SUCCESS ? (VkDescriptorImageInfo *)malloc(sizeof *fill * NVMTL_BINDLESS_SLOTS) : NULL;
        if (fill && g_dummyImg.view) {
            for (uint32_t k = 0; k < NVMTL_BINDLESS_SLOTS; k++)
                fill[k] = (VkDescriptorImageInfo){ VK_NULL_HANDLE, (VkImageView)g_dummyImg.view, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL };
            VkWriteDescriptorSet hw = { VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, NULL, hset, 0, 0, NVMTL_BINDLESS_SLOTS,
                                        VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE, fill, NULL, NULL };
            pvkUpdateDescriptorSets(g_dev, 1, &hw, 0, NULL);
            g_heapLayout = hl; g_heapPool = hp; g_heapSet = hset;
            if (nvmtl_samp_heap_on()) {   /* #405 B4: every slot the dummy or the sampler interned at that index */
                VkDescriptorImageInfo *sf = (VkDescriptorImageInfo *)calloc(NVMTL_SAMPLER_HEAP_SLOTS, sizeof *sf);
                pthread_mutex_lock(&g_sampler_intern_lock);
                for (uint32_t k = 0; sf && k < NVMTL_SAMPLER_HEAP_SLOTS; k++)
                    sf[k] = (VkDescriptorImageInfo){ k && g_sampler_entries[k].refs ? g_sampler_entries[k].handle : g_dummySampler,
                                                     VK_NULL_HANDLE, VK_IMAGE_LAYOUT_UNDEFINED };
                if (sf) {
                    VkWriteDescriptorSet sw = { VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, NULL, hset, BSN_HEAP_SAMPLER_BINDING, 0,
                                                NVMTL_SAMPLER_HEAP_SLOTS, VK_DESCRIPTOR_TYPE_SAMPLER, sf, NULL, NULL };
                    pvkUpdateDescriptorSets(g_dev, 1, &sw, 0, NULL);
                    g_sampHeap = 1;
                }
                pthread_mutex_unlock(&g_sampler_intern_lock);
                free(sf);
                nvlog("vk: sampler heap %s - set 2 binding %u, %u samplers at their interned index", g_sampHeap ? "ready" : "NOT created (out of memory)",
                      BSN_HEAP_SAMPLER_BINDING, NVMTL_SAMPLER_HEAP_SLOTS);
            }
            nvlog("vk: BINDLESS heap ready - set 2, %d sampled images, every slot the dummy until a texture asks for its gpuResourceID", NVMTL_BINDLESS_SLOTS);
        } else {
            nvlog("vk: BINDLESS heap NOT created (vk result %d, fill %s) - gpuResourceID stays a lookup token, a runtime-indexed texture reads element 0",
                  (int)hr, fill ? "ok" : "none");
        }
        free(fill);
    }

    nvlog("vk: descriptor model ready — set 0, %d bindings (buffers 0-%d, textures %d-%d, samplers %d-%d)",
          NVMTL_NBIND, NVMTL_NBUF - 1, NVMTL_NBUF, NVMTL_NBUF + NVMTL_NTEX - 1, NVMTL_NBUF + NVMTL_NTEX, NVMTL_ADDRESS_BINDING - 1);
    nvlog("vk: + address table at %d, storage textures %d-%d (dummy %s)", NVMTL_ADDRESS_BINDING_NUMBER,
          NVMTL_STEX_BINDING_NUMBER, NVMTL_STEX_BINDING_NUMBER + NVMTL_NSTEX - 1, g_dummyStex.view ? "ok" : "MISSING");
    g_descriptor_state = 1;
    nvmtl_init_mark(BS_INIT_HEAP);   /* the bindless heap and the closing log lines */
    return 0;
}

static int ensure_descriptors(void) {
    pthread_mutex_lock(&g_desc_lock);
    int result = ensure_descriptors_locked();
    pthread_mutex_unlock(&g_desc_lock);
    return result;
}

static void nvmtl_heap_write_locked(uint32_t slot, void *view, VkImageLayout layout)
{
    VkDescriptorImageInfo ii = { VK_NULL_HANDLE, (VkImageView)view, layout };
    VkWriteDescriptorSet w = { VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, NULL, g_heapSet, 0, slot, 1, VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE, &ii, NULL, NULL };
    pvkUpdateDescriptorSets(g_dev, 1, &w, 0, NULL);
}
static uint32_t nvmtl_bindless_put_layout(void *view, VkImageLayout layout)
{
    if (!view || ensure_descriptors() || !g_heapSet) return 0;
    uint32_t slot = 0, live = 0;
    pthread_mutex_lock(&g_heap_lock);
    if (g_heap_next < NVMTL_BINDLESS_SLOTS) slot = g_heap_next++;
    else if (g_heap_fifo_n > NVMTL_BINDLESS_QUARANTINE) {
        slot = g_heap_fifo[g_heap_fifo_head]; g_heap_fifo_head = (g_heap_fifo_head + 1) % NVMTL_BINDLESS_SLOTS; g_heap_fifo_n--;
    }
    if (slot) { nvmtl_heap_write_locked(slot, view, layout); live = ++g_heap_live; }
    pthread_mutex_unlock(&g_heap_lock);
    if (!slot) { static int said; if (!said++) nvlog("vk: BINDLESS heap FULL (%d live) - this texture gets a lookup token, not a slot", NVMTL_BINDLESS_SLOTS); }
    else if ((live & 0xFFF) == 0) nvlog("vk: BINDLESS heap census - %u textures hold slots", live);
    return slot;
}
uint32_t nvmtl_vk_bindless_put(void *view)
{ return nvmtl_bindless_put_layout(view, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL); }
void nvmtl_vk_bindless_drop(uint32_t slot);
#define NVMTL_BL_CAP (1u << 18)
static void **g_bl_key; static uint32_t (*g_bl_val)[2]; static uint32_t g_bl_n; static pthread_mutex_t g_bl_lock = PTHREAD_MUTEX_INITIALIZER;
static uint32_t nvmtl_bl_hash(const void *p) { uint64_t x = (uint64_t)(uintptr_t)p; x ^= x >> 33; x *= 0xff51afd7ed558ccdull; x ^= x >> 33; return (uint32_t)x & (NVMTL_BL_CAP - 1); }
static int nvmtl_bl_find_locked(const void *v) { uint32_t h = nvmtl_bl_hash(v); while (g_bl_key[h]) { if (g_bl_key[h] == v) return (int)h; h = (h + 1) & (NVMTL_BL_CAP - 1); } return -1; }
static uint32_t nvmtl_bl_slot(void *view, int feedback)
{
    // Metal can bind a texture before the first pipeline creates the heap.
    if (!view || !g_bindless) return 0;
    pthread_mutex_lock(&g_bl_lock);
    if (!g_bl_key) { g_bl_key = (void **)calloc(NVMTL_BL_CAP, sizeof *g_bl_key); g_bl_val = calloc(NVMTL_BL_CAP, sizeof *g_bl_val);
        if (!g_bl_key || !g_bl_val) { free(g_bl_key); free(g_bl_val); g_bl_key = NULL; g_bl_val = NULL; pthread_mutex_unlock(&g_bl_lock); return 0; } }
    int at = nvmtl_bl_find_locked(view);
    if (at >= 0 && g_bl_val[at][feedback]) { uint32_t s = g_bl_val[at][feedback]; pthread_mutex_unlock(&g_bl_lock); return s; }
    const int full = at < 0 && g_bl_n >= NVMTL_BL_CAP / 2;
    pthread_mutex_unlock(&g_bl_lock);
    if (full) { static int said; if (!said++) nvlog("vk: bindless-all map FULL - this texture reads the dummy"); return 0; }
    uint32_t s = nvmtl_bindless_put_layout(view, feedback
        ? VK_IMAGE_LAYOUT_ATTACHMENT_FEEDBACK_LOOP_OPTIMAL_EXT : VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL);
    if (!s) return 0;
    pthread_mutex_lock(&g_bl_lock);
    at = nvmtl_bl_find_locked(view);
    if (at >= 0 && g_bl_val[at][feedback]) {
        uint32_t won = g_bl_val[at][feedback];
        pthread_mutex_unlock(&g_bl_lock); nvmtl_vk_bindless_drop(s); return won;
    }
    if (at < 0) {
        uint32_t h = nvmtl_bl_hash(view);
        while (g_bl_key[h]) h = (h + 1) & (NVMTL_BL_CAP - 1);
        at = (int)h;
        g_bl_key[at] = view;
        g_bl_val[at][0] = g_bl_val[at][1] = 0;
        g_bl_n++;
    }
    g_bl_val[at][feedback] = s;
    pthread_mutex_unlock(&g_bl_lock);
    { static unsigned said; if (said++ < 2) nvlog("vk: bindless-all - textures reach shaders as heap slots in the per-draw table (first slot %u)", s); }
    return s;
}
static void nvmtl_bl_forget(const void *view)
{
    if (!view) return;
    pthread_mutex_lock(&g_bl_lock);
    int at = g_bl_key ? nvmtl_bl_find_locked(view) : -1;
    if (at < 0) { pthread_mutex_unlock(&g_bl_lock); return; }
    uint32_t normal = g_bl_val[at][0], feedback = g_bl_val[at][1], i = (uint32_t)at, j = i;
    g_bl_key[i] = NULL; g_bl_n--;
    for (;;) {
        j = (j + 1) & (NVMTL_BL_CAP - 1);
        if (!g_bl_key[j]) break;
        uint32_t k = nvmtl_bl_hash(g_bl_key[j]);
        if ((j > i && (k <= i || k > j)) || (j < i && (k <= i && k > j))) { g_bl_key[i] = g_bl_key[j]; memcpy(g_bl_val[i], g_bl_val[j], sizeof g_bl_val[i]); g_bl_key[j] = NULL; i = j; }
    }
    pthread_mutex_unlock(&g_bl_lock);
    nvmtl_vk_bindless_drop(normal);
    nvmtl_vk_bindless_drop(feedback);
}
/* #123 fix 2: framebuffers kept by render pass, views and extent (nvmtl_fb_cache.h). A view or render pass being
   destroyed takes every framebuffer that names it along. Views and render passes are destroyed only after the GPU
   work that used them is done, so the framebuffers made with them are idle too. */
static nvmtl_fbc g_fbc;
static pthread_mutex_t g_fbc_lock = PTHREAD_MUTEX_INITIALIZER;
static void nvmtl_fbc_drop(const void *h)
{
    pthread_mutex_lock(&g_fbc_lock);
    for (void *fb; (fb = nvmtl_fbc_take_ref(&g_fbc, h)) != NULL; ) {
        pvkDestroyFramebuffer(g_dev, (VkFramebuffer)fb, NULL);
        nvmtl_vk_op_note(NVMTL_OC_FB_DROP);
    }
    pthread_mutex_unlock(&g_fbc_lock);
}
unsigned nvmtl_vk_fb_cached(void) { pthread_mutex_lock(&g_fbc_lock); const unsigned n = g_fbc.n; pthread_mutex_unlock(&g_fbc_lock); return n; }
static PFN_vkDestroyImageView g_bl_real_destroy_view;
static VKAPI_ATTR void VKAPI_CALL nvmtl_bl_destroy_view(VkDevice d, VkImageView v, const VkAllocationCallbacks *a)
{ nvmtl_bl_forget((const void *)v); nvmtl_fbc_drop((const void *)v); g_bl_real_destroy_view(d, v, a); }
static PFN_vkDestroyRenderPass g_fbc_real_destroy_rp;
static VKAPI_ATTR void VKAPI_CALL nvmtl_fbc_destroy_rp(VkDevice d, VkRenderPass rp, const VkAllocationCallbacks *a)
{ nvmtl_fbc_drop((const void *)rp); g_fbc_real_destroy_rp(d, rp, a); }
void nvmtl_bl_hook_destroy(void) {
    if (!g_bl_real_destroy_view && pvkDestroyImageView) { g_bl_real_destroy_view = pvkDestroyImageView; pvkDestroyImageView = nvmtl_bl_destroy_view; }
    if (!g_fbc_real_destroy_rp && pvkDestroyRenderPass) { g_fbc_real_destroy_rp = pvkDestroyRenderPass; pvkDestroyRenderPass = nvmtl_fbc_destroy_rp; }
}
/* #405 B2: slots handed out, slots released and waiting in the free list, the next never-used slot */
void nvmtl_vk_heap_census(uint32_t out[3])
{
    pthread_mutex_lock(&g_heap_lock);
    out[0] = g_heap_live; out[1] = g_heap_fifo_n; out[2] = g_heap_next;
    pthread_mutex_unlock(&g_heap_lock);
}
/* #405 B2 (bit 0x80): the NIR route reads sampled textures through the heap, which needs the heap to exist */
int nvmtl_vk_heap_textures(void) { return (g_opt & NVMTL_OPT_HEAP_TEX) && g_heapSet; }
int nvmtl_vk_heap_samplers(void) { return nvmtl_samp_heap_on() && g_heapSet && g_sampHeap; }
void nvmtl_vk_bindless_drop(uint32_t slot)
{
    if (!g_heapSet || !slot || slot >= NVMTL_BINDLESS_SLOTS) return;
    pthread_mutex_lock(&g_heap_lock);
    nvmtl_heap_write_locked(slot, g_dummyImg.view, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL);
    g_heap_fifo[(g_heap_fifo_head + g_heap_fifo_n) % NVMTL_BINDLESS_SLOTS] = slot; g_heap_fifo_n++;
    if (g_heap_live) g_heap_live--;
    pthread_mutex_unlock(&g_heap_lock);
}

int nvmtl_vk_bind_buffer_offset(nvk_cmdbuf *c, uint32_t set, uint32_t index, size_t offset);

static int nvmtl_bind_slot(nvk_cmdbuf *c, uint32_t set, uint32_t binding, uint8_t kind, void *h, size_t off)
{
    if (set > 1 || binding >= NVMTL_NBIND) return -1;
    if (!c->table) {
        c->table = calloc(1, sizeof(nvmtl_bindtable));
        if (!c->table) { nvlog("vk: out of memory for the binding table"); return -1; }
    }
    nvmtl_bindtable *t = (nvmtl_bindtable *)c->table;
    nvmtl_slot *sl = &t->s[set][binding];
    if (sl->kind != kind || sl->h != h || sl->off != off) {
        /* A rebound storage texture (not in the masks) forces a new set, as every rebind did before D4b; the other
           slots are judged against the pipeline's mask (nvmtl_set_reuse). chg covers the 256 low slots only. */
        if (binding >= NVMTL_STEX_BASE) t->dirty[set] = 1;
        if (binding < 256) t->chg[set][binding >> 6] |= 1ull << (binding & 63);
        if (binding < NVMTL_NBUF + NVMTL_NTEX) { t->addr_dirty[set] = 1; t->igen[set]++; }
        if (kind != NVMTL_SLOT_BUF || sl->kind != NVMTL_SLOT_BUF) t->texgen[set]++;
    }
    sl->kind = kind; sl->h = h; sl->off = off;
    // A fragment texture slot's bit in the feedback mask follows the slot, whatever binds it: `off` of a texture
    // binding is its feedback-loop layout flag (nvmtl_bind_texture_layout), and every other binding of the slot is plain.
    if (set == NVMTL_SET_FRAGMENT && binding >= NVMTL_NBUF && binding < NVMTL_NBUF + NVMTL_NTEX)
        nvmtl_feedback_slot_bind(c->coverage_feedback, binding - NVMTL_NBUF, kind == NVMTL_SLOT_TEX && off);
    return 0;
}

int nvmtl_vk_emb_same(nvk_cmdbuf *c, uint32_t set, const void *fn, const uint64_t *key, uint32_t n)
{
    nvmtl_bindtable *t = c ? (nvmtl_bindtable *)c->table : NULL;
    if (!t || set > 1 || !fn || n > NVMTL_EMB_KEYMAX || !nvmtl_dirty_only_on()) return 0;
    return t->emb_fn[set] == fn && t->emb_gen[set] == t->texgen[set] && t->emb_n[set] == n && !memcmp(t->emb_key[set], key, (size_t)n * 8);
}
void nvmtl_vk_emb_note(nvk_cmdbuf *c, uint32_t set, const void *fn, const uint64_t *key, uint32_t n)
{
    nvmtl_bindtable *t = c ? (nvmtl_bindtable *)c->table : NULL;
    if (!t || set > 1) return;
    if (!fn || n > NVMTL_EMB_KEYMAX) { t->emb_fn[set] = NULL; return; }
    t->emb_fn[set] = fn; t->emb_gen[set] = t->texgen[set]; t->emb_n[set] = n; memcpy(t->emb_key[set], key, (size_t)n * 8);
}
int nvmtl_vk_bind_buffer_offset(nvk_cmdbuf *c, uint32_t set, uint32_t index, size_t offset)
{
    if (set > 1 || index >= NVMTL_NBUF || !c->table) return -1;
    nvmtl_bindtable *t = (nvmtl_bindtable *)c->table;
    if (t->s[set][index].kind != NVMTL_SLOT_BUF) return -1;
    if (offset >= t->s[set][index].size) { nvlog("buffer offset %zu exceeds buffer length %zu", offset, t->s[set][index].size); return -1; }
    if (t->s[set][index].off != offset) { t->chg[set][index >> 6] |= 1ull << (index & 63); t->addr_dirty[set] = 1; t->igen[set]++; }
    t->s[set][index].off = offset;
    return 0;
}

#define NVMTL_TABLES_PER_PAGE 256
#define NVMTL_TABLE_BYTES ((2 * NVMTL_NBUF + NVMTL_NTEX) * sizeof(uint64_t))
typedef struct nvmtl_address_page { nvk_buffer buffer; struct nvmtl_address_page *next;
    uint64_t selfw[NVMTL_TABLES_PER_PAGE / 64];   /* #405 B1: table slots whose self pointers are written (they depend only on the slot) */
} nvmtl_address_page;
#define NVMTL_KEEP 256
static pthread_mutex_t g_keep_lock = PTHREAD_MUTEX_INITIALIZER;
static VkCommandPool g_keep_pool[NVMTL_KEEP]; static unsigned g_keep_npool;
static nvmtl_address_page *g_keep_page[NVMTL_KEEP]; static unsigned g_keep_npage;
static int nvmtl_keep_on(void)
{
    static int on = -1;
    if (on < 0) {
        const char *e = getenv("NVMTL_POOL_REUSE");
        on = (!e || e[0] == '1') && getenv("NVMTL_NO_POOL_REUSE") == NULL;
        if (on) nvlog("vk: pool reuse ON (default) - empty command pools and address pages kept (<= %d), reused only after proof of completion: %s", NVMTL_KEEP,
                      g_fence_completes ? "the fence (ANV on xe)" : "THE WITNESS");
        else nvlog("vk: pool reuse OFF by environment - command pools and address pages are created and destroyed per commit");
    }
    return on;
}
static VkCommandPool nvmtl_keep_pool_pop(void)
{
    VkCommandPool p = VK_NULL_HANDLE;
    if (!nvmtl_keep_on()) return p;
    pthread_mutex_lock(&g_keep_lock); if (g_keep_npool) p = g_keep_pool[--g_keep_npool]; pthread_mutex_unlock(&g_keep_lock);
    return p;
}
static int nvmtl_keep_pool_push(VkCommandPool p)
{
    int kept = 0;
    if (!nvmtl_keep_on()) return 0;
    pthread_mutex_lock(&g_keep_lock); if (g_keep_npool < NVMTL_KEEP) { g_keep_pool[g_keep_npool++] = p; kept = 1; } pthread_mutex_unlock(&g_keep_lock);
    return kept;
}
static nvmtl_address_page *nvmtl_keep_page_pop(void)
{
    nvmtl_address_page *p = NULL;
    if (!nvmtl_keep_on()) return p;
    pthread_mutex_lock(&g_keep_lock); if (g_keep_npage) p = g_keep_page[--g_keep_npage]; pthread_mutex_unlock(&g_keep_lock);
    return p;
}
static int nvmtl_keep_page_push(nvmtl_address_page *p)
{
    int kept = 0;
    if (!nvmtl_keep_on()) return 0;
    pthread_mutex_lock(&g_keep_lock); if (g_keep_npage < NVMTL_KEEP) { p->next = NULL; g_keep_page[g_keep_npage++] = p; kept = 1; } pthread_mutex_unlock(&g_keep_lock);
    return kept;
}
#define NVMTL_WIT_SLOTS 4096u
#define NVMTL_WSEQ_BLIND 0xFFFFFFFFu
static nvk_buffer g_wit; static int g_wit_state;
static uint32_t g_wit_seq;
static uint64_t g_wit_ok, g_wit_waited, g_wit_leak, g_wit_aliased, g_wit_blind, g_wit_ctl_run, g_wit_ctl_fired;
static int nvmtl_wit_ready(void)
{
    int st = __atomic_load_n(&g_wit_state, __ATOMIC_ACQUIRE);
    if (st) return st > 0;
    pthread_mutex_lock(&g_keep_lock);
    st = g_wit_state;
    if (!st) {
        if (nvmtl_vk_buffer_create(NVMTL_WIT_SLOTS * 4, 1, &g_wit) == 0 && g_wit.map) { memset(g_wit.map, 0, NVMTL_WIT_SLOTS * 4); st = 1; }
        else { nvmtl_vk_buffer_destroy(&g_wit); st = -1;
               nvlog("vk: keep witness buffer REFUSED - command pools and address pages go back to create/destroy per commit"); }
        __atomic_store_n(&g_wit_state, st, __ATOMIC_RELEASE);
    }
    pthread_mutex_unlock(&g_keep_lock);
    return st > 0;
}
static uint32_t nvmtl_wit_read(uint32_t s) { return ((volatile uint32_t *)g_wit.map)[s % NVMTL_WIT_SLOTS]; }
static uint32_t nvmtl_wit_record(nvk_cmdbuf *c)
{
    /* A command buffer that ran compiled machine code is never certified for reuse: the program, its
     * constant bank and its launch descriptor come from this pool's upload memory outside what the
     * witness proves finished, so a kept pool could be overwritten while the GPU still reads them. */
    if (c->in_rp || c->direct_sass) { __atomic_add_fetch(&g_wit_blind, 1, __ATOMIC_RELAXED); return NVMTL_WSEQ_BLIND; }
    /* 0: the fence certifies it (g_fence_completes). No barrier pair and no fill per command buffer, no slot to read
       at completion, and its pool and pages are reused once the wait has succeeded. */
    if (g_fence_completes) return 0;
    if (!nvmtl_wit_ready()) { __atomic_add_fetch(&g_wit_blind, 1, __ATOMIC_RELAXED); return NVMTL_WSEQ_BLIND; }
    uint32_t s;
    do s = __atomic_add_fetch(&g_wit_seq, 1, __ATOMIC_RELAXED); while (s == 0 || s == NVMTL_WSEQ_BLIND);
    VkMemoryBarrier toT = { VK_STRUCTURE_TYPE_MEMORY_BARRIER, NULL, VK_ACCESS_MEMORY_WRITE_BIT, VK_ACCESS_TRANSFER_WRITE_BIT };
    pvkCmdPipelineBarrier(c->cb, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT, 0, 1, &toT, 0, NULL, 0, NULL);
    pvkCmdFillBuffer(c->cb, (VkBuffer)g_wit.buf, (VkDeviceSize)(s % NVMTL_WIT_SLOTS) * 4, 4, s);
    VkMemoryBarrier toH = { VK_STRUCTURE_TYPE_MEMORY_BARRIER, NULL, VK_ACCESS_TRANSFER_WRITE_BIT, VK_ACCESS_HOST_READ_BIT };
    pvkCmdPipelineBarrier(c->cb, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_HOST_BIT, 0, 1, &toH, 0, NULL, 0, NULL);
    return s;
}
static void nvmtl_wit_control(uint32_t s)
{
    static int on = -1; if (on < 0) { const char *e = getenv("NVMTL_KEEP_WITNESS_CONTROL"); on = e && e[0] == '1'; }
    if (!on || s == 0 || s == NVMTL_WSEQ_BLIND) return;
    __atomic_add_fetch(&g_wit_ctl_run, 1, __ATOMIC_RELAXED);
    if (nvmtl_wit_read(s) != s) __atomic_add_fetch(&g_wit_ctl_fired, 1, __ATOMIC_RELAXED);
    else nvlog("vk: keep witness CONTROL DID NOT FIRE - slot already held %u before its submit; the witness proves nothing", s);
}
static int nvmtl_keep_verdict(uint32_t s)
{
    if (!nvmtl_keep_on() || s == NVMTL_WSEQ_BLIND) return 0;
    if (s == 0) return 1;
    if (g_state != 1 || g_wit_state <= 0) return -1;
    if (nvmtl_wit_read(s) == s) { __atomic_add_fetch(&g_wit_ok, 1, __ATOMIC_RELAXED); return 1; }
    static long wait_ms = -1; if (wait_ms < 0) { const char *e = getenv("NVMTL_WIT_WAIT_MS"); wait_ms = e ? atol(e) : 1000; }
    const uint64_t w0 = clock_gettime_nsec_np(CLOCK_MONOTONIC_RAW);
    for (;;) {
        const uint32_t v = nvmtl_wit_read(s);
        const uint64_t us = (clock_gettime_nsec_np(CLOCK_MONOTONIC_RAW) - w0) / 1000;
        if (v == s) {
            if (!__atomic_fetch_add(&g_wit_waited, 1, __ATOMIC_RELAXED))
                nvlog("vk: keep witness %u landed only %llu us AFTER the flush returned - the flush is not synchronous any more", s, (unsigned long long)us);
            return 1;
        }
        /* The ring has NVMTL_WIT_SLOTS slots: a command buffer retired after that many later witnesses
         * finds its slot rewritten by a newer one. Its fence already proved it finished, so its pool is
         * destroyed rather than reused; the backend stays up. */
        if ((int32_t)(v - s) > 0) {
            if (!__atomic_fetch_add(&g_wit_aliased, 1, __ATOMIC_RELAXED))
                nvlog("vk: keep witness %u overwritten by later %u - pool and pages destroyed, not reused", s, v);
            return 0;
        }
        if (us >= (uint64_t)wait_ms * 1000) {
            if (!__atomic_fetch_add(&g_wit_leak, 1, __ATOMIC_RELAXED))
                nvlog("vk: keep witness %u NOT seen after %ld ms (slot holds %u) - pool and pages LEAKED, not reused", s, wait_ms, v);
            return -1;
        }
        if (us < 1000) sched_yield(); else usleep(50);
    }
}
static int g_perf_on = -1;
static pthread_mutex_t g_perf_lock = PTHREAD_MUTEX_INITIALIZER;
typedef struct { uint64_t n, ns, bytes; } nvmtl_perf_acc;
static nvmtl_perf_acc g_perf[NVP_N]; static uint64_t g_perf_last;
static __thread int g_perf_kind;
uint64_t nvmtl_perf_now(void)
{
    if (g_perf_on < 0) { const char *e = getenv("NVMTL_PERF_LOG"); g_perf_on = e && e[0] && e[0] != '0'; }
    return g_perf_on ? clock_gettime_nsec_np(CLOCK_MONOTONIC_RAW) : 0;
}
void nvmtl_perf_note(int what, uint64_t t0, uint64_t bytes)
{
    if (!t0 || what < 0 || what >= NVP_N) return;
    const uint64_t dt = clock_gettime_nsec_np(CLOCK_MONOTONIC_RAW) - t0;
    pthread_mutex_lock(&g_perf_lock); g_perf[what].n++; g_perf[what].ns += dt; g_perf[what].bytes += bytes; pthread_mutex_unlock(&g_perf_lock);
}
static void nvmtl_perf_submit(unsigned sets, const uint64_t *pt)
{
    if (!pt[0]) return;
    static const char *const nm[NVP_N] = { "begin", "bufnew", "bufpool", "bufdel", "heap", "syncin", "syncout", "copy" };
    char s[640]; int k = 0; s[0] = 0;
    pthread_mutex_lock(&g_perf_lock);
    const double gap = !g_perf_kind && g_perf_last ? (double)(pt[0] - g_perf_last) / 1e3 : 0;
    for (int i = 0; i < NVP_N; i++) if (g_perf[i].n && k < (int)sizeof s - 64)
        k += snprintf(s + k, sizeof s - (size_t)k, " %s %llu:%.1f:%lluK", nm[i], (unsigned long long)g_perf[i].n,
                      (double)g_perf[i].ns / 1e3, (unsigned long long)(g_perf[i].bytes >> 10));
    memset(g_perf, 0, sizeof g_perf);
    if (!g_perf_kind) g_perf_last = pt[7];
    pthread_mutex_unlock(&g_perf_lock);
    fprintf(stderr, "PERFSUB k%d sets %u gap %.1f hook %.1f end %.1f fence %.1f submit %.1f wait %.1f retire %.1f wit %llu:%llu:%llu:%llu ctl %llu/%llu |%s\n",
            g_perf_kind, sets, gap, (double)(pt[1] - pt[0]) / 1e3, (double)(pt[2] - pt[1]) / 1e3, (double)(pt[3] - pt[2]) / 1e3,
            (double)(pt[4] - pt[3]) / 1e3, (double)(pt[5] - pt[4]) / 1e3, (double)(pt[7] - pt[6]) / 1e3,
            (unsigned long long)g_wit_ok, (unsigned long long)g_wit_waited, (unsigned long long)g_wit_leak,
            (unsigned long long)g_wit_blind, (unsigned long long)g_wit_ctl_fired, (unsigned long long)g_wit_ctl_run, s);
}
static int nvmtl_address_snapshot(nvk_cmdbuf *c, uint32_t which, VkDescriptorBufferInfo *out) {
    unsigned slot = c->address_count % NVMTL_TABLES_PER_PAGE;
    nvmtl_address_page *page = c->address_pages;
    if (slot == 0) {
        page = nvmtl_keep_page_pop();
        if (!page) {
            page = calloc(1, sizeof(*page));
            if (!page) return -1;
            const uint64_t t0 = bs_gpu_stats ? mach_absolute_time() : 0;
            const int bad = nvmtl_vk_buffer_create(NVMTL_TABLE_BYTES * NVMTL_TABLES_PER_PAGE, 1, &page->buffer);
            if (t0) { bs_draw.tl[BS_DT_PAGE_TICKS] += mach_absolute_time() - t0; bs_draw.tl[BS_DT_PAGE_N]++; }
            if (bad) { nvmtl_vk_buffer_destroy(&page->buffer); free(page); return -1; }
        }
        page->next = c->address_pages; c->address_pages = page;
    }
    uint64_t *addresses = (uint64_t *)((uint8_t *)page->buffer.map + slot * NVMTL_TABLE_BYTES);
    nvmtl_bindtable *t = c->table;
    const uint64_t dummy = nvmtl_vk_buffer_address(&g_dummyBuf);
    for (unsigned i = 0; i < NVMTL_NBUF; ++i) {
        nvmtl_slot *s = t ? &t->s[which][i] : NULL;
        addresses[i] = s && s->kind == NVMTL_SLOT_BUF ? s->address + s->off : dummy;
    }
    uint64_t self = nvmtl_vk_buffer_address(&page->buffer);
    if (!self) nvlog("address table: page has no device address - array_ref<void> arguments will read 0");
    else self += slot * NVMTL_TABLE_BYTES;
    /* #405 B1 (0x40): the self pointers are written once per page slot, the texture heap slots only for a stage that
       reads the heap (set 2): a stage without it has no use for a heap index */
    const int lean = nvmtl_lean();
    const uint64_t sbit = 1ull << (slot & 63);
    uint64_t bytes = NVMTL_NBUF * sizeof(uint64_t);
    if (!lean || !(page->selfw[slot >> 6] & sbit)) {
        for (unsigned i = 0; i < NVMTL_NBUF; ++i) addresses[NVMTL_NBUF + i] = self ? self + i * sizeof(uint64_t) : 0;
        if (lean) page->selfw[slot >> 6] |= sbit;
        bytes += NVMTL_NBUF * sizeof(uint64_t);
    }
    if (!lean || !(which < 2 && c->tab_noheap[which])) {
        for (unsigned i = 0; i < NVMTL_NTEX; ++i) {
            const nvmtl_slot *s = t ? &t->s[which][NVMTL_NBUF + i] : NULL;
            addresses[2 * NVMTL_NBUF + i] = (s && s->kind == NVMTL_SLOT_TEX && s->h) ? (uint64_t)s->size : 0;
        }
        if (nvmtl_samp_heap_on() && t)   /* #405 B4: sampler n's heap slot in the high word of entry 2 * 32 + n */
            for (unsigned i = 0; i < NVMTL_NSAMP; ++i) {
                const nvmtl_slot *s = &t->s[which][NVMTL_NBUF + NVMTL_NTEX + i];
                if (s->kind == NVMTL_SLOT_SAMP) addresses[2 * NVMTL_NBUF + i] |= (uint64_t)(uint32_t)s->size << 32;
            }
        bytes += NVMTL_NTEX * sizeof(uint64_t);
    }
    c->table_bytes += bytes;
    if (t && which < 2) {   /* #405 B3: the newest table of the stage, for a push-constant reader */
        t->tab_igen[which] = t->igen[which]; t->tab_addr[which] = self;
        t->tab_heap[which] = (uint8_t)(!lean || !c->tab_noheap[which]);
    }
    *out = (VkDescriptorBufferInfo){ page->buffer.buf, slot * NVMTL_TABLE_BYTES, NVMTL_TABLE_BYTES };
    c->address_count++;
    return 0;
}

static void nvmtl_spirv_retarget_set(uint32_t *w, size_t words, uint32_t newSet)
{
    if (words < 5 || w[0] != 0x07230203u) return;
    size_t i = 5;
    while (i < words) {
        uint32_t count = w[i] >> 16, op = w[i] & 0xffff;
        if (count == 0 || i + count > words) return;
        if (op == 71  && count >= 4 && w[i + 2] == 34  && w[i + 3] == 0) w[i + 3] = newSet;
        i += count;
    }
}

static uint32_t nvmtl_spirv_has_specid(const void *code, size_t words, uint32_t id)
{
    const uint32_t *w = code;
    for (size_t i = 5; i < words; ) {
        uint32_t wc = w[i] >> 16, op = w[i] & 0xffff;
        if (!wc || i + wc > words) return 0;
        if (op == 71 && wc >= 4 && w[i + 2] == 1 && w[i + 3] == id) return 1;
        if (op == 54) return 0;
        i += wc;
    }
    return 0;
}
static inline int nvmtl_declared_any(const uint64_t d[8])
{
    for (int k = 0; k < 8; k++) if (d[k]) return 1;
    return 0;
}
static int nvmtl_spirv_uses_set(const void *code, size_t words, uint32_t set)
{
    const uint32_t *w = (const uint32_t *)code;
    if (!w || words < 5 || w[0] != 0x07230203u) return 0;
    for (size_t i = 5; i < words; ) {
        uint32_t count = w[i] >> 16, op = w[i] & 0xffff;
        if (count == 0 || i + count > words) return 0;
        if (op == 71 && count >= 4 && w[i + 2] == 34 && w[i + 3] == set) return 1;
        i += count;
    }
    return 0;
}

#define NVMTL_DESC_BATCH_MAX 32
static nvmtl_desc_recycle g_desc_recycle;   /* retired sets for reuse (nvmtl_desc_recycle.h); under g_desc_lock */
static nvmtl_desc_recycle g_desc_recycle1;  /* #405 B1 (0x40): retired sets of the fragment layout */
/* #405 B1 (0x40): the next slot at or after i that the mask holds, below the storage textures; NULL holds every slot */
static inline uint32_t nvmtl_mask_next(const uint64_t *m, uint32_t i)
{
    if (!m) return i;
    while (i < NVMTL_STEX_BASE) {
        const uint64_t w = m[i >> 6] >> (i & 63);
        if (w) { i += (uint32_t)__builtin_ctzll(w); return i < NVMTL_STEX_BASE ? i : NVMTL_STEX_BASE; }
        i = (i | 63) + 1;
    }
    return NVMTL_STEX_BASE;
}
/* #405 B1 (0x40): the set_dup key is a measurement; with the bit it is kept only under NVMTL_ENC78_CENSUS */
static int nvmtl_setdup_on(void)
{
    if (!nvmtl_lean()) return 1;
    if (g_e78_census < 0) { const char *e = getenv("NVMTL_ENC78_CENSUS"); g_e78_census = e ? atoi(e) : 0; }
    return g_e78_census != 0;
}
static unsigned nvmtl_desc_batch(void)
{
    static int n = -1;
    if (n < 0) {
        const char *e = getenv("NVMTL_DESC_BATCH");
        n = e && *e ? atoi(e) : NVMTL_DESC_BATCH_MAX;
        if (n < 1) n = 1;
        if (n > NVMTL_DESC_BATCH_MAX) n = NVMTL_DESC_BATCH_MAX;
    }
    return (unsigned)n;
}
static VkDescriptorSet nvmtl_snapshot_set_m(nvk_cmdbuf *c, uint32_t which, uint32_t stex_hi, const uint64_t *mask, const uint64_t *tb);
static VkDescriptorSet nvmtl_snapshot_set(nvk_cmdbuf *c, uint32_t which, uint32_t stex_hi)
{
    return nvmtl_snapshot_set_m(c, which, stex_hi, NULL, NULL);
}
static VkDescriptorSet nvmtl_snapshot_set_t(nvk_cmdbuf *c, uint32_t which, uint32_t stex_hi, const uint64_t *tb)
{
    return nvmtl_snapshot_set_m(c, which, stex_hi, NULL, tb);
}
#define NVMTL_E78_HAS(m, i) (!(m) || (((m)[(i) >> 6] >> ((i) & 63)) & 1))
/* #123 per-draw descriptors: would a per-command-buffer set cache hit? Each new set's key goes into a small table of
   the recording; a key already there counts set_dup. Counted only, no set is reused. 64-bit keys, so a collision can
   count a set that differs; the table stops taking keys at 384. */
static inline uint64_t nvmtl_setkey_mix(uint64_t h, uint64_t a, uint64_t b)
{
    h = (h ^ a) * 1099511628211ull; h ^= h >> 31;
    h = (h ^ b) * 1099511628211ull; h ^= h >> 29;
    return h;
}
#define NVMTL_SETKEY_CAP 512u
static void nvmtl_setkey_note(nvk_cmdbuf *c, uint64_t key)
{
    if (!key) key = 1;
    if (!c->nsetkeys) { c->setkey0 = key; c->nsetkeys = 1; return; }   /* one set cannot repeat: no table yet */
    uint64_t *tab = (uint64_t *)c->setkeys;
    if (!tab) {
        if (!(tab = (uint64_t *)calloc(NVMTL_SETKEY_CAP, sizeof *tab))) return;
        c->setkeys = tab;
        tab[(c->setkey0 ^ (c->setkey0 >> 23)) & (NVMTL_SETKEY_CAP - 1)] = c->setkey0;
    }
    if (c->nsetkeys >= NVMTL_SETKEY_CAP * 3 / 4) return;
    for (unsigned k = (unsigned)(key ^ (key >> 23)) & (NVMTL_SETKEY_CAP - 1); ; k = (k + 1) & (NVMTL_SETKEY_CAP - 1)) {
        if (tab[k] == key) { c->set_dup++; return; }
        if (!tab[k]) { tab[k] = key; c->nsetkeys++; return; }
    }
}
static VkDescriptorSet nvmtl_snapshot_set_md(nvk_cmdbuf *c, uint32_t which, uint32_t stex_hi, const uint64_t *mask, const uint64_t *tb,
                                             VkDescriptorSet from, const uint64_t *copym);
static VkDescriptorSet nvmtl_snapshot_set_m(nvk_cmdbuf *c, uint32_t which, uint32_t stex_hi, const uint64_t *mask, const uint64_t *tb)
{ return nvmtl_snapshot_set_md(c, which, stex_hi, mask, tb, VK_NULL_HANDLE, NULL); }
#define NVMTL_COPY_HAS(m, i) ((m) && (((m)[(i) >> 6] >> ((i) & 63)) & 1))
static VkDescriptorSet nvmtl_snapshot_set_md(nvk_cmdbuf *c, uint32_t which, uint32_t stex_hi, const uint64_t *mask, const uint64_t *tb,
                                             VkDescriptorSet from, const uint64_t *copym)
{
    VkDescriptorSet set = VK_NULL_HANDLE; VkDescriptorPool pool = VK_NULL_HANDLE;
    VkResult r = VK_ERROR_OUT_OF_POOL_MEMORY;
    int recycled = 0;
    /* #405 B1 (0x40): a fragment set has its own layout, batch and recycle list */
    const unsigned lay = nvmtl_lean() && which == 1;
    void **dcache = lay ? c->dcache1 : c->dcache; unsigned *ndcache = lay ? &c->ndcache1 : &c->ndcache;
    void **dcachepool = lay ? &c->dcachepool1 : &c->dcachepool; unsigned *dcache_recycled = lay ? &c->dcache1_recycled : &c->dcache_recycled;
    nvmtl_desc_recycle *rlist = lay ? &g_desc_recycle1 : &g_desc_recycle;
    if (*ndcache) {
        set = (VkDescriptorSet)dcache[--*ndcache];
        pool = (VkDescriptorPool)*dcachepool;
        r = VK_SUCCESS; recycled = (int)*dcache_recycled;
        if (c->nsets == c->capsets) {
            unsigned cap = c->capsets ? c->capsets * 2 : 64;
            nvk_setref *grown = (nvk_setref *)realloc(c->sets, cap * sizeof *grown);
            if (grown) { c->sets = grown; c->capsets = cap; }
            else { dcache[(*ndcache)++] = (void *)set; c->skipped++; return VK_NULL_HANDLE; }
        }
    } else {
        if (!bs_gpu_stats) {
            pthread_mutex_lock(&g_desc_lock);
        } else if (pthread_mutex_trylock(&g_desc_lock)) {
            const uint64_t t0 = mach_absolute_time();
            pthread_mutex_lock(&g_desc_lock);
            bs_draw.tl[BS_DT_LOCK_TICKS] += mach_absolute_time() - t0;
        }
        if (ensure_descriptors_locked()) { pthread_mutex_unlock(&g_desc_lock); c->skipped++; return VK_NULL_HANDLE; }
        unsigned n = nvmtl_desc_batch();
        VkDescriptorSetLayout ls[NVMTL_DESC_BATCH_MAX];
        VkDescriptorSet got[NVMTL_DESC_BATCH_MAX];
        for (unsigned k = 0; k < NVMTL_DESC_BATCH_MAX; k++) ls[k] = nvmtl_set_layout(which);
        void *rpool = NULL;
        unsigned taken = nvmtl_desc_recycle_take(rlist, n, (void **)got, &rpool);
        if (taken) { n = taken; pool = (VkDescriptorPool)rpool; r = VK_SUCCESS; recycled = 1; }
        else for (;;) {
            r = VK_ERROR_OUT_OF_POOL_MEMORY;
            for (unsigned k = g_ndescPools; k-- > 0 && r != VK_SUCCESS;) {
                VkDescriptorSetAllocateInfo ai = { VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO, NULL, g_descPools[k], n, ls };
                pool = g_descPools[k]; r = pvkAllocateDescriptorSets(g_dev, &ai, got);
                if (r != VK_SUCCESS) c->set_fail++;
            }
            if (r != VK_SUCCESS && nvmtl_desc_pool_open(NVMTL_POOL_SETS) == 0) {
                VkDescriptorSetAllocateInfo ai = { VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO, NULL, g_descPools[g_ndescPools - 1], n, ls };
                pool = g_descPools[g_ndescPools - 1]; r = pvkAllocateDescriptorSets(g_dev, &ai, got);
                if (r != VK_SUCCESS) c->set_fail++;
            }
            if (r == VK_SUCCESS || n == 1) break;
            n = 1;
        }
        if (r == VK_SUCCESS) {
            set = got[0];
            *dcachepool = (void *)pool; *dcache_recycled = (unsigned)recycled;
            for (unsigned k = 1; k < n; k++) dcache[(*ndcache)++] = (void *)got[k];
        }
        if (r == VK_SUCCESS && c->nsets == c->capsets) {
            unsigned cap = c->capsets ? c->capsets * 2 : 64;
            nvk_setref *grown = (nvk_setref *)realloc(c->sets, cap * sizeof *grown);
            if (grown) { c->sets = grown; c->capsets = cap; }
            else {
                pvkFreeDescriptorSets(g_dev, pool, 1, &set);
                if (*ndcache) {
                    VkDescriptorSet back[NVMTL_DESC_BATCH_MAX];
                    for (unsigned k = 0; k < *ndcache; k++) back[k] = (VkDescriptorSet)dcache[k];
                    pvkFreeDescriptorSets(g_dev, pool, *ndcache, back);
                    *ndcache = 0; *dcachepool = NULL;
                }
                r = VK_ERROR_OUT_OF_HOST_MEMORY;
            }
        }
        pthread_mutex_unlock(&g_desc_lock);
    }
    if (r != VK_SUCCESS) {
        nvlog("vk: descriptor set allocation FAILED (%d) with %u pools — this draw is SKIPPED, not recorded blind", r, g_ndescPools);
        c->skipped++; return VK_NULL_HANDLE;
    }
    c->sets[c->nsets++] = (nvk_setref){ pool, set, lay };
    c->set_taken++; c->set_recycled += (unsigned)recycled;
    VkWriteDescriptorSet w[NVMTL_NBIND];
    VkCopyDescriptorSet cp[NVMTL_NBIND]; uint32_t ncp = 0;
    if (!from) copym = NULL;
    VkDescriptorBufferInfo bi[NVMTL_NBIND];
    VkDescriptorImageInfo  ii[NVMTL_NBIND];
    VkBufferView tv[NVMTL_NBIND];
    VkDescriptorBufferInfo addressInfo = { 0 };   /* zero when the set has no address table (its key reads it) */
    if (!g_mutable) tb = NULL;
    if (NVMTL_E78_HAS(mask, NVMTL_ADDRESS_BINDING)) {
        if (nvmtl_address_snapshot(c, which, &addressInfo)) { c->skipped++; return VK_NULL_HANDLE; }
        /* D4b DP3: the descriptor covers the page from offset 0 and the table's place is the dynamic offset, so a
           later table in the same page needs no new descriptor */
        if (which < 2 && nvmtl_table_dyn()) { c->addr_dyn[which] = (uint32_t)addressInfo.offset; addressInfo.offset = 0; }
        if (which < 2 && c->table) ((nvmtl_bindtable *)c->table)->tab_page[which] = (void *)addressInfo.buffer;
    } else if (which < 2) c->addr_dyn[which] = 0;
    VkDescriptorBufferInfo dummyB = { (VkBuffer)g_dummyBuf.buf, 0, VK_WHOLE_SIZE };
    VkDescriptorImageInfo  dummyI = { VK_NULL_HANDLE, (VkImageView)g_dummyImg.view, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL };
    VkDescriptorImageInfo  dummyS = { g_dummySampler, VK_NULL_HANDLE, VK_IMAGE_LAYOUT_UNDEFINED };
    nvmtl_bindtable *t = (nvmtl_bindtable *)c->table;
    uint32_t nw = 0;
    /* #405 B1 (0x40): the loop visits only the mask's slots, an unchanged buffer slot is copied like a texture, and the
       set_dup key below is a census-only measurement */
    const int lean = nvmtl_lean(), dupkey = nvmtl_setdup_on();
    /* #123 per-draw descriptors (measurement only): the set's key, to count new sets equal to one made before */
    uint64_t key = dupkey ? nvmtl_setkey_mix(nvmtl_setkey_mix(nvmtl_setkey_mix(1469598103934665603ull, which, stex_hi),
                                                     (uintptr_t)mask, (uintptr_t)tb), (uintptr_t)addressInfo.buffer, addressInfo.offset) : 0;
    uint32_t visits = 0;
#define NVMTL_SET_SLOT(i) do {   /* one slot of the set: a write, a copy, or nothing; continue leaves the slot */ \
        VkDescriptorType ty = binding_type(i); \
        const nvmtl_slot *sl = t ? &t->s[which][i] : NULL; \
        if (sl && dupkey) key = nvmtl_setkey_mix(nvmtl_setkey_mix(key, i, sl->kind), (uintptr_t)sl->h, sl->off); \
        const VkDescriptorBufferInfo *pb = NULL; const VkDescriptorImageInfo *pi = NULL; \
        if (ty == VK_DESCRIPTOR_TYPE_STORAGE_BUFFER || ty == VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER_DYNAMIC) { \
            if (lean && i != NVMTL_ADDRESS_BINDING && NVMTL_COPY_HAS(copym, i)) { cp[ncp++] = (VkCopyDescriptorSet){ VK_STRUCTURE_TYPE_COPY_DESCRIPTOR_SET, NULL, from, NVMTL_BINDING_NUMBER(i), 0, set, NVMTL_BINDING_NUMBER(i), 0, 1 }; continue; } \
            if (i == NVMTL_ADDRESS_BINDING) pb = &addressInfo; \
            else if (sl && sl->kind == NVMTL_SLOT_BUF && (sl->off % NVMTL_SSBO_ALIGN) == 0) { \
                bi[i] = (VkDescriptorBufferInfo){ (VkBuffer)sl->h, sl->off, VK_WHOLE_SIZE }; pb = &bi[i]; \
            } else { \
                if (sl && sl->kind == NVMTL_SLOT_BUF) { static int said; if (!said++) nvlog("vk: buffer slot %u is bound at offset %zu, not a multiple of %d — reachable only through the address table", i, sl->off, NVMTL_SSBO_ALIGN); } \
                pb = &dummyB; \
            } \
        } else if (ty == VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE) { \
            const uint32_t k = i - NVMTL_NBUF; const int wantT = tb && ((tb[k >> 6] >> (k & 63)) & 1); \
            if (wantT) { \
                tv[i] = (VkBufferView)(sl && sl->kind == NVMTL_SLOT_TEXBUF && sl->h ? sl->h : g_dummyTexView); \
                w[nw++] = (VkWriteDescriptorSet){ VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, NULL, set, NVMTL_BINDING_NUMBER(i), 0, 1, VK_DESCRIPTOR_TYPE_UNIFORM_TEXEL_BUFFER, NULL, NULL, &tv[i] }; \
                continue; \
            } \
            if (NVMTL_COPY_HAS(copym, i)) { cp[ncp++] = (VkCopyDescriptorSet){ VK_STRUCTURE_TYPE_COPY_DESCRIPTOR_SET, NULL, from, NVMTL_BINDING_NUMBER(i), 0, set, NVMTL_BINDING_NUMBER(i), 0, 1 }; continue; } \
            if (sl && sl->kind == NVMTL_SLOT_TEX) { ii[i] = (VkDescriptorImageInfo){ VK_NULL_HANDLE, (VkImageView)sl->h, sl->off \
                ? VK_IMAGE_LAYOUT_ATTACHMENT_FEEDBACK_LOOP_OPTIMAL_EXT : VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL }; pi = &ii[i]; } \
            else pi = &dummyI; \
        } else { \
            if (NVMTL_COPY_HAS(copym, i)) { cp[ncp++] = (VkCopyDescriptorSet){ VK_STRUCTURE_TYPE_COPY_DESCRIPTOR_SET, NULL, from, NVMTL_BINDING_NUMBER(i), 0, set, NVMTL_BINDING_NUMBER(i), 0, 1 }; continue; } \
            if (sl && sl->kind == NVMTL_SLOT_SAMP) { ii[i] = (VkDescriptorImageInfo){ (VkSampler)sl->h, VK_NULL_HANDLE, VK_IMAGE_LAYOUT_UNDEFINED }; pi = &ii[i]; } \
            else pi = &dummyS; \
        } \
        w[nw++] = (VkWriteDescriptorSet){ VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, NULL, set, NVMTL_BINDING_NUMBER(i), 0, 1, ty, pi, pb, NULL }; \
    } while (0)
    if (!lean) {
        for (uint32_t i = 0; i < NVMTL_STEX_BASE; i++) {
            if (!NVMTL_E78_HAS(mask, i)) continue;
            NVMTL_SET_SLOT(i);
        }
        visits = NVMTL_STEX_BASE;
    } else for (uint32_t i = nvmtl_mask_next(mask, 0); i < NVMTL_STEX_BASE; i = nvmtl_mask_next(mask, i + 1)) {
        visits++;
        NVMTL_SET_SLOT(i);
    }
#undef NVMTL_SET_SLOT
    if (stex_hi > NVMTL_NSTEX) stex_hi = NVMTL_NSTEX;
    for (uint32_t j = 0; j < stex_hi; j++) {
        uint32_t i = NVMTL_STEX_BASE + j;
        visits++;
        const nvmtl_slot *sl = t ? &t->s[which][i] : NULL;
        if (sl && dupkey) key = nvmtl_setkey_mix(nvmtl_setkey_mix(key, i, sl->kind), (uintptr_t)sl->h, sl->off);
        if (tb && ((tb[2 + (j >> 6)] >> (j & 63)) & 1)) {
            tv[i] = (VkBufferView)(sl && sl->kind == NVMTL_SLOT_TEXBUF && sl->h ? sl->h : g_dummyTexView);
            w[nw++] = (VkWriteDescriptorSet){ VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, NULL, set, NVMTL_BINDING_NUMBER(i), 0, 1, VK_DESCRIPTOR_TYPE_STORAGE_TEXEL_BUFFER, NULL, NULL, &tv[i] };
            continue;
        }
        if (NVMTL_COPY_HAS(copym, i)) { cp[ncp++] = (VkCopyDescriptorSet){ VK_STRUCTURE_TYPE_COPY_DESCRIPTOR_SET, NULL, from, NVMTL_BINDING_NUMBER(i), 0, set, NVMTL_BINDING_NUMBER(i), 0, 1 }; continue; }
        int bound = sl && sl->kind == NVMTL_SLOT_TEX && sl->h;
        void *view = bound ? sl->h : g_dummyStex.view;
        if (!bound) { static int said; if (!said++) nvlog("vk: storage texture %u is declared by the shader (through %u) but nothing writable is bound there — %s", j, stex_hi - 1, view ? "dummy" : "left UNWRITTEN"); }
        if (!view) continue;
        ii[i] = (VkDescriptorImageInfo){ VK_NULL_HANDLE, (VkImageView)view, VK_IMAGE_LAYOUT_GENERAL };
        w[nw++] = (VkWriteDescriptorSet){ VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, NULL, set, NVMTL_BINDING_NUMBER(i), 0, 1, VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, &ii[i], NULL, NULL };
    }
    nvmtl_enc78_count(E78C_WRITES, nw); c->set_writes += nw; c->set_copies += ncp; c->upd_calls++; c->slot_visits += visits;
    if (dupkey) nvmtl_setkey_note(c, key);
    pvkUpdateDescriptorSets(g_dev, nw, w, ncp, cp);
    return set;
}
static VkDescriptorSet nvmtl_snapshot_set_c(nvk_cmdbuf *c, uint32_t which, const nvk_pipeline *p)
{
    nvmtl_bindtable *t = (nvmtl_bindtable *)c->table;
    if (!t || which > 1 || !nvmtl_enc78_on(NVMTL_E78_H3) || p->tbany) return nvmtl_snapshot_set_t(c, which, p->stex_hi[which], p->tbany ? p->tbm[which] : NULL);
    const uint64_t all[4] = { ~0ull, ~0ull, ~0ull, ~0ull };
    const uint64_t *pm = p->bmask_ok ? p->bmask : (p->gmask_ok && which < 2) ? p->gmask[which] : all;
    uint32_t hi = p->stex_hi[which];
    /* #667 (switch on only): a capable stage (bdfd094's condition, fixed per pipeline in ecls) whose class is in the
       mask is bound the empty set; the table keeps its last set */
    if (g_emptySet[which] && p->ecls[which] && p->gmask_ok && !p->bmask_ok && !hi && !(pm[0] | pm[1] | pm[2] | pm[3])) {
        const unsigned cell = nvmtl_empty_cell(p->ecls[which]);
        atomic_fetch_add_explicit(&g_empty_elig[cell], 1, memory_order_relaxed);
        if (nvmtl_empty_take(atomic_load_explicit(&g_empty_mask, memory_order_relaxed), p->ecls[which])) {
            atomic_fetch_add_explicit(&g_empty_taken[cell], 1, memory_order_relaxed);
            c->addr_dyn[which] = 0; c->set_empty++; nvmtl_vk_op_note(NVMTL_OC_SET_EMPTY);
            return g_emptySet[which];
        }
    }
    const int held = t->last[which] && t->last_idx[which] < c->nsets && (VkDescriptorSet)c->sets[t->last_idx[which]].set == t->last[which];
    int live = held && !t->dirty[which];
    /* D4b DP3: the set is kept when nothing the pipeline reads was rebound; a moved buffer that the stage reaches only
       through the address table costs a new table in the same page, passed as the dynamic offset. */
    const nvmtl_address_page *pg = (const nvmtl_address_page *)c->address_pages;
    /* #405 B1 (0x40): a table written for a stage that reads no heap lacks the texture heap slots, so a heap reader
       cannot keep it even when no input changed */
    const int heap_stale = nvmtl_lean() && !c->tab_noheap[which] && !t->last_heap[which];
    const nvmtl_set_reuse_in in = { pm, t->lastw[which], t->chg[which], hi, t->last_hi[which], NVMTL_ADDRESS_BINDING, live,
                                    t->addr_dirty[which] || heap_stale, nvmtl_table_dyn(),
                                    (c->address_count % NVMTL_TABLES_PER_PAGE) != 0 && pg && pg->buffer.buf == t->last_page[which] };
    const int keep = nvmtl_set_reuse(&in);
    if (keep == NVMTL_SET_KEEP) {
        c->addr_dyn[which] = t->last_dyn[which];
        nvmtl_enc78_count(E78C_SETREUSE, 1); c->set_reuse++; return t->last[which];
    }
    if (keep == NVMTL_SET_KEEP_TABLE) {
        VkDescriptorBufferInfo table;
        if (!nvmtl_address_snapshot(c, which, &table) && (void *)table.buffer == t->last_page[which]) {
            c->addr_dyn[which] = t->last_dyn[which] = (uint32_t)table.offset; t->addr_dirty[which] = 0;
            t->last_heap[which] = (uint8_t)!c->tab_noheap[which];
            nvmtl_enc78_count(E78C_SETREUSE, 1); c->set_reuse++; return t->last[which];
        }
    }
    uint64_t m[4];
    for (int k = 0; k < 4; k++) m[k] = pm[k] | (live ? t->lastw[which][k] : 0);
    if (live && t->last_hi[which] > hi) hi = t->last_hi[which];
    VkDescriptorSet from = VK_NULL_HANDLE; uint64_t cm[4] = { 0, 0, 0, 0 };
    if (live && nvmtl_dirty_only_on()) {
        from = t->last[which];
        nvmtl_set_copy_mask(t->lastw[which], t->chg[which], t->last_hi[which], NVMTL_STEX_BASE, NVMTL_NSTEX, cm);
    }
    t->tab_page[which] = NULL;
    VkDescriptorSet s = nvmtl_snapshot_set_md(c, which, hi, m, NULL, from, from ? cm : NULL);
    if (!s) return s;
    if (!held) { c->set_first++; nvmtl_vk_op_note(NVMTL_OC_SET_FIRST); }
    t->last[which] = s; t->last_idx[which] = c->nsets - 1; t->last_hi[which] = hi; t->dirty[which] = 0;
    memset(t->chg[which], 0, sizeof t->chg[which]);
    memcpy(t->lastw[which], m, sizeof m);
    t->addr_dirty[which] = 0; t->last_page[which] = t->tab_page[which]; t->last_dyn[which] = c->addr_dyn[which];
    t->last_heap[which] = (uint8_t)!c->tab_noheap[which];
    nvmtl_enc78_count(E78C_SETNEW, 1);
    return s;
}

/* #667: classes, readout and the runtime mask of the empty stage set (nvmtl_empty_set.h) */
void nvmtl_vk_pipeline_empty_tag(nvk_pipeline *p, int linked, const char *label, const char *vname, const char *fname)
{
    if (!p) return;
    const int ce = (vname && strstr(vname, "custom_effect")) || (fname && strstr(fname, "custom_effect"));
    for (uint32_t k = 0; k < 2; k++) {
        const uint64_t *m = p->gmask[k];
        p->ecls[k] = nvmtl_empty_class(k, (int)p->gmask_ok, (int)p->bmask_ok, p->tbany, p->stex_hi[k], !(m[0] | m[1] | m[2] | m[3]),
                                       (int)((p->esrc >> k) & 1u), linked || ce, p->stex_hi[k ^ 1]);
        const unsigned cell = nvmtl_empty_cell(p->ecls[k]);
        if (!g_empty_on || cell >= NVMTL_EMPTY_CELLS) continue;
        const uint32_t nth = atomic_fetch_add_explicit(&g_empty_named[cell], 1, memory_order_relaxed);
        if (nth < 4)
            nvlog("empty667: class %s pipeline %u: %p label \"%s\" vertex %s fragment %s%s", nvmtl_empty_cell_name(cell), nth + 1,
                  (void *)p, label ? label : "", vname ? vname : "?", fname ? fname : "?", linked ? " (linked functions)" : "");
    }
}
uint32_t nvmtl_vk_empty_mask(void) { return atomic_load_explicit(&g_empty_mask, memory_order_relaxed); }
void nvmtl_vk_empty_counts(uint64_t elig[], uint64_t taken[])
{
    for (unsigned i = 0; i < NVMTL_EMPTY_CELLS; i++) {
        if (elig) elig[i] = atomic_load_explicit(&g_empty_elig[i], memory_order_relaxed);
        if (taken) taken[i] = atomic_load_explicit(&g_empty_taken[i], memory_order_relaxed);
    }
}
/* One line: per class, stage draws that took the empty set / capable stage draws, since the process started. It and
   the mask lines are bounded by the poll (every 30 s, and once per change of NVMTL_EMPTY_FILE), so they skip nvlog's
   per-format cap: a bisect writes one pair per phase, more than NVLOG_VERBATIM (run I e0: lines stopped after 8). */
static void nvmtl_empty_summary(const char *why)
{
    uint64_t e[NVMTL_EMPTY_CELLS], t[NVMTL_EMPTY_CELLS]; nvmtl_vk_empty_counts(e, t);
    char s[1024]; int k = 0; s[0] = 0;
    for (unsigned i = 0; i < NVMTL_EMPTY_CELLS && k < (int)sizeof s - 48; i++)
        if (e[i]) k += snprintf(s + k, sizeof s - (size_t)k, " %s=%llu/%llu", nvmtl_empty_cell_name(i), (unsigned long long)t[i], (unsigned long long)e[i]);
    nvlog_uncapped("empty667: %s mask 0x%02x taken/capable:%s", why, (unsigned)nvmtl_vk_empty_mask(), k ? s : " none");
}
/* Switch on: WindowServer re-reads the mask from NVMTL_EMPTY_FILE when its mtime is newer than the last read (at most
   every 250 ms, from nvmtl_vk_cmd_begin); every process with the switch on logs the summary every 30 s. */
static void nvmtl_empty_poll(void)
{
    static pthread_mutex_t lk = PTHREAD_MUTEX_INITIALIZER;
    static uint64_t next, next_sum, last_sum; static struct timespec last;
    const uint64_t now = clock_gettime_nsec_np(CLOCK_MONOTONIC_RAW);
    if (now < __atomic_load_n(&next, __ATOMIC_RELAXED) || pthread_mutex_trylock(&lk)) return;
    __atomic_store_n(&next, now + 250000000ull, __ATOMIC_RELAXED);
    if (now >= next_sum) {
        uint64_t e[NVMTL_EMPTY_CELLS], sum = 0; nvmtl_vk_empty_counts(e, NULL);
        for (unsigned i = 0; i < NVMTL_EMPTY_CELLS; i++) sum += e[i];
        if (next_sum && sum != last_sum) nvmtl_empty_summary("30 s");
        next_sum = now + 30000000000ull; last_sum = sum;
    }
    struct stat st;
    if (bs_trial_process() && stat(NVMTL_EMPTY_FILE, &st) == 0 && (st.st_mtimespec.tv_sec > last.tv_sec ||
        (st.st_mtimespec.tv_sec == last.tv_sec && st.st_mtimespec.tv_nsec > last.tv_nsec))) {
        last = st.st_mtimespec;
        char v[32] = { 0 }; FILE *f = fopen(NVMTL_EMPTY_FILE, "r");
        if (f) { size_t n = fread(v, 1, sizeof v - 1, f); fclose(f); v[n] = 0; }
        const int m = nvmtl_empty_mask_of(v);
        if (m < 0) nvlog_uncapped("empty667: %s holds no mask (\"%.16s\") - mask stays 0x%02x", NVMTL_EMPTY_FILE, v, (unsigned)nvmtl_vk_empty_mask());
        else {
            nvmtl_empty_summary("until now");
            atomic_store_explicit(&g_empty_mask, (uint32_t)m, memory_order_relaxed);
            nvlog_uncapped("empty667: class mask now 0x%02x (from %s)", (unsigned)m, NVMTL_EMPTY_FILE);
        }
    }
    pthread_mutex_unlock(&lk);
}

static void nvmtl_pt_bind_buffer(nvk_cmdbuf *, uint32_t set, uint32_t index, const nvk_buffer *);
int nvmtl_vk_bind_buffer(nvk_cmdbuf *c, uint32_t set, uint32_t index, nvk_buffer *b, size_t offset)
{
    if (index >= NVMTL_NBUF) { nvlog("bind buffer: index %u is outside [0,%d)", index, NVMTL_NBUF); return -1; }
    if (!b || !b->buf || offset >= b->size) { nvlog("bind buffer: offset %zu outside length %zu", offset, b ? b->size : 0); return -1; }
    int r = nvmtl_bind_slot(c, set, index, NVMTL_SLOT_BUF, b->buf, offset);
    if (!r) { nvmtl_bindtable *t = (nvmtl_bindtable *)c->table; nvmtl_slot *sl = &t->s[set][index]; uint64_t a = nvmtl_vk_buffer_address(b);
              if (sl->size != b->size || sl->address != a) { t->chg[set][index >> 6] |= 1ull << (index & 63); t->addr_dirty[set] = 1; t->igen[set]++; }
              sl->size = b->size; sl->address = a;
              if (c->pt_use) nvmtl_pt_bind_buffer(c, set, index, b);
              if (g_early.mode && b->map) nvmtl_vk_probe_note(c, (const uint8_t *)b->map + offset, b->size - offset); }
    return r;
}
int nvmtl_vk_trace_buffers(nvk_cmdbuf *c, char *out, size_t cap)
{
    if (!out || cap < 16) return 0;
    out[0] = 0;
    if (!c || !c->table) { snprintf(out, cap, " (no bind table)"); return 0; }
    nvmtl_bindtable *t = (nvmtl_bindtable *)c->table;
    size_t n = 0, lim = cap - 8;
    int k = 0;
    for (int set = 0; set < 2; set++)
        for (int i = 0; i < NVMTL_NBUF; i++) {
            nvmtl_slot *s = &t->s[set][i];
            if (s->kind != NVMTL_SLOT_BUF) continue;
            int w = snprintf(out + n, lim - n, " %c%d 0x%llx+%zu/%zu", set ? 'f' : 'v', i,
                             (unsigned long long)s->address, s->off, s->size);
            if (w < 0 || (size_t)w >= lim - n) { out[n] = 0; snprintf(out + n, cap - n, " +more"); return k; }
            n += (size_t)w; k++;
        }
    if (!k) snprintf(out, cap, " (none)");
    return k;
}
int nvmtl_vk_bind_texture(nvk_cmdbuf *c, uint32_t set, uint32_t index, nvk_image *img)
{
    if (index >= NVMTL_NTEX) { nvlog("bind texture: index %u is outside [0,%d)", index, NVMTL_NTEX); return -1; }
    return nvmtl_bind_slot(c, set, NVMTL_NBUF + index, NVMTL_SLOT_TEX, img->view, 0);
}
int nvmtl_vk_bind_sampler(nvk_cmdbuf *c, uint32_t set, uint32_t index, nvk_sampler *s)
{
    if (index >= NVMTL_NSAMP) { nvlog("bind sampler: index %u is outside [0,%d)", index, NVMTL_NSAMP); return -1; }
    if (!nvmtl_samp_heap_on())
        return nvmtl_bind_slot(c, set, NVMTL_NBUF + NVMTL_NTEX + index, s ? NVMTL_SLOT_SAMP : NVMTL_SLOT_NONE, s ? s->s : NULL, 0);
    /* #405 B4: the sampler's heap slot is in the table (the high word of entry 2 * 32 + index) */
    if (nvmtl_bind_slot(c, set, NVMTL_NBUF + NVMTL_NTEX + index, s ? NVMTL_SLOT_SAMP : NVMTL_SLOT_NONE, s ? s->s : NULL, 0)) return -1;
    nvmtl_bindtable *t = (nvmtl_bindtable *)c->table;
    nvmtl_slot *sl = &t->s[set][NVMTL_NBUF + NVMTL_NTEX + index];
    const size_t hs = s ? s->hslot : 0;
    if (sl->size != hs) { sl->size = hs; t->addr_dirty[set] = 1; t->igen[set]++; }
    return 0;
}

int nvmtl_vk_sample_positions_backend(void) { return nvmtl_vk_init() == 0 && g_sample_locations; }
int nvmtl_vk_sample_positions_default(uint32_t count, nvmtl_sample_pattern *out)
{
    /* Without the programmable-position backend the hardware still draws the standard pattern, which is Metal's default.
       Apps read these positions and pass them back to setSamplePositions; returning nothing left their array
       uninitialised, the pass then failed validation and drew nothing (Chess). */
    if (nvmtl_vk_sample_positions_backend() && count != 1 && !(g_sample_props.sampleLocationSampleCounts & count)) return -1;
    return nvmtl_sample_default(count, out);
}
static VkSampleLocationsInfoEXT nvmtl_sample_info(const nvmtl_sample_pattern *p, VkSampleLocationEXT vk[8])
{
    for (uint32_t i = 0; i < p->count; ++i) vk[i] = (VkSampleLocationEXT){ nvmtl_sample_raster_coordinate(p->position[i].x), nvmtl_sample_raster_coordinate(p->position[i].y) };
    return (VkSampleLocationsInfoEXT){ VK_STRUCTURE_TYPE_SAMPLE_LOCATIONS_INFO_EXT, NULL,
        (VkSampleCountFlagBits)p->count, {1,1}, p->count, vk };
}

static void nvmtl_coverage_feedback_barrier(nvk_cmdbuf *c)
{
    const VkMemoryBarrier barrier = { VK_STRUCTURE_TYPE_MEMORY_BARRIER, NULL,
        VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT, VK_ACCESS_SHADER_READ_BIT };
    pvkCmdPipelineBarrier(c->cb, VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT,
        VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT, VK_DEPENDENCY_BY_REGION_BIT | VK_DEPENDENCY_FEEDBACK_LOOP_BIT_EXT,
        1, &barrier, 0, NULL, 0, NULL);
}

/* #405 B3 (0x100): a stage whose container reads the address table by push constant gets the newest table that
   reflects its inputs (a new one only when a buffer, offset or heap slot changed, or when 0x40 left out the heap slots
   it reads) and its address at BSN_TABLE_PUSH_OFFSET, pushed only when it differs from what this Vulkan command buffer
   holds under the layout class. The stage's set then neither reads the table nor changes its dynamic offset. */
#define NVMTL_TAB_PUSH_FRAGMENT 160u
#define NVMTL_TAB_PUSH_VERTEX   168u
#define NVMTL_NULL_TEX_MASK     176u   /* #711: fragment texture-slot null mask (bsn.h BSN_NULL_TEX_MASK) */
_Static_assert(NVMTL_TAB_PUSH_FRAGMENT == BSN_TABLE_PUSH_FRAGMENT && NVMTL_TAB_PUSH_VERTEX == BSN_TABLE_PUSH_VERTEX, "bsn.h push offsets");
_Static_assert(NVMTL_NULL_TEX_MASK == BSN_NULL_TEX_MASK, "bsn.h push offsets");
_Static_assert(NVMTL_SAMPLE_POSITION_OFFSET + NVMTL_SAMPLE_POSITION_BYTES == NVMTL_TAB_PUSH_FRAGMENT,
               "the fragment table address extends the sample-position range, so the two fragment pushes share one range");
static int nvmtl_tab_push_stage(nvk_cmdbuf *c, const nvk_pipeline *p, uint32_t k)
{
    const nvmtl_bindtable *t = (const nvmtl_bindtable *)c->table;
    uint64_t va = t && t->tab_igen[k] == t->igen[k] && (t->tab_heap[k] || p->heapr[k] == 1) ? t->tab_addr[k] : 0;
    if (!va) {
        VkDescriptorBufferInfo tb;
        if (nvmtl_address_snapshot(c, k, &tb)) return -1;
        va = nvmtl_vk_buffer_address(&((nvmtl_address_page *)c->address_pages)->buffer);
        if (!va) return -1;
        va += tb.offset;
    }
    if (c->tp_cb != c->cb || c->tp_compat != p->lcompat) { c->tp_cb = c->cb; c->tp_compat = p->lcompat; c->tp_pushed[0] = c->tp_pushed[1] = 0; }
    if (c->tp_pushed[k] == va) return 0;
    pvkCmdPushConstants(c->cb, (VkPipelineLayout)p->layout, k ? VK_SHADER_STAGE_FRAGMENT_BIT : VK_SHADER_STAGE_VERTEX_BIT,
                        k ? NVMTL_TAB_PUSH_FRAGMENT : NVMTL_TAB_PUSH_VERTEX, sizeof va, &va);
    c->tp_pushed[k] = va; c->push_calls++; c->push_bytes += sizeof va;
    nvmtl_vk_op_note(NVMTL_OC_TAB_PUSH);
    return 0;
}

/* Only armed Metal encoders collect use information. The live descriptor slot is checked against the
   recorded view so that a bind by another path cannot inherit a stale IOSurface identity. */
typedef struct {
    void *view, *image, *memory;
    uint64_t key;
    uint8_t source, independent;
} nvmtl_pt_binding;
typedef struct {
    void *image, *memory;
    uint64_t seen, self[2], other, unknown, barrier, sampler[2], argument;
    uint64_t a32_available, a32_selected, a32_cold, a32_unsupported;
    uint64_t self_slots[2][2], fragmap[4];
    uint64_t owned_buffer, unproven_buffer, address_table, owned_table[2], opaque, unproven_texture;
    uint32_t hashes[15], fragment;
    uint8_t nhashes, overflow;
} nvmtl_pt_draw_map;
enum {
    PT_DRAW_VERTEX = 2, PT_DRAW_FRAGMENT = 4, PT_DRAW_OTHER = 8,
    PT_DRAW_UNKNOWN = 16, PT_DRAW_VERTEX_SAMP = 32, PT_DRAW_FRAGMENT_SAMP = 64, PT_DRAW_ARGUMENT = 128,
    PT_DRAW_OWNED_BUFFER = 256, PT_DRAW_UNPROVEN_BUFFER = 512, PT_DRAW_TABLE = 1024,
    PT_DRAW_OPAQUE = 2048, PT_DRAW_UNPROVEN_TEXTURE = 4096,
    PT_DRAW_OWNED_VTABLE = 8192, PT_DRAW_OWNED_FTABLE = 16384
};
static int g_pt_left;
struct nvmtl_pt_use {
    nvmtl_pt_binding binding[2][NVMTL_NTEX];
    struct { void *buffer, *memory; } owned_buffer[2][NVMTL_NBUF];
    uint64_t key[128];
    uint32_t encoder, encoders[128];
    uint8_t same[128], later[128], unknown[128], feedback_armed[128];
    nvmtl_pt_draw_map draw_map[128];
    uint32_t feedback_barriers[128];  /* automatic bind-set barriers issued */
};
/* The handle check at the draw prevents a different binder from reusing old provenance. */
static void nvmtl_pt_bind_buffer(nvk_cmdbuf *c, uint32_t set, uint32_t index, const nvk_buffer *b)
{
    if (set > 1) return;
    c->pt_use->owned_buffer[set][index].buffer = b->buf;
    // The internal pool owns the heap allocation backing its placed slices.
    c->pt_use->owned_buffer[set][index].memory =
        b->alloc && !b->imported && !b->sparse && (!b->placed || b->pool) ? b->mem : NULL;
}
static int nvmtl_pt_buffer_disjoint(const struct nvmtl_pt_use *u, const nvmtl_pt_draw_map *map,
                                    unsigned set, unsigned slot, const nvmtl_slot *actual)
{
    return actual->kind == NVMTL_SLOT_BUF && u->owned_buffer[set][slot].buffer == actual->h &&
           u->owned_buffer[set][slot].memory && u->owned_buffer[set][slot].memory != map->memory;
}
static uint32_t nvmtl_vk_pt_begin_encoder(nvk_cmdbuf *c)
{
    extern int nvmtl_pt_armed(void);
    if (!c->pt_use && nvmtl_pt_armed()) c->pt_use = calloc(1, sizeof *c->pt_use);
    return c->pt_use ? ++c->pt_use->encoder : UINT32_MAX;
}
static void nvmtl_vk_pt_bind(nvk_cmdbuf *c, uint32_t set, uint32_t index, void *view,
                            uint32_t surface, uint32_t plane, uint8_t source, const nvk_image *image,
                            uint8_t independent)
{
    if (c->pt_use && set < 2 && index < NVMTL_NTEX)
        c->pt_use->binding[set][index] = (nvmtl_pt_binding){
            view, image ? image->img : NULL, image ? image->mem : NULL,
            surface ? ((uint64_t)surface << 32) | plane : 0, source, independent};
}
/* A successful bind normally precedes one emitted draw, whose ordinal is the current draw count.
   Mark repeated binds at that ordinal unknown, and mask trailing binds without draws at retirement. */
static void nvmtl_pt_record_draw(nvmtl_pt_draw_map *map, unsigned index, unsigned draw, int barrier, unsigned bound)
{
    if (index >= 64) { map->overflow = 1; return; }
    const uint64_t bit = UINT64_C(1) << index;
    if (draw & PT_DRAW_VERTEX) map->self[0] |= bit;
    if (draw & PT_DRAW_FRAGMENT) map->self[1] |= bit;
    if (draw & PT_DRAW_OTHER) map->other |= bit;
    if ((map->seen & bit) || (draw & PT_DRAW_UNKNOWN)) map->unknown |= bit;
    map->seen |= bit;
    if (draw & PT_DRAW_VERTEX_SAMP) map->sampler[0] |= bit;
    if (draw & PT_DRAW_FRAGMENT_SAMP) map->sampler[1] |= bit;
    if (draw & PT_DRAW_ARGUMENT) map->argument |= bit;
    if (draw & PT_DRAW_OWNED_BUFFER) map->owned_buffer |= bit;
    if (draw & PT_DRAW_UNPROVEN_BUFFER) map->unproven_buffer |= bit;
    if (draw & PT_DRAW_TABLE) map->address_table |= bit;
    if (draw & PT_DRAW_OWNED_VTABLE) map->owned_table[0] |= bit;
    if (draw & PT_DRAW_OWNED_FTABLE) map->owned_table[1] |= bit;
    if (draw & PT_DRAW_OPAQUE) map->opaque |= bit;
    if (draw & PT_DRAW_UNPROVEN_TEXTURE) map->unproven_texture |= bit;
    if (barrier) map->barrier |= bit;
    if (bound == NVMTL_BOUND_READY || bound == NVMTL_BOUND_SELECTED) map->a32_available |= bit;
    if (bound == NVMTL_BOUND_SELECTED) map->a32_selected |= bit;
    if (bound == NVMTL_BOUND_COLD) map->a32_cold |= bit;
    if (bound == NVMTL_BOUND_UNSUPPORTED) map->a32_unsupported |= bit;
    if (!map->fragment) return;
    unsigned code = 0;
    while (code < map->nhashes && map->hashes[code] != map->fragment) code++;
    if (code == 15) { map->overflow = 1; return; }
    if (code == map->nhashes) map->hashes[map->nhashes++] = map->fragment;
    const unsigned shift = 4 * (index % 16);
    map->fragmap[index / 16] = (map->fragmap[index / 16] & ~(UINT64_C(15) << shift)) | ((uint64_t)(code + 1) << shift);
}
static void nvmtl_pt_draw_uses(nvk_cmdbuf *c, const nvk_pipeline *p, uint8_t bound_state)
{
    struct nvmtl_pt_use *u = c->pt_use;
    if (!u || !c->in_rp) return;
    const nvmtl_bindtable *table = c->table;
    const unsigned n = c->pt_n + (c->pt_open != 0);
    nvmtl_pt_draw_map *map = c->pt_open ? &u->draw_map[c->pt_n] : NULL;
    if (map && !map->image) map = NULL;
    unsigned draw = 0, tables = 0;
    int opaque = !p->gmask_ok || p->heapr[0] != 1 || p->heapr[1] != 1 || p->stex_hi[0] || p->stex_hi[1];
    if (table && p->gmask_ok) for (unsigned set = 0; set < 2; set++) {
        for (unsigned word = 0; word < 4; word++) {
            uint64_t mask = p->gmask[set][word];
            while (mask) {
                const unsigned slot = word * 64 + __builtin_ctzll(mask);
                mask &= mask - 1;
                if (slot < NVMTL_NBUF || slot >= NVMTL_NBUF + NVMTL_NTEX) {
                    if (map && slot >= NVMTL_NBUF + NVMTL_NTEX && slot < NVMTL_ADDRESS_BINDING)
                        draw |= set ? PT_DRAW_FRAGMENT_SAMP : PT_DRAW_VERTEX_SAMP;
                    else if (map && slot == NVMTL_ADDRESS_BINDING)
                        tables |= 1u << set;
                    else if (map && table->s[set][slot].h) {
                        const nvmtl_slot *actual = &table->s[set][slot];
                        // A dedicated descriptor allocation does not alias the target. This proves
                        // its storage only, not what a shader could reach through a stored address.
                        if (slot < NVMTL_NBUF && nvmtl_pt_buffer_disjoint(u, map, set, slot, actual))
                            draw |= PT_DRAW_OWNED_BUFFER;
                        else draw |= PT_DRAW_UNPROVEN_BUFFER;
                        draw |= PT_DRAW_UNKNOWN;
                    }
                    continue;
                }
                const unsigned i = slot - NVMTL_NBUF;
                const nvmtl_slot *actual = &table->s[set][slot];
                if (!actual->h) continue;
                if (actual->kind != NVMTL_SLOT_TEX) { if (map) draw |= PT_DRAW_UNKNOWN | PT_DRAW_UNPROVEN_TEXTURE; continue; }
                const nvmtl_pt_binding *bind = &u->binding[set][i];
                if (bind->view != actual->h) { if (map) draw |= PT_DRAW_UNPROVEN_TEXTURE; opaque = 1; continue; }
                if (map) {
                    const uint64_t key = u->key[c->pt_n];
                    if (bind->image == map->image || (bind->key && bind->key == key)) {
                        draw |= set ? PT_DRAW_FRAGMENT : PT_DRAW_VERTEX;
                        if (bind->source & 4) draw |= PT_DRAW_ARGUMENT;
                        map->self_slots[set][i / 64] |= UINT64_C(1) << (i % 64);
                    } else if (bind->independent && bind->memory != map->memory &&
                               (!bind->key || (bind->key >> 32) != (key >> 32))) {
                        draw |= PT_DRAW_OTHER;
                    } else draw |= PT_DRAW_UNKNOWN | PT_DRAW_UNPROVEN_TEXTURE;
                }
                if (!bind->key) continue;
                for (unsigned j = 0; j < n; j++) if (u->key[j] == bind->key) {
                    uint8_t *use = u->encoders[j] == u->encoder ? &u->same[j] : &u->later[j];
                    *use |= bind->source;
                }
            }
        }
    }
    if (map) {
        tables |= !!p->tpush[0] | ((!!p->tpush[1]) << 1);
        if (tables) draw |= PT_DRAW_UNKNOWN | PT_DRAW_TABLE;
        if (table) for (unsigned set = 0; set < 2; set++) if (tables & (1u << set)) {
            unsigned slot = 0;
            // The address table contains this stage's bound buffer addresses or the dummy.
            // This does not prove that addresses loaded out of buffer contents are disjoint.
            for (; slot < NVMTL_NBUF; slot++) {
                const nvmtl_slot *actual = &table->s[set][slot];
                if (actual->kind == NVMTL_SLOT_BUF && !nvmtl_pt_buffer_disjoint(u, map, set, slot, actual)) break;
            }
            if (slot == NVMTL_NBUF) draw |= set ? PT_DRAW_OWNED_FTABLE : PT_DRAW_OWNED_VTABLE;
            else draw |= PT_DRAW_UNPROVEN_BUFFER;
        }
        if (opaque || !table || p->tbany || p->tess) draw |= PT_DRAW_UNKNOWN | PT_DRAW_OPAQUE;
        nvmtl_pt_record_draw(map, c->pt_draws[c->pt_n], draw, nvmtl_feedback_slots_any(c->coverage_feedback), bound_state);
    }
    if (opaque) for (unsigned j = 0; j < n; j++) if (u->key[j])
        u->unknown[j] |= u->encoders[j] == u->encoder ? 1u : 2u;
}
int nvmtl_vk_bound_slot_ready(const nvk_cmdbuf *c, unsigned index, void *buffer, size_t offset, unsigned end)
{
    const nvmtl_bindtable *table = c->table;
    if (!table) return 0;
    const VkDeviceSize align = g_lim.minStorageBufferOffsetAlignment > NVMTL_SSBO_ALIGN ?
                               g_lim.minStorageBufferOffsetAlignment : NVMTL_SSBO_ALIGN;
    const nvmtl_slot *slot = &table->s[NVMTL_SET_FRAGMENT][index];
    return slot->kind == NVMTL_SLOT_BUF && slot->h && slot->h == buffer && slot->h != g_dummyBuf.buf &&
           slot->off == offset && slot->off < slot->size && slot->off % align == 0 &&
           end <= slot->size - slot->off && slot->size - slot->off <= g_lim.maxStorageBufferRange;
}

void nvmtl_vk_cmd_bind_set(nvk_cmdbuf *c, nvk_pipeline *p)
{
    nvmtl_vk_cmd_bind_set_variant(c, p, p->bound_constant_variant);
}
static void nvmtl_vk_cmd_bind_set_variant(nvk_cmdbuf *c, nvk_pipeline *p, uint8_t bound_state)
{
    // Only while a fragment slot samples an attachment of this pass (nvmtl_feedback_slot_bind).
    if (c->coverage_pass && nvmtl_feedback_slots_any(c->coverage_feedback)) {
        nvmtl_coverage_feedback_barrier(c);
        c->feedback_barriers++;
        if (c->pt_open && c->pt_use && c->pt_use->feedback_armed[c->pt_n])
            c->pt_use->feedback_barriers[c->pt_n]++;
    }
    // #711: the fragment null mask, pushed once per command buffer and again only when a nil bind changes it.
    if (c->null_cb != c->cb) { c->null_cb = c->cb; c->null_pushed = 0xffffffffu; }
    if (nvmtl_null_mask_push(c->null_pushed, c->null_tex)) {
        pvkCmdPushConstants(c->cb, (VkPipelineLayout)p->layout, VK_SHADER_STAGE_FRAGMENT_BIT,
                            NVMTL_NULL_TEX_MASK, 4, &c->null_tex);
        c->null_pushed = c->null_tex; c->push_calls++; c->push_bytes += 4;
    }
    const int lean = nvmtl_lean();
    if (lean) for (int k = 0; k < 2; k++) c->tab_noheap[k] = p->heapr[k] == 1;   /* known (bit 0) and no heap read (bit 1) */
    VkDescriptorSet s[3] = { nvmtl_snapshot_set_c(c, 0, p), nvmtl_snapshot_set_c(c, 1, p), g_heapSet };
    c->tab_noheap[0] = c->tab_noheap[1] = 0;
    if (!s[0] || !s[1]) { c->nobind = 1; return; }
    if (p->tpush[0] | p->tpush[1]) {
        if (lean) for (int k = 0; k < 2; k++) c->tab_noheap[k] = p->heapr[k] == 1;
        const int bad = (p->tpush[0] && nvmtl_tab_push_stage(c, p, 0)) || (p->tpush[1] && nvmtl_tab_push_stage(c, p, 1));
        c->tab_noheap[0] = c->tab_noheap[1] = 0;
        if (bad) { c->skipped++; c->nobind = 1; return; }
    }
    c->nobind = 0;
    if (c->pt_use) nvmtl_pt_draw_uses(c, p, bound_state);
    if (g_sample_locations && c->sample_pattern.count)
        pvkCmdPushConstants(c->cb, (VkPipelineLayout)p->layout, VK_SHADER_STAGE_FRAGMENT_BIT, NVMTL_SAMPLE_POSITION_OFFSET,
                           NVMTL_SAMPLE_POSITION_BYTES, c->sample_pattern.position);
    const uint32_t nset = g_heapSet ? 3 : 2, ndyn = nvmtl_table_ubo() ? 2 : 0;
    /* #405 B1 (0x40): the sets and offsets bound last in this Vulkan command buffer under a layout of the same class
       (same set layouts and push-constant ranges, so binding the pipeline disturbed nothing) stay bound */
    if (lean && p->lcompat && c->bound_cb == c->cb && c->bound_compat == p->lcompat && c->bound_n == nset &&
        c->bound_set[0] == (void *)s[0] && c->bound_set[1] == (void *)s[1] && c->bound_set[2] == (void *)s[2] &&
        (!ndyn || (c->bound_dyn[0] == c->addr_dyn[0] && c->bound_dyn[1] == c->addr_dyn[1]))) { c->bind_skips++; return; }
    pvkCmdBindDescriptorSets(c->cb, VK_PIPELINE_BIND_POINT_GRAPHICS, (VkPipelineLayout)p->layout, 0, nset, s, ndyn, c->addr_dyn);
    c->bind_calls++; nvmtl_vk_op_note(NVMTL_OC_BIND);
    if (lean) {
        c->bound_cb = c->cb; c->bound_compat = p->lcompat; c->bound_n = nset;
        for (int k = 0; k < 3; k++) c->bound_set[k] = (void *)s[k];
        c->bound_dyn[0] = c->addr_dyn[0]; c->bound_dyn[1] = c->addr_dyn[1];
    }
}

#define NVMTL_DEPTH_USAGE (VK_IMAGE_USAGE_DEPTH_STENCIL_ATTACHMENT_BIT | VK_IMAGE_USAGE_SAMPLED_BIT | \
                           VK_IMAGE_USAGE_TRANSFER_SRC_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT)
static VkImageUsageFlags nvmtl_depth_usage(int sampled)
{ return sampled ? NVMTL_DEPTH_USAGE : (NVMTL_DEPTH_USAGE & ~(VkImageUsageFlags)VK_IMAGE_USAGE_SAMPLED_BIT); }
int nvmtl_vk_depth_create(uint32_t w, uint32_t h, nvk_image *out)
{
    return nvmtl_vk_depth_create_ex(w, h, VK_FORMAT_D32_SFLOAT, VK_IMAGE_ASPECT_DEPTH_BIT, out);
}
int nvmtl_vk_depth_create_ex(uint32_t w, uint32_t h, uint32_t vkfmt, uint32_t aspect, nvk_image *out)
{ return nvmtl_vk_depth_create_ms(w, h, vkfmt, aspect, 1, out); }
int nvmtl_vk_depth_create_ms(uint32_t w, uint32_t h, uint32_t vkfmt, uint32_t aspect, uint32_t samples, nvk_image *out)
{ return nvmtl_vk_depth_create_full(w, h, vkfmt, aspect, samples, samples > 1 ? 4u : 2u, 1u, 1u, out); }
static int nvmtl_vk_depth_create_full_lifetime_body(uint32_t w, uint32_t h, uint32_t vkfmt, uint32_t aspect, uint32_t samples, uint32_t mtl_type,
                               uint32_t layers, uint32_t mips, nvk_image *out);
int nvmtl_vk_depth_create_full(uint32_t w, uint32_t h, uint32_t vkfmt, uint32_t aspect, uint32_t samples, uint32_t mtl_type,
                               uint32_t layers, uint32_t mips, nvk_image *out)
{ return nvmtl_vk_depth_create_usage(w, h, vkfmt, aspect, samples, mtl_type, layers, mips, 1, out); }
/* #124: sampled = a shader may read it (Metal ShaderRead or Unknown). Only such an image gets SAMPLED usage; ANV
   (Mesa 9006) gives a sampled depth image no HiZ on Xe2 without CCS, so the others keep HiZ. */
int nvmtl_vk_depth_create_usage(uint32_t w, uint32_t h, uint32_t vkfmt, uint32_t aspect, uint32_t samples, uint32_t mtl_type,
                                uint32_t layers, uint32_t mips, int sampled, nvk_image *out)
{
    nvk_image pending = {0};
    pending.ds_sampled = sampled != 0;
    int result = nvmtl_vk_depth_create_full_lifetime_body(w, h, vkfmt, aspect, samples, mtl_type, layers, mips, &pending);
    if (result) { nvmtl_failed_image(&pending); memset(out, 0, sizeof *out); }
    else { nvmtl_commit_image(&pending); *out = pending; }
    return result;
}
static int nvmtl_vk_depth_create_full_lifetime_body(uint32_t w, uint32_t h, uint32_t vkfmt, uint32_t aspect, uint32_t samples, uint32_t mtl_type,
                               uint32_t layers, uint32_t mips, nvk_image *out)
{
    if (nvmtl_vk_init()) return -1;
    if (!layers) layers = 1;
    if (!mips) mips = 1;
    if (mtl_type == 5 && layers != 6) layers = 6;
    const int cube = mtl_type == 5 || mtl_type == 6;
    const uint32_t sampled = out->ds_sampled;
    memset(out, 0, sizeof *out); out->w = w; out->h = h; out->fmt = vkfmt; out->bpp = 4; out->samples = samples > 1 ? samples : 1;
    out->mtl_type = mtl_type == 3 || cube || mtl_type == 8 ? mtl_type : (samples > 1 ? 4 : 2); out->layers = layers; out->mips = mips;
    out->ds_sampled = sampled;
    VkImageCreateInfo ici = { VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO, NULL, cube ? VK_IMAGE_CREATE_CUBE_COMPATIBLE_BIT : 0, VK_IMAGE_TYPE_2D,
        (VkFormat)vkfmt, { w, h, 1 }, mips, layers, (VkSampleCountFlagBits)out->samples, VK_IMAGE_TILING_OPTIMAL,
        nvmtl_depth_usage(sampled), VK_SHARING_MODE_EXCLUSIVE, 0, NULL, VK_IMAGE_LAYOUT_UNDEFINED };
    VKCK(nvmtl_opaque_CreateImage(g_dev, &ici, NULL, &out->img), "vkCreateImage(depth)");
    out->usage = (uint32_t)ici.usage;
    VkMemoryRequirements mr; pvkGetImageMemoryRequirements(g_dev, out->img, &mr);
    { const VkResult r = nvmtl_alloc_opaque_image_mem(&mr, &out->mem, &out->sysmem, "depth", NULL);
      kmem_class(NVMTL_KC_DEPTH, mr.size);   /* #970 */
      VKCK(r, "vkAllocateMemory(depth)"); }
    out->alloc = mr.size;
    VKCK(pvkBindImageMemory(g_dev, out->img, out->mem, 0), "vkBindImageMemory(depth)");
    VkImageViewType vt = out->mtl_type == 3 || out->mtl_type == 8 ? VK_IMAGE_VIEW_TYPE_2D_ARRAY : out->mtl_type == 5 ? VK_IMAGE_VIEW_TYPE_CUBE
                       : out->mtl_type == 6 ? VK_IMAGE_VIEW_TYPE_CUBE_ARRAY : VK_IMAGE_VIEW_TYPE_2D;
    VkImageViewCreateInfo vci = { VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO, NULL, 0, out->img, vt,
        (VkFormat)vkfmt, { 0 }, { (VkImageAspectFlags)aspect, 0, mips, 0, layers } };
    VKCK(nvmtl_opaque_CreateImageView(g_dev, &vci, NULL, &out->view), "vkCreateImageView(depth)");
    return 0;
}

void nvmtl_vk_cmd_set_depth(nvk_cmdbuf *c, int test, int write, int compare)
{
    pvkCmdSetDepthTestEnable(c->cb, test ? VK_TRUE : VK_FALSE);
    pvkCmdSetDepthWriteEnable(c->cb, write ? VK_TRUE : VK_FALSE);
    pvkCmdSetDepthCompareOp(c->cb, (VkCompareOp)compare);
}

int nvmtl_vk_pipeline_create_depth(const void *vs, size_t vn, const void *fs, size_t fn, int bgra, int hasDepth, nvk_pipeline *out)
{
    return nvmtl_vk_pipeline_create_ex(vs, vn, fs, fn, bgra ? VK_FORMAT_B8G8R8A8_UNORM : VK_FORMAT_R8G8B8A8_UNORM, hasDepth, out);
}
int nvmtl_vk_pipeline_create_ex(const void *vs, size_t vn, const void *fs, size_t fn, uint32_t vkfmt, int hasDepth, nvk_pipeline *out)
{
    return nvmtl_vk_pipeline_create_ex2(vs, vn, fs, fn, vkfmt, hasDepth ? VK_FORMAT_D32_SFLOAT : 0, out);
}
static int nvmtl_align_guard_on(void) {
    static int on = -1;
    if (on < 0) { const char *e = getenv("NVMTL_NO_ALIGN_GUARD"); on = !(e && e[0] == '1');
        nvlog("align guard: %s (NVMTL_NO_ALIGN_GUARD=%s, translator %s)", on ? "ON - a misaligned binding runs the SAFE module, as Apple runs it" : "OFF",
              e ? e : "unset", xlate_lower_ex ? "reports promises" : "has NO nvmtl_lower_buffer_addresses_ex - guard inert"); }
    return on;
}
static _Atomic unsigned long long g_ag_render_safe, g_ag_untraceable, g_ag_guarded, g_ag_switched;
#include "nvmtl_addr_post.h"
static NSData *nvmtl_address_shader_g(const void *data, size_t len, uint32_t flags, uint32_t *info) {
    static NSMutableDictionary *cache; static pthread_mutex_t lk = PTHREAD_MUTEX_INITIALIZER;
    const uint64_t t0 = clock_gettime_nsec_np(CLOCK_UPTIME_RAW); const uint64_t c0 = NVMTL_CPU_NS();
    NSMutableData *key = [NSMutableData dataWithBytes:&flags length:sizeof flags];
    [key appendBytes:data length:len];
    pthread_mutex_lock(&lk);
    NSArray *hit = cache[key];
    pthread_mutex_unlock(&lk);
    if (hit) {
        if (info) memcpy(info, [hit[1] bytes], 4 * sizeof *info);
        bs_trace_compile(NVMTL_CL_ADDR, 1, clock_gettime_nsec_np(CLOCK_UPTIME_RAW) - t0, NULL, c0);
        return hit[0] == (id)[NSNull null] ? nil : hit[0];
    }
    // Disk cache (kind al2): the lowered module and its 16 info bytes, keyed by everything the lowering reads.
    uint32_t got[4] = {0}; int src = 0; uint8_t k8[8];
    NSString *path = (nvmtl_xlate_ready() && xlate_lower && xlate_free)
        ? nvmtl_lowered_path(data, len, flags | (nvmtl_table_ubo() ? 0x100u : 0) | (xlate_lower_ex ? 0x200u : 0) | (nvmtl_align_guard_on() ? 0x400u : 0))
        : nil;
    NSData *d = nvmtl_lowered_get(path, got, &src);
    if (!d) {
        d = nvmtl_address_shader_g_uncached(data, len, flags, got);
        if (d && path) nvmtl_lowered_put(path, d, got);
    }
    bs_trace_compile(NVMTL_CL_ADDR, src, clock_gettime_nsec_np(CLOCK_UPTIME_RAW) - t0, nvmtl_key8(path, k8), c0);
    if (info) memcpy(info, got, sizeof got);
    pthread_mutex_lock(&lk);
    if (!cache || cache.count >= 4096) cache = [NSMutableDictionary new];
    cache[key] = @[d ?: (id)[NSNull null], [NSData dataWithBytes:got length:sizeof got]];
    pthread_mutex_unlock(&lk);
    return d;
}
static NSData *nvmtl_address_shader(const void *data, size_t len) {
    uint32_t info[4];
    NSData *d = nvmtl_address_shader_g(data, len, 0, info);
    if (d && (info[0] || info[2])) {
        const unsigned long long k = atomic_fetch_add(&g_ag_render_safe, 1) + 1;
        if (!(k & (k - 1))) nvlog("align guard: %llu render module(s) built SAFE - %u access(es) rested on a promised %u-byte alignment (bindings %#x%s)",
                                  k, info[3], info[1], info[0], info[2] ? ", untraceable" : "");
        d = nvmtl_address_shader_g(data, len, 1, NULL);
    }
    return d;
}
int nvmtl_vk_pipeline_create_ex2(const void *vs, size_t vn, const void *fs, size_t fn, uint32_t vkfmt, uint32_t depthfmt, nvk_pipeline *out)
{
    return nvmtl_vk_pipeline_create_blend(vs, vn, fs, fn, vkfmt, depthfmt, NULL, out);
}
static void nvmtl_spv_input_kinds(const void *spv, size_t n, uint8_t kind[32])
{
    const uint32_t *w = (const uint32_t *)spv; size_t nw = n / 4; memset(kind, 0, 32);
    if (nw < 5 || w[0] != 0x07230203u) return;
    uint32_t bound = w[3]; if (!bound || bound > (1u << 22)) return;
    uint8_t *tk = calloc(bound, 1), *loc = calloc(bound, 1);
    if (tk && loc) for (size_t i = 5; i < nw; ) {
        uint32_t len = w[i] >> 16, op = w[i] & 0xffffu; if (!len || i + len > nw) break;
        const uint32_t *a = w + i + 1;
        if (op == 71 && len >= 4 && a[0] < bound && a[1] == 30 && a[2] < 32) loc[a[0]] = (uint8_t)(a[2] + 1);
        else if (op == 22 && len >= 3 && a[0] < bound) tk[a[0]] = 1;
        else if (op == 21 && len >= 4 && a[0] < bound) tk[a[0]] = a[2] ? 2 : 3;
        else if (op == 23 && len >= 4 && a[0] < bound && a[1] < bound) tk[a[0]] = tk[a[1]];
        else if (op == 32 && len >= 4 && a[0] < bound && a[2] < bound) tk[a[0]] = tk[a[2]];
        else if (op == 59 && len >= 4 && a[0] < bound && a[1] < bound && a[2] == 1 && loc[a[1]]) kind[loc[a[1]] - 1] = tk[a[0]] ? tk[a[0]] : 1;
        i += len;
    }
    free(tk); free(loc);
}
static int nvmtl_vk_format_is_vertex(VkFormat f)
{
    static void (*fp)(VkPhysicalDevice, VkFormat, VkFormatProperties *); static int tried;
    if (!tried) { tried = 1; fp = (void (*)(VkPhysicalDevice, VkFormat, VkFormatProperties *))pvkGetInstanceProcAddr(g_inst, "vkGetPhysicalDeviceFormatProperties");
                  if (!fp) nvlog("G16 vk: vkGetPhysicalDeviceFormatProperties is missing — vertex formats are taken on trust"); }
    if (!fp) return 1;
    VkFormatProperties p; memset(&p, 0, sizeof p); fp(g_pdev, f, &p);
    return (p.bufferFeatures & VK_FORMAT_FEATURE_VERTEX_BUFFER_BIT) != 0;
}
_Static_assert(VK_FORMAT_R8G8_UINT - 2 == VK_FORMAT_R8G8_USCALED && VK_FORMAT_R8G8_SINT - 2 == VK_FORMAT_R8G8_SSCALED, "INT-2 = SCALED (8-bit)");
_Static_assert(VK_FORMAT_R8_UINT - 2 == VK_FORMAT_R8_USCALED && VK_FORMAT_R8G8B8A8_SINT - 2 == VK_FORMAT_R8G8B8A8_SSCALED, "INT-2 = SCALED (8-bit)");
_Static_assert(VK_FORMAT_R16_UINT - 2 == VK_FORMAT_R16_USCALED && VK_FORMAT_R16G16B16A16_SINT - 2 == VK_FORMAT_R16G16B16A16_SSCALED, "INT-2 = SCALED (16-bit)");
_Static_assert(VK_FORMAT_R8G8B8_UNORM + 14 == VK_FORMAT_R8G8B8A8_UNORM && VK_FORMAT_R8G8B8_SINT + 14 == VK_FORMAT_R8G8B8A8_SINT, "RGB8+14 = RGBA8");
_Static_assert(VK_FORMAT_R16G16B16_UNORM + 7 == VK_FORMAT_R16G16B16A16_UNORM && VK_FORMAT_R16G16B16_SFLOAT + 7 == VK_FORMAT_R16G16B16A16_SFLOAT, "RGB16+7 = RGBA16");
static VkFormat nvmtl_vertex_vkformat(uint32_t mtl, int kind)
{
    static const struct { uint8_t mtl, isint; VkFormat vk; } T[] = {
        { 1, 1, VK_FORMAT_R8G8_UINT }, { 2, 1, VK_FORMAT_R8G8B8_UINT }, { 3, 1, VK_FORMAT_R8G8B8A8_UINT },
        { 4, 1, VK_FORMAT_R8G8_SINT }, { 5, 1, VK_FORMAT_R8G8B8_SINT }, { 6, 1, VK_FORMAT_R8G8B8A8_SINT },
        { 7, 0, VK_FORMAT_R8G8_UNORM }, { 8, 0, VK_FORMAT_R8G8B8_UNORM }, { 9, 0, VK_FORMAT_R8G8B8A8_UNORM },
        { 10, 0, VK_FORMAT_R8G8_SNORM }, { 11, 0, VK_FORMAT_R8G8B8_SNORM }, { 12, 0, VK_FORMAT_R8G8B8A8_SNORM },
        { 13, 1, VK_FORMAT_R16G16_UINT }, { 14, 1, VK_FORMAT_R16G16B16_UINT }, { 15, 1, VK_FORMAT_R16G16B16A16_UINT },
        { 16, 1, VK_FORMAT_R16G16_SINT }, { 17, 1, VK_FORMAT_R16G16B16_SINT }, { 18, 1, VK_FORMAT_R16G16B16A16_SINT },
        { 19, 0, VK_FORMAT_R16G16_UNORM }, { 20, 0, VK_FORMAT_R16G16B16_UNORM }, { 21, 0, VK_FORMAT_R16G16B16A16_UNORM },
        { 22, 0, VK_FORMAT_R16G16_SNORM }, { 23, 0, VK_FORMAT_R16G16B16_SNORM }, { 24, 0, VK_FORMAT_R16G16B16A16_SNORM },
        { 25, 0, VK_FORMAT_R16G16_SFLOAT }, { 26, 0, VK_FORMAT_R16G16B16_SFLOAT }, { 27, 0, VK_FORMAT_R16G16B16A16_SFLOAT },
        { 28, 0, VK_FORMAT_R32_SFLOAT }, { 29, 0, VK_FORMAT_R32G32_SFLOAT }, { 30, 0, VK_FORMAT_R32G32B32_SFLOAT }, { 31, 0, VK_FORMAT_R32G32B32A32_SFLOAT },
        { 32, 2, VK_FORMAT_R32_SINT }, { 33, 2, VK_FORMAT_R32G32_SINT }, { 34, 2, VK_FORMAT_R32G32B32_SINT }, { 35, 2, VK_FORMAT_R32G32B32A32_SINT },
        { 36, 2, VK_FORMAT_R32_UINT }, { 37, 2, VK_FORMAT_R32G32_UINT }, { 38, 2, VK_FORMAT_R32G32B32_UINT }, { 39, 2, VK_FORMAT_R32G32B32A32_UINT },
        { 40, 0, VK_FORMAT_A2B10G10R10_SNORM_PACK32 }, { 41, 0, VK_FORMAT_A2B10G10R10_UNORM_PACK32 }, { 42, 0, VK_FORMAT_B8G8R8A8_UNORM },
        { 45, 1, VK_FORMAT_R8_UINT }, { 46, 1, VK_FORMAT_R8_SINT }, { 47, 0, VK_FORMAT_R8_UNORM }, { 48, 0, VK_FORMAT_R8_SNORM },
        { 49, 1, VK_FORMAT_R16_UINT }, { 50, 1, VK_FORMAT_R16_SINT }, { 51, 0, VK_FORMAT_R16_UNORM }, { 52, 0, VK_FORMAT_R16_SNORM },
        { 53, 0, VK_FORMAT_R16_SFLOAT }, { 54, 0, VK_FORMAT_B10G11R11_UFLOAT_PACK32 }, { 55, 0, VK_FORMAT_E5B9G9R9_UFLOAT_PACK32 } };
    VkFormat v = VK_FORMAT_UNDEFINED; int isint = 0;
    for (size_t i = 0; i < sizeof T / sizeof T[0]; i++) if (T[i].mtl == mtl) { v = T[i].vk; isint = T[i].isint; break; }
    if (v == VK_FORMAT_UNDEFINED) return v;
    if (isint == 1 && kind == 1) v = (VkFormat)(v - 2);
    else if (isint == 2 && kind == 1) { static int said; if (said++ < 4) nvlog("G16 vertex format %u: a 32-bit integer read as float has no Vulkan format — bound as integer, values will be WRONG", mtl); }
    if (!nvmtl_vk_format_is_vertex(v)) {
        VkFormat wide = (v >= VK_FORMAT_R8G8B8_UNORM && v <= VK_FORMAT_R8G8B8_SINT) ? (VkFormat)(v + 14)
                      : (v >= VK_FORMAT_R16G16B16_UNORM && v <= VK_FORMAT_R16G16B16_SFLOAT) ? (VkFormat)(v + 7) : VK_FORMAT_UNDEFINED;
        if (wide != VK_FORMAT_UNDEFINED && nvmtl_vk_format_is_vertex(wide)) return wide;
        nvlog("G16 vertex format %u -> VkFormat %d is not a vertex-buffer format on this device", mtl, (int)v); return VK_FORMAT_UNDEFINED;
    }
    return v;
}
static int nvmtl_vertex_input_build(const nvk_vertex_input *vin, const void *vs, size_t vn, const uint8_t *kinds, VkVertexInputBindingDescription *vib, uint32_t *nvib,
                                    VkVertexInputAttributeDescription *via, uint32_t *nvia, uint32_t *mask, uint32_t *dyn, uint32_t stv[32])
{
    *nvib = *nvia = *mask = *dyn = 0; memset(stv, 0, 32 * sizeof *stv);
    uint8_t kind[32]; if (kinds) memcpy(kind, kinds, sizeof kind); else nvmtl_spv_input_kinds(vs, vn, kind);
    uint32_t described = 0;
    for (uint32_t k = 0; vin && k < vin->nattr && k < NVMTL_NVIN; k++) {
        uint32_t loc = vin->attr[k].location, buf = vin->attr[k].buffer;
        if (loc >= NVMTL_NVIN || buf >= NVMTL_NVIN) { nvlog("G16 pipeline: vertex attribute %u / buffer %u is outside [0,%d)", loc, buf, NVMTL_NVIN); return -1; }
        described |= 1u << loc;
        if (!kind[loc]) continue;
        VkFormat f = nvmtl_vertex_vkformat(vin->attr[k].mtlfmt, kind[loc]);
        if (f == VK_FORMAT_UNDEFINED) { nvlog("G16 pipeline: MTLVertexFormat %u at attribute %u is not carried", vin->attr[k].mtlfmt, loc); return -1; }
        via[*nvia] = (VkVertexInputAttributeDescription){ loc, buf, f, vin->attr[k].offset }; (*nvia)++;
        if (*mask & (1u << buf)) continue;
        *mask |= 1u << buf;
        uint32_t step = vin->layout[buf].step, stride = step == 0 ? 0 : vin->layout[buf].stride;
        if (stride == NVMTL_STRIDE_DYNAMIC) { *dyn |= 1u << buf; stride = 0; }
        stv[buf] = stride;
        if (step > 2) { nvlog("G16 pipeline: vertex step function %u (per patch) is tessellation — not carried", step); return -1; }
        if (step == 2 && vin->layout[buf].rate != 1) { static int said; if (said++ < 4) nvlog("G16 pipeline: per-instance step rate %u needs "
            "VK_EXT_vertex_attribute_divisor, which is not wired — stepping once per instance", vin->layout[buf].rate); }
        vib[*nvib] = (VkVertexInputBindingDescription){ buf, stride, step == 2 ? VK_VERTEX_INPUT_RATE_INSTANCE : VK_VERTEX_INPUT_RATE_VERTEX }; (*nvib)++;
    }
    for (uint32_t l = 0; l < NVMTL_NVIN; l++) if (kind[l] && !(described & (1u << l))) { static int said; if (said++ < 8)
        nvlog("G16 pipeline: the vertex shader reads attribute %u and the vertex descriptor does not describe it — it reads undefined values", l); }
    return 0;
}
static uint32_t nvmtl_rt_shape(const nvk_pipeline *p, uint32_t cf[NVMTL_NCOL], uint32_t *rmask)
{
    memset(cf, 0, NVMTL_NCOL * sizeof *cf);
    *rmask = p->rmask;
    if (!p->ncol && p->cfmt) { cf[0] = p->cfmt; *rmask = p->samples > 1 ? 1u : 0u; return 1; }
    uint32_t n = p->ncol > NVMTL_NCOL ? NVMTL_NCOL : p->ncol;
    for (uint32_t i = 0; i < n; i++) cf[i] = p->cfmts[i];
    return n;
}
static VkResult nvmtl_make_render_pass(const nvk_pipeline *p, uint32_t load, VkRenderPass *out)
{
    VkSampleCountFlagBits sc = (VkSampleCountFlagBits)(p->samples > 1 ? p->samples : 1);
    int ms = p->samples > 1, anyres = 0, feedback = 0;
    uint32_t cf[NVMTL_NCOL], rmask, ncol = nvmtl_rt_shape(p, cf, &rmask);
    VkAttachmentDescription atts[2 * NVMTL_NCOL + 1]; uint32_t n = 0;
    VkAttachmentReference cref[NVMTL_NCOL], rref[NVMTL_NCOL], dref = { 0, VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL };
    for (uint32_t i = 0; i < ncol; i++) {
        cref[i] = rref[i] = (VkAttachmentReference){ VK_ATTACHMENT_UNUSED, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL };
        if (!cf[i]) continue;
        int ld = (load & NVMTL_LOAD_COLOUR(i)) != 0;
        cref[i].attachment = n;
        if (nvmtl_coverage_feedback_format((VkFormat)cf[i], sc)) {
            cref[i].layout = VK_IMAGE_LAYOUT_ATTACHMENT_FEEDBACK_LOOP_OPTIMAL_EXT;
            feedback = 1;
        }
        atts[n++] = (VkAttachmentDescription){ 0, (VkFormat)cf[i], sc,
            ld ? VK_ATTACHMENT_LOAD_OP_LOAD : VK_ATTACHMENT_LOAD_OP_CLEAR, VK_ATTACHMENT_STORE_OP_STORE,
            VK_ATTACHMENT_LOAD_OP_DONT_CARE, VK_ATTACHMENT_STORE_OP_DONT_CARE,
            ld ? NVMTL_COLOUR_REST : VK_IMAGE_LAYOUT_UNDEFINED, NVMTL_COLOUR_REST };
    }
    if (p->has_depth) {
        int dl = (load & NVMTL_LOAD_DEPTH) != 0, sl = p->has_stencil ? (load & NVMTL_LOAD_STENCIL) != 0 : dl;
        dref.attachment = n;
        atts[n++] = (VkAttachmentDescription){ 0, (VkFormat)(p->dfmt ? p->dfmt : VK_FORMAT_D32_SFLOAT), sc,
            dl ? VK_ATTACHMENT_LOAD_OP_LOAD : VK_ATTACHMENT_LOAD_OP_CLEAR, VK_ATTACHMENT_STORE_OP_STORE,
            sl ? VK_ATTACHMENT_LOAD_OP_LOAD : p->has_stencil ? VK_ATTACHMENT_LOAD_OP_CLEAR : VK_ATTACHMENT_LOAD_OP_DONT_CARE,
            (sl || p->has_stencil) ? VK_ATTACHMENT_STORE_OP_STORE : VK_ATTACHMENT_STORE_OP_DONT_CARE,
            (dl || sl) ? VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL : VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL };
    }
    for (uint32_t i = 0; ms && i < ncol; i++) {
        if (!cf[i] || !(rmask & (1u << i))) continue;
        rref[i].attachment = n; anyres = 1;
        atts[n++] = (VkAttachmentDescription){ 0, (VkFormat)cf[i], VK_SAMPLE_COUNT_1_BIT,
            VK_ATTACHMENT_LOAD_OP_DONT_CARE, VK_ATTACHMENT_STORE_OP_STORE, VK_ATTACHMENT_LOAD_OP_DONT_CARE, VK_ATTACHMENT_STORE_OP_DONT_CARE,
            VK_IMAGE_LAYOUT_UNDEFINED, NVMTL_COLOUR_REST };
    }
    VkSubpassDescription sp = { 0, VK_PIPELINE_BIND_POINT_GRAPHICS, 0, NULL, ncol, ncol ? cref : NULL, anyres ? rref : NULL,
        p->has_depth ? &dref : NULL, 0, NULL };
    const VkSubpassDependency deps[3] = {
        { VK_SUBPASS_EXTERNAL, 0, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT,
          NVMTL_RP_SRC_ACCESS, NVMTL_RP_DST_ACCESS, 0 },   /* #118: named accesses, not MEMORY_* (nvmtl_rp_deps.h) */
        { 0, VK_SUBPASS_EXTERNAL, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT,
          NVMTL_RP_SRC_ACCESS, NVMTL_RP_DST_ACCESS, 0 },
        { 0, 0, VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT, VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT,
          VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT, VK_ACCESS_SHADER_READ_BIT,
          VK_DEPENDENCY_BY_REGION_BIT | VK_DEPENDENCY_FEEDBACK_LOOP_BIT_EXT } };
    VkRenderPassCreateInfo rpci = { VK_STRUCTURE_TYPE_RENDER_PASS_CREATE_INFO, NULL, 0, n, atts, 1, &sp, feedback ? 3u : 2u, deps };
    return pvkCreateRenderPass(g_dev, &rpci, NULL, out);
}
int nvmtl_vk_pipeline_create_blend(const void *vs, size_t vn, const void *fs, size_t fn, uint32_t vkfmt, uint32_t depthfmt, const nvk_blend_state *blend, nvk_pipeline *out)
{ return nvmtl_vk_pipeline_create_vin(vs, vn, fs, fn, vkfmt, depthfmt, blend, NULL, out); }
int nvmtl_vk_pipeline_create_vin(const void *vs, size_t vn, const void *fs, size_t fn, uint32_t vkfmt, uint32_t depthfmt, const nvk_blend_state *blend,
                                 const nvk_vertex_input *vin, nvk_pipeline *out)
{ return nvmtl_vk_pipeline_create_vin_ms(vs, vn, fs, fn, vkfmt, depthfmt, blend, vin, 1, out); }
#define NVMTL_TESS_NVB 8
#define NVMTL_TESS_PC_BYTES 96
_Static_assert(NVMTL_SAMPLE_POSITION_OFFSET >= NVMTL_TESS_PC_BYTES, "fragment and TESC push ranges must not overlap");

typedef struct { uint32_t *w; size_t n, cap; int bad; } nvtsb;
static void nvt_put(nvtsb *b, uint32_t v) {
    if (b->bad) return;
    if (b->n == b->cap) { size_t nc = b->cap ? b->cap * 2 : 256; uint32_t *nw = (uint32_t *)realloc(b->w, nc * 4);
        if (!nw) { b->bad = 1; return; } b->w = nw; b->cap = nc; }
    b->w[b->n++] = v;
}
static void nvt_ins(nvtsb *b, uint32_t op, const uint32_t *a, uint32_t na) { nvt_put(b, ((na + 1) << 16) | op); for (uint32_t i = 0; i < na; i++) nvt_put(b, a[i]); }
#define NVT(b, op, ...) do { const uint32_t a_[] = { __VA_ARGS__ }; nvt_ins((b), (op), a_, (uint32_t)(sizeof a_ / sizeof a_[0])); } while (0)
static void nvt_str(nvtsb *b, uint32_t op, const uint32_t *pre, uint32_t npre, const char *s, const uint32_t *post, uint32_t npost) {
    size_t sl = strlen(s), sw = sl / 4 + 1;
    nvt_put(b, (uint32_t)((1 + npre + sw + npost) << 16) | op);
    for (uint32_t i = 0; i < npre; i++) nvt_put(b, pre[i]);
    for (size_t i = 0; i < sw; i++) { uint32_t v = 0; for (int k = 0; k < 4; k++) { size_t j = i * 4 + k; if (j < sl) v |= (uint32_t)(uint8_t)s[j] << (8 * k); } nvt_put(b, v); }
    for (uint32_t i = 0; i < npost; i++) nvt_put(b, post[i]);
}

typedef struct {
    nvtsb caps, ep, deco, glob, fn;
    uint32_t id, glsl, cur;
    uint32_t t_void, t_fn, t_bool, t_u64, t_vec[3][5];
    struct { uint32_t ty, lo, hi, id; } k[96]; int nk;
    struct { uint32_t sc, ty, id; } p[48]; int np;
    int err;
} nvtc;
static uint32_t nvt_id(nvtc *c) { return c->id++; }
static uint32_t nvt_ptr(nvtc *c, uint32_t sc, uint32_t ty) {
    for (int i = 0; i < c->np; i++) if (c->p[i].sc == sc && c->p[i].ty == ty) return c->p[i].id;
    if (c->np == 48) { c->err = 1; return 0; }
    uint32_t id = nvt_id(c); NVT(&c->glob, 32, id, sc, ty); c->p[c->np].sc = sc; c->p[c->np].ty = ty; c->p[c->np++].id = id; return id;
}
static uint32_t nvt_k2(nvtc *c, uint32_t ty, uint32_t lo, uint32_t hi, int wide) {
    for (int i = 0; i < c->nk; i++) if (c->k[i].ty == ty && c->k[i].lo == lo && c->k[i].hi == hi) return c->k[i].id;
    if (c->nk == 96) { c->err = 1; return 0; }
    uint32_t id = nvt_id(c);
    if (wide) NVT(&c->glob, 43, ty, id, lo, hi); else NVT(&c->glob, 43, ty, id, lo);
    c->k[c->nk].ty = ty; c->k[c->nk].lo = lo; c->k[c->nk].hi = hi; c->k[c->nk++].id = id; return id;
}
#define NVT_F 0
#define NVT_I 1
#define NVT_U 2
static uint32_t nvt_ku(nvtc *c, uint32_t v) { return nvt_k2(c, c->t_vec[NVT_U][1], v, 0, 0); }
static uint32_t nvt_ki(nvtc *c, int32_t v) { return nvt_k2(c, c->t_vec[NVT_I][1], (uint32_t)v, 0, 0); }
static uint32_t nvt_kf(nvtc *c, float f) { uint32_t v; memcpy(&v, &f, 4); return nvt_k2(c, c->t_vec[NVT_F][1], v, 0, 0); }
static uint32_t nvt_k64(nvtc *c, uint64_t v) { return nvt_k2(c, c->t_u64, (uint32_t)v, (uint32_t)(v >> 32), 1); }
static uint32_t nvt_op1(nvtc *c, uint32_t op, uint32_t ty, uint32_t a) { uint32_t r = nvt_id(c); NVT(&c->fn, op, ty, r, a); return r; }
static uint32_t nvt_op2(nvtc *c, uint32_t op, uint32_t ty, uint32_t a, uint32_t b) { uint32_t r = nvt_id(c); NVT(&c->fn, op, ty, r, a, b); return r; }
static uint32_t nvt_ext1(nvtc *c, uint32_t ty, uint32_t inst, uint32_t a) { uint32_t r = nvt_id(c); NVT(&c->fn, 12, ty, r, c->glsl, inst, a); return r; }
static uint32_t nvt_ext2(nvtc *c, uint32_t ty, uint32_t inst, uint32_t a, uint32_t b) { uint32_t r = nvt_id(c); NVT(&c->fn, 12, ty, r, c->glsl, inst, a, b); return r; }
static uint32_t nvt_sel(nvtc *c, uint32_t ty, uint32_t cond, uint32_t a, uint32_t b) { uint32_t r = nvt_id(c); NVT(&c->fn, 169, ty, r, cond, a, b); return r; }
static uint32_t nvt_ex(nvtc *c, uint32_t ty, uint32_t comp, uint32_t i) { uint32_t r = nvt_id(c); NVT(&c->fn, 81, ty, r, comp, i); return r; }
static uint32_t nvt_add64(nvtc *c, uint32_t a, uint32_t b) { return nvt_op2(c, 128, c->t_u64, a, b); }
static uint32_t nvt_widen(nvtc *c, uint32_t u32) { return nvt_op1(c, 113, c->t_u64, u32); }
static uint32_t nvt_load32(nvtc *c, uint32_t addr) {
    uint32_t pt = nvt_ptr(c, 5349, c->t_vec[NVT_U][1]), p = nvt_op1(c, 120, pt, addr), v = nvt_id(c);
    NVT(&c->fn, 61, c->t_vec[NVT_U][1], v, p, 2, 4);
    return v;
}
static void nvt_types(nvtc *c, int wide) {
    c->id = 1;
    c->t_void = nvt_id(c); NVT(&c->glob, 19, c->t_void);
    c->t_fn = nvt_id(c); NVT(&c->glob, 33, c->t_fn, c->t_void);
    c->t_bool = nvt_id(c); NVT(&c->glob, 20, c->t_bool);
    c->t_vec[NVT_F][1] = nvt_id(c); NVT(&c->glob, 22, c->t_vec[NVT_F][1], 32);
    c->t_vec[NVT_I][1] = nvt_id(c); NVT(&c->glob, 21, c->t_vec[NVT_I][1], 32, 1);
    c->t_vec[NVT_U][1] = nvt_id(c); NVT(&c->glob, 21, c->t_vec[NVT_U][1], 32, 0);
    if (wide) { c->t_u64 = nvt_id(c); NVT(&c->glob, 21, c->t_u64, 64, 0); }
    for (int k = 0; k < 3; k++) for (uint32_t n = 2; n <= 4; n++) { c->t_vec[k][n] = nvt_id(c); NVT(&c->glob, 23, c->t_vec[k][n], c->t_vec[k][1], n); }
}
static uint32_t *nvt_link(nvtc *c, size_t *outn) {
    nvtsb *s[5] = { &c->caps, &c->ep, &c->deco, &c->glob, &c->fn };
    size_t n = 5; for (int i = 0; i < 5; i++) { if (s[i]->bad) c->err = 1; n += s[i]->n; }
    uint32_t *w = c->err ? NULL : (uint32_t *)malloc(n * 4);
    if (w) {
        w[0] = 0x07230203; w[1] = 0x00010300; w[2] = 0; w[3] = c->id; w[4] = 0;
        size_t o = 5; for (int i = 0; i < 5; i++) { if (s[i]->n) memcpy(w + o, s[i]->w, s[i]->n * 4); o += s[i]->n; }
        *outn = n;
    }
    for (int i = 0; i < 5; i++) free(s[i]->w);
    return w;
}

typedef struct { uint32_t op, a, b; } nvt_def;
typedef struct { uint32_t var, loc, patch, kind, comps, arrlen; } nvt_in;
typedef struct { uint32_t model, domain, spacing_at, order_at, pid_deco_at, pid_var, pid_kind, maxloc; int has_loc; int nin; nvt_in in[40]; } nvt_tese;
static int nvt_scan_tese(const uint32_t *w, size_t n, nvt_tese *t) {
    memset(t, 0, sizeof *t); t->model = ~0u;
    if (n < 5 || w[0] != 0x07230203) return -1;
    uint32_t bound = w[3]; if (!bound || bound > (1u << 22)) return -1;
    nvt_def *d = (nvt_def *)calloc(bound, sizeof *d); uint32_t *loc = (uint32_t *)calloc(bound, 4), *fl = (uint32_t *)calloc(bound, 4);
    if (!d || !loc || !fl) { free(d); free(loc); free(fl); return -1; }
    int rc = 0;
    for (size_t i = 5; i < n; ) {
        uint32_t wc = w[i] >> 16, op = w[i] & 0xffff;
        if (!wc || i + wc > n) { rc = -1; break; }
        const uint32_t *o = w + i + 1;
        #define NVT_ID_OK(x) ((x) < bound)
        if (op == 15 && wc >= 3) t->model = o[0];
        else if (op == 16 && wc >= 3) {
            if (o[1] == 22 || o[1] == 24 || o[1] == 25) t->domain = o[1];
            else if (o[1] >= 1 && o[1] <= 3) t->spacing_at = (uint32_t)(i + 2);
            else if (o[1] == 4 || o[1] == 5) t->order_at = (uint32_t)(i + 2);
        } else if (op == 71 && wc >= 3 && NVT_ID_OK(o[0])) {
            if (o[1] == 30 && wc >= 4) loc[o[0]] = o[2] + 1;
            else if (o[1] == 15) fl[o[0]] |= 1;
            else if (o[1] == 11 && wc >= 4) { fl[o[0]] |= 2; if (o[2] == 7) { t->pid_deco_at = (uint32_t)i; t->pid_var = o[0]; } }
        } else if ((op == 21 || op == 22 || op == 23 || op == 28 || op == 32) && wc >= 3 && NVT_ID_OK(o[0])) {
            d[o[0]].op = op; d[o[0]].a = o[1]; d[o[0]].b = wc >= 4 ? o[2] : 0;
        } else if (op == 43 && wc >= 4 && NVT_ID_OK(o[1])) { d[o[1]].op = 43; d[o[1]].a = o[0]; d[o[1]].b = o[2]; }
        else if (op == 59 && wc >= 4 && NVT_ID_OK(o[1]) && o[2] == 1) { d[o[1]].op = 59; d[o[1]].a = o[0]; }
        i += wc;
    }
    for (uint32_t id = 0; rc == 0 && id < bound; id++) {
        if (d[id].op != 59 || !loc[id] || (fl[id] & 2)) continue;
        uint32_t L = loc[id] - 1; if (!t->has_loc || L > t->maxloc) t->maxloc = L; t->has_loc = 1;
        if (t->nin == 40) { rc = -2; break; }
        nvt_in *e = &t->in[t->nin++]; e->var = id; e->loc = L; e->patch = fl[id] & 1;
        uint32_t ty = d[id].a < bound && d[d[id].a].op == 32 ? d[d[id].a].b : 0;
        if (ty < bound && d[ty].op == 28) {
            uint32_t len = d[ty].b; e->arrlen = len < bound && d[len].op == 43 ? d[len].b : 0; ty = d[ty].a;
        }
        e->comps = 1;
        if (ty < bound && d[ty].op == 23) { e->comps = d[ty].b; ty = d[ty].a; }
        if (ty < bound && d[ty].op == 22 && d[ty].a == 32) e->kind = NVT_F;
        else if (ty < bound && d[ty].op == 21 && d[ty].a == 32) e->kind = d[ty].b ? NVT_I : NVT_U;
        else e->kind = 99;
    }
    if (rc == 0 && t->pid_var) {
        uint32_t pt = t->pid_var < bound ? d[t->pid_var].a : 0, ty = pt < bound && d[pt].op == 32 ? d[pt].b : 0;
        t->pid_kind = ty < bound && d[ty].op == 21 && d[ty].a == 32 ? (d[ty].b ? NVT_I : NVT_U) : 99;
    }
    #undef NVT_ID_OK
    free(d); free(loc); free(fl);
    return rc;
}
int nvmtl_spirv_tess_info(const void *spv, size_t bytes, uint32_t *patchType, uint32_t *cps) {
    nvt_tese t; if (!spv || nvt_scan_tese((const uint32_t *)spv, bytes / 4, &t) || t.model != 2) return 0;
    *patchType = t.domain == 22 ? 1 : t.domain == 24 ? 2 : 0; *cps = 0;
    for (int i = 0; i < t.nin; i++) if (!t.in[i].patch && t.in[i].arrlen) { *cps = t.in[i].arrlen; break; }
    return *patchType != 0;
}

static uint32_t *nvmtl_tess_patch_tese(const uint32_t *w, size_t n, uint32_t spacing, uint32_t order, size_t *outn, uint32_t *pidloc, const char **why) {
    nvt_tese t; *pidloc = ~0u;
    if (nvt_scan_tese(w, n, &t)) { *why = "the post-tessellation module does not parse"; return NULL; }
    if (t.model != 2) { *why = "the vertex function is not a post-tessellation (TessellationEvaluation) module"; return NULL; }
    if (!t.spacing_at || !t.order_at) { *why = "the post-tessellation module declares no spacing or vertex order to set"; return NULL; }
    uint32_t *o = (uint32_t *)malloc((n + 3) * 4); if (!o) { *why = "out of memory"; return NULL; }
    size_t at = t.pid_deco_at;
    if (!at) { memcpy(o, w, n * 4); *outn = n; }
    else {
        memcpy(o, w, (at + 4) * 4);
        *pidloc = t.has_loc ? t.maxloc + 1 : 0;
        o[at + 2] = 30; o[at + 3] = *pidloc;
        o[at + 4] = (3u << 16) | 71; o[at + 5] = t.pid_var; o[at + 6] = 15;
        memcpy(o + at + 7, w + at + 4, (n - at - 4) * 4); *outn = n + 3;
    }
    size_t sh = at && t.spacing_at > at ? 3 : 0, oh = at && t.order_at > at ? 3 : 0;
    o[t.spacing_at + sh] = spacing; o[t.order_at + oh] = order;
    return o;
}

typedef struct { uint8_t fmt, kind, bits, comps, bgra; } nvt_fmt;
static const nvt_fmt k_nvt_fmt[] = {
    { 1, 4, 8, 2, 0 }, { 2, 4, 8, 3, 0 }, { 3, 4, 8, 4, 0 }, { 4, 5, 8, 2, 0 }, { 5, 5, 8, 3, 0 }, { 6, 5, 8, 4, 0 },
    { 7, 2, 8, 2, 0 }, { 8, 2, 8, 3, 0 }, { 9, 2, 8, 4, 0 }, { 10, 3, 8, 2, 0 }, { 11, 3, 8, 3, 0 }, { 12, 3, 8, 4, 0 },
    { 13, 4, 16, 2, 0 }, { 14, 4, 16, 3, 0 }, { 15, 4, 16, 4, 0 }, { 16, 5, 16, 2, 0 }, { 17, 5, 16, 3, 0 }, { 18, 5, 16, 4, 0 },
    { 19, 2, 16, 2, 0 }, { 20, 2, 16, 3, 0 }, { 21, 2, 16, 4, 0 }, { 22, 3, 16, 2, 0 }, { 23, 3, 16, 3, 0 }, { 24, 3, 16, 4, 0 },
    { 25, 1, 16, 2, 0 }, { 26, 1, 16, 3, 0 }, { 27, 1, 16, 4, 0 }, { 28, 0, 32, 1, 0 }, { 29, 0, 32, 2, 0 }, { 30, 0, 32, 3, 0 },
    { 31, 0, 32, 4, 0 }, { 32, 5, 32, 1, 0 }, { 33, 5, 32, 2, 0 }, { 34, 5, 32, 3, 0 }, { 35, 5, 32, 4, 0 }, { 36, 4, 32, 1, 0 },
    { 37, 4, 32, 2, 0 }, { 38, 4, 32, 3, 0 }, { 39, 4, 32, 4, 0 }, { 42, 2, 8, 4, 1 }, { 45, 4, 8, 1, 0 }, { 46, 5, 8, 1, 0 },
    { 47, 2, 8, 1, 0 }, { 48, 3, 8, 1, 0 }, { 49, 4, 16, 1, 0 }, { 50, 5, 16, 1, 0 }, { 51, 2, 16, 1, 0 }, { 52, 3, 16, 1, 0 },
    { 53, 1, 16, 1, 0 },
};
static const nvt_fmt *nvt_fmt_of(uint32_t f) { for (size_t i = 0; i < sizeof k_nvt_fmt / sizeof k_nvt_fmt[0]; i++) if (k_nvt_fmt[i].fmt == f) return &k_nvt_fmt[i]; return NULL; }
static int nvt_fmt_class(const nvt_fmt *f) { return f->kind <= 3 ? NVT_F : f->kind == 4 ? NVT_U : NVT_I; }

static uint32_t nvt_pull(nvtc *c, const nvt_fmt *f, uint32_t addr, uint32_t kind, uint32_t m) {
    uint32_t wd[4] = { 0 }, comp[4] = { 0 }, nw = (f->comps * f->bits / 8 + 3) / 4, F = c->t_vec[NVT_F][1], U = c->t_vec[NVT_U][1], I = c->t_vec[NVT_I][1];
    for (uint32_t i = 0; i < nw; i++) wd[i] = nvt_load32(c, i ? nvt_add64(c, addr, nvt_k64(c, 4 * i)) : addr);
    for (uint32_t k = 0; k < f->comps; k++) {
        uint32_t word = wd[k * f->bits / 32], off = (k * f->bits) % 32;
        float scale = f->kind == 2 ? (float)((1u << f->bits) - 1) : f->kind == 3 ? (float)((1u << (f->bits - 1)) - 1) : 1.0f;
        switch (f->kind) {
        case 0: comp[k] = nvt_op1(c, 124, F, word); break;
        case 1: comp[k] = nvt_ex(c, F, nvt_ext1(c, c->t_vec[NVT_F][2], 62, word), off / 16); break;
        case 2: comp[k] = nvt_op2(c, 133, F, nvt_op1(c, 112, F, f->bits == 32 ? word :
                    ({ uint32_t r = nvt_id(c); NVT(&c->fn, 203, U, r, word, nvt_ku(c, off), nvt_ku(c, f->bits)); r; })), nvt_kf(c, 1.0f / scale)); break;
        case 3: { uint32_t s = nvt_id(c); NVT(&c->fn, 202, I, s, nvt_op1(c, 124, I, word), nvt_ku(c, off), nvt_ku(c, f->bits));
                  comp[k] = nvt_ext2(c, F, 40, nvt_op2(c, 133, F, nvt_op1(c, 111, F, s), nvt_kf(c, 1.0f / scale)), nvt_kf(c, -1.0f)); break; }
        case 4: if (f->bits == 32) comp[k] = word; else { comp[k] = nvt_id(c); NVT(&c->fn, 203, U, comp[k], word, nvt_ku(c, off), nvt_ku(c, f->bits)); } break;
        default: { uint32_t iw = nvt_op1(c, 124, I, word); if (f->bits == 32) comp[k] = iw;
                   else { comp[k] = nvt_id(c); NVT(&c->fn, 202, I, comp[k], iw, nvt_ku(c, off), nvt_ku(c, f->bits)); } break; }
        }
    }
    if (f->bgra) { uint32_t s = comp[0]; comp[0] = comp[2]; comp[2] = s; }
    uint32_t have = (uint32_t)nvt_fmt_class(f), v[4];
    for (uint32_t j = 0; j < m; j++) {
        if (j < f->comps) v[j] = have == kind ? comp[j] : nvt_op1(c, 124, c->t_vec[kind][1], comp[j]);
        else v[j] = kind == NVT_F ? nvt_kf(c, j == 3 ? 1.0f : 0.0f) : kind == NVT_I ? nvt_ki(c, j == 3) : nvt_ku(c, j == 3);
    }
    if (m == 1) return v[0];
    uint32_t r = nvt_id(c);
    if (m == 2) NVT(&c->fn, 80, c->t_vec[kind][2], r, v[0], v[1]);
    else if (m == 3) NVT(&c->fn, 80, c->t_vec[kind][3], r, v[0], v[1], v[2]);
    else NVT(&c->fn, 80, c->t_vec[kind][4], r, v[0], v[1], v[2], v[3]);
    return r;
}
static uint32_t nvt_load_if(nvtc *c, uint32_t cond, uint32_t addr, uint32_t other) {
    uint32_t lt = nvt_id(c), lm = nvt_id(c), from = c->cur;
    NVT(&c->fn, 247, lm, 0); NVT(&c->fn, 250, cond, lt, lm);
    NVT(&c->fn, 248, lt); c->cur = lt; uint32_t v = nvt_load32(c, addr); NVT(&c->fn, 249, lm);
    NVT(&c->fn, 248, lm); uint32_t r = nvt_id(c); NVT(&c->fn, 245, c->t_vec[NVT_U][1], r, v, lt, other, from); c->cur = lm;
    return r;
}

#ifndef NVMTL_TESS_DESC_DEFINED
#define NVMTL_TESS_DESC_DEFINED
typedef struct { uint32_t patch_type, n, partition, winding, stepfn, scale_en, cpidx; float maxf; int32_t inst_loc; } nvk_tess_desc;
#endif

static uint32_t *nvmtl_tess_make_vs(size_t *n) {
    nvtc c; memset(&c, 0, sizeof c); nvt_types(&c, 0);
    NVT(&c.caps, 17, 1); NVT(&c.caps, 14, 0, 1);
    uint32_t I = c.t_vec[NVT_I][1], U2 = c.t_vec[NVT_U][2];
    uint32_t pin = nvt_ptr(&c, 1, I), pout = nvt_ptr(&c, 3, U2);
    uint32_t vi = nvt_id(&c), ii = nvt_id(&c), out = nvt_id(&c), main_ = nvt_id(&c);
    NVT(&c.glob, 59, pin, vi, 1); NVT(&c.glob, 59, pin, ii, 1); NVT(&c.glob, 59, pout, out, 3);
    NVT(&c.deco, 71, vi, 11, 42); NVT(&c.deco, 71, ii, 11, 43); NVT(&c.deco, 71, out, 30, 0);
    { const uint32_t pre[2] = { 0, main_ }, post[3] = { vi, ii, out }; nvt_str(&c.ep, 15, pre, 2, "main", post, 3); }
    NVT(&c.fn, 54, c.t_void, main_, 0, c.t_fn); NVT(&c.fn, 248, nvt_id(&c));
    uint32_t a = nvt_id(&c), b = nvt_id(&c); NVT(&c.fn, 61, I, a, vi); NVT(&c.fn, 61, I, b, ii);
    uint32_t v = nvt_id(&c); NVT(&c.fn, 80, U2, v, nvt_op1(&c, 124, c.t_vec[NVT_U][1], a), nvt_op1(&c, 124, c.t_vec[NVT_U][1], b));
    NVT(&c.fn, 62, out, v); NVT(&c.fn, 253); NVT(&c.fn, 56);
    return nvt_link(&c, n);
}

static uint32_t *nvmtl_tess_make_tcs(const nvt_tese *t, const nvk_tess_desc *td, const nvk_vertex_input *vin, uint32_t pidloc,
                                     uint32_t *vbmap, uint32_t *nvb, size_t *n, char *why, size_t wl) {
    nvtc c; memset(&c, 0, sizeof c); nvt_types(&c, 1);
    uint32_t F = c.t_vec[NVT_F][1], U = c.t_vec[NVT_U][1], I = c.t_vec[NVT_I][1], U64 = c.t_u64, quad = td->patch_type == 2;
    *nvb = 0;
    struct { const nvt_in *in; const nvt_fmt *f; uint32_t off, slot, stride, step; int sys; } pl[40]; int npl = 0;
    int inst_found = 0;
    for (int i = 0; i < t->nin; i++) {
        const nvt_in *e = &t->in[i];
        if (e->loc == pidloc && e->patch) continue;
        if (e->kind == 99) { snprintf(why, wl, "TESE input Location %u is not a 32-bit scalar/vector", e->loc); goto refuse; }
        if (!e->patch && e->arrlen != td->n) { snprintf(why, wl, "TESE control-point input Location %u has %u elements, the patch has %u", e->loc, e->arrlen, td->n); goto refuse; }
        int a = -1; for (uint32_t k = 0; vin && k < vin->nattr; k++) if (vin->attr[k].location == e->loc) a = (int)k;
        int is_inst = e->patch && ((td->inst_loc >= 0 && (uint32_t)td->inst_loc == e->loc) ||
                                   (td->inst_loc < 0 && a < 0 && !inst_found && e->comps == 1 && e->kind != NVT_F));
        if (is_inst) { if (e->comps != 1 || e->kind == NVT_F) { snprintf(why, wl, "instance_id Location %u is not an integer scalar", e->loc); goto refuse; }
            pl[npl].in = e; pl[npl++].sys = 1; inst_found = 1; continue; }
        if (a < 0) { snprintf(why, wl, "TESE reads Location %u and the vertex descriptor has no attribute %u", e->loc, e->loc); goto refuse; }
        const nvt_fmt *f = nvt_fmt_of(vin->attr[a].mtlfmt);
        if (!f) { snprintf(why, wl, "attribute %u: MTLVertexFormat %u is not carried for tessellation", e->loc, vin->attr[a].mtlfmt); goto refuse; }
        if ((nvt_fmt_class(f) == NVT_F) != (e->kind == NVT_F)) { snprintf(why, wl, "attribute %u: format %u and the shader's type disagree on float vs integer", e->loc, vin->attr[a].mtlfmt); goto refuse; }
        uint32_t b = vin->attr[a].buffer, step = vin->layout[b].step, rate = vin->layout[b].rate;
        if (step == 1) { snprintf(why, wl, "attribute %u: buffer %u steps PER VERTEX, which a post-tessellation function cannot fetch", e->loc, b); goto refuse; }
        if (step == 2 && rate != 1) { snprintf(why, wl, "attribute %u: per-instance step rate %u is not carried for tessellation", e->loc, rate); goto refuse; }
        if (step && vin->layout[b].stride == NVMTL_STRIDE_DYNAMIC) { snprintf(why, wl, "attribute %u: buffer %u has a dynamic stride "
            "(MTLBufferLayoutStrideDynamic), which the tessellation pull does not carry", e->loc, b); goto refuse; }
        if (vin->attr[a].offset & 3 || (step && vin->layout[b].stride & 3)) { snprintf(why, wl, "attribute %u: offset/stride not 4-byte aligned", e->loc); goto refuse; }
        uint32_t s = 0; while (s < *nvb && vbmap[s] != b) s++;
        if (s == *nvb) { if (*nvb == NVMTL_TESS_NVB) { snprintf(why, wl, "more than %d vertex buffers feed one tessellation pipeline", NVMTL_TESS_NVB); goto refuse; } vbmap[(*nvb)++] = b; }
        pl[npl].in = e; pl[npl].f = f; pl[npl].off = vin->attr[a].offset; pl[npl].slot = s; pl[npl].stride = step ? vin->layout[b].stride : 0;
        pl[npl].step = step; pl[npl++].sys = 0;
    }

    NVT(&c.caps, 17, 1); NVT(&c.caps, 17, 3); NVT(&c.caps, 17, 11); NVT(&c.caps, 17, 5347);
    { const uint32_t none[1] = { 0 }; nvt_str(&c.caps, 10, none, 0, "SPV_KHR_physical_storage_buffer", none, 0);
      c.glsl = nvt_id(&c); const uint32_t pre[1] = { c.glsl }; nvt_str(&c.caps, 11, pre, 1, "GLSL.std.450", none, 0); }
    NVT(&c.caps, 14, 5348, 1);
    uint32_t arr8 = nvt_id(&c); NVT(&c.glob, 28, arr8, U64, nvt_ku(&c, NVMTL_TESS_NVB)); NVT(&c.deco, 71, arr8, 6, 8);
    uint32_t pcs = nvt_id(&c); NVT(&c.glob, 30, pcs, U64, U64, U64, U, F, arr8);
    NVT(&c.deco, 71, pcs, 2);
    { const uint32_t offs[6] = { 0, 8, 16, 24, 28, 32 }; for (uint32_t m = 0; m < 6; m++) NVT(&c.deco, 72, pcs, m, 35, offs[m]); }
    uint32_t pc = nvt_id(&c); NVT(&c.glob, 59, nvt_ptr(&c, 9, pcs), pc, 9);
    uint32_t inids_t = nvt_id(&c); NVT(&c.glob, 28, inids_t, c.t_vec[NVT_U][2], nvt_ku(&c, 32));
    uint32_t inids = nvt_id(&c); NVT(&c.glob, 59, nvt_ptr(&c, 1, inids_t), inids, 1); NVT(&c.deco, 71, inids, 30, 0);
    uint32_t invid = nvt_id(&c); NVT(&c.glob, 59, nvt_ptr(&c, 1, I), invid, 1); NVT(&c.deco, 71, invid, 11, 8);
    uint32_t f4 = nvt_id(&c); NVT(&c.glob, 28, f4, F, nvt_ku(&c, 4)); uint32_t f2 = nvt_id(&c); NVT(&c.glob, 28, f2, F, nvt_ku(&c, 2));
    uint32_t outer = nvt_id(&c); NVT(&c.glob, 59, nvt_ptr(&c, 3, f4), outer, 3); NVT(&c.deco, 71, outer, 11, 11); NVT(&c.deco, 71, outer, 15);
    uint32_t inner = nvt_id(&c); NVT(&c.glob, 59, nvt_ptr(&c, 3, f2), inner, 3); NVT(&c.deco, 71, inner, 11, 12); NVT(&c.deco, 71, inner, 15);
    uint32_t iface[48]; uint32_t nif = 0; iface[nif++] = inids; iface[nif++] = invid; iface[nif++] = outer; iface[nif++] = inner;
    uint32_t outv[40], pidout = 0;
    for (int i = 0; i < npl; i++) {
        const nvt_in *e = pl[i].in; uint32_t ty = c.t_vec[e->kind][e->comps];
        if (!e->patch) { uint32_t at = nvt_id(&c); NVT(&c.glob, 28, at, ty, nvt_ku(&c, td->n)); ty = at; }
        outv[i] = nvt_id(&c); NVT(&c.glob, 59, nvt_ptr(&c, 3, ty), outv[i], 3); NVT(&c.deco, 71, outv[i], 30, e->loc);
        if (e->patch) NVT(&c.deco, 71, outv[i], 15);
        iface[nif++] = outv[i];
    }
    if (pidloc != ~0u && t->pid_kind == 99) { snprintf(why, wl, "the post-tessellation patch_id is not a 32-bit integer"); goto refuse; }
    if (pidloc != ~0u) { pidout = nvt_id(&c); NVT(&c.glob, 59, nvt_ptr(&c, 3, c.t_vec[t->pid_kind][1]), pidout, 3); NVT(&c.deco, 71, pidout, 30, pidloc); NVT(&c.deco, 71, pidout, 15); iface[nif++] = pidout; }
    uint32_t main_ = nvt_id(&c);
    { const uint32_t pre[2] = { 1, main_ }; nvt_str(&c.ep, 15, pre, 2, "main", iface, nif); }
    NVT(&c.ep, 16, main_, 26, td->n);

    NVT(&c.fn, 54, c.t_void, main_, 0, c.t_fn); c.cur = nvt_id(&c); NVT(&c.fn, 248, c.cur);
    uint32_t pu64 = nvt_ptr(&c, 9, U64), pu32 = nvt_ptr(&c, 9, U), pf32 = nvt_ptr(&c, 9, F);
    #define NVT_PC(ptrty, ty, ...) ({ uint32_t p_ = nvt_id(&c), v_ = nvt_id(&c); NVT(&c.fn, 65, ptrty, p_, pc, __VA_ARGS__); NVT(&c.fn, 61, ty, v_, p_); v_; })
    uint32_t fac = NVT_PC(pu64, U64, nvt_ku(&c, 0)), cpx = NVT_PC(pu64, U64, nvt_ku(&c, 1)), pix = NVT_PC(pu64, U64, nvt_ku(&c, 2));
    uint32_t istr = NVT_PC(pu32, U, nvt_ku(&c, 3)), scl = NVT_PC(pf32, F, nvt_ku(&c, 4));
    uint32_t ids = ({ uint32_t p_ = nvt_id(&c), v_ = nvt_id(&c); NVT(&c.fn, 65, nvt_ptr(&c, 1, c.t_vec[NVT_U][2]), p_, inids, nvt_ku(&c, 0)); NVT(&c.fn, 61, c.t_vec[NVT_U][2], v_, p_); v_; });
    uint32_t pos = nvt_ex(&c, U, ids, 0), iid = nvt_ex(&c, U, ids, 1);
    uint32_t inv = ({ uint32_t v_ = nvt_id(&c); NVT(&c.fn, 61, I, v_, invid); nvt_op1(&c, 124, U, v_); });
    uint32_t z64 = nvt_k64(&c, 0);
    uint32_t pid = nvt_load_if(&c, nvt_op2(&c, 171, c.t_bool, pix, z64),
                               nvt_add64(&c, pix, nvt_op2(&c, 132, U64, nvt_widen(&c, pos), nvt_k64(&c, 4))), pos);
    uint32_t cpv = nvt_op2(&c, 128, U, nvt_op2(&c, 132, U, pid, nvt_ku(&c, td->n)), inv);
    if (td->cpidx) {
        uint32_t w4 = td->cpidx == 1 ? 2 : 4, byte = nvt_op2(&c, 132, U64, nvt_widen(&c, cpv), nvt_k64(&c, w4));
        uint32_t ea = nvt_add64(&c, cpx, byte), wa = nvt_op2(&c, 199, U64, ea, nvt_k64(&c, ~3ull));
        uint32_t word = nvt_load_if(&c, nvt_op2(&c, 171, c.t_bool, cpx, z64), wa, cpv);
        if (td->cpidx == 1) {
            uint32_t sh = nvt_op2(&c, 132, U, nvt_op2(&c, 199, U, nvt_op1(&c, 113, U, ea), nvt_ku(&c, 2)), nvt_ku(&c, 8));
            uint32_t hv = nvt_id(&c); NVT(&c.fn, 203, U, hv, word, sh, nvt_ku(&c, 16));
            cpv = nvt_sel(&c, U, nvt_op2(&c, 171, c.t_bool, cpx, z64), hv, cpv);
        } else cpv = word;
    }
    for (int i = 0; i < npl; i++) {
        const nvt_in *e = pl[i].in; uint32_t ty = c.t_vec[e->kind][e->comps], val;
        if (pl[i].sys) val = e->kind == NVT_U ? iid : nvt_op1(&c, 124, I, iid);
        else {
            uint32_t idx = pl[i].step == 4 ? cpv : pl[i].step == 3 ? pid : pl[i].step == 2 ? iid : nvt_ku(&c, 0);
            uint32_t vb = NVT_PC(pu64, U64, nvt_ku(&c, 5), nvt_ku(&c, pl[i].slot));
            uint32_t addr = nvt_add64(&c, nvt_add64(&c, vb, nvt_op2(&c, 132, U64, nvt_widen(&c, idx), nvt_k64(&c, pl[i].stride))), nvt_k64(&c, pl[i].off));
            val = nvt_pull(&c, pl[i].f, addr, e->kind, e->comps);
        }
        if (e->patch) NVT(&c.fn, 62, outv[i], val);
        else { uint32_t p_ = nvt_id(&c); NVT(&c.fn, 65, nvt_ptr(&c, 3, ty), p_, outv[i], inv); NVT(&c.fn, 62, p_, val); }
    }
    if (pidout) NVT(&c.fn, 62, pidout, t->pid_kind == NVT_U ? pid : nvt_op1(&c, 124, I, pid));
    uint32_t fsz = quad ? 12 : 8, fa = fac;
    if (td->stepfn & 2) fa = nvt_add64(&c, fa, nvt_op2(&c, 132, U64, nvt_widen(&c, iid), nvt_widen(&c, istr)));
    if (td->stepfn & 1) fa = nvt_add64(&c, fa, nvt_op2(&c, 132, U64, nvt_widen(&c, pos), nvt_k64(&c, fsz)));
    uint32_t h[3], e[6], ne = quad ? 4 : 3, ni = quad ? 2 : 1;
    for (uint32_t k = 0; k < (quad ? 3u : 2u); k++) h[k] = nvt_ext1(&c, c.t_vec[NVT_F][2], 62, nvt_load32(&c, k ? nvt_add64(&c, fa, nvt_k64(&c, 4 * k)) : fa));
    for (uint32_t k = 0; k < ne + ni; k++) e[k] = nvt_ex(&c, F, h[k / 2], k % 2);
    uint32_t ok = 0;
    for (uint32_t k = 0; k < ne; k++) { uint32_t g = nvt_op2(&c, 186, c.t_bool, e[k], nvt_kf(&c, 0.0f)); ok = k ? nvt_op2(&c, 167, c.t_bool, ok, g) : g; }
    uint32_t kmax = nvt_kf(&c, td->maxf), z = nvt_kf(&c, 0.0f);
    for (uint32_t k = 0; k < ne + ni; k++) {
        uint32_t x = e[k];
        if (td->scale_en) x = nvt_op2(&c, 133, F, x, scl);
        x = nvt_sel(&c, F, nvt_op2(&c, 186, c.t_bool, x, kmax), kmax, x);
        if (td->partition == 0) x = nvt_ext1(&c, F, 29, nvt_ext1(&c, F, 9, nvt_ext1(&c, F, 30, x)));
        if (k < ne) x = nvt_sel(&c, F, ok, x, z);
        uint32_t p_ = nvt_id(&c), dst = k < ne ? outer : inner, di = k < ne ? k : k - ne;
        NVT(&c.fn, 65, nvt_ptr(&c, 3, F), p_, dst, nvt_ki(&c, (int32_t)di)); NVT(&c.fn, 62, p_, x);
    }
    for (uint32_t k = ne; k < 4; k++) { uint32_t p_ = nvt_id(&c); NVT(&c.fn, 65, nvt_ptr(&c, 3, F), p_, outer, nvt_ki(&c, (int32_t)k)); NVT(&c.fn, 62, p_, z); }
    if (!quad) { uint32_t p_ = nvt_id(&c); NVT(&c.fn, 65, nvt_ptr(&c, 3, F), p_, inner, nvt_ki(&c, 1)); NVT(&c.fn, 62, p_, z); }
    NVT(&c.fn, 253); NVT(&c.fn, 56);
    #undef NVT_PC
    uint32_t *out = nvt_link(&c, n);
    if (!out) snprintf(why, wl, "out of memory building the tessellation control stage");
    return out;
refuse:
    free(c.caps.w); free(c.ep.w); free(c.deco.w); free(c.glob.w); free(c.fn.w);
    return NULL;
}
_Static_assert(sizeof(((nvk_pipeline *)0)->tess_vb) / sizeof(uint32_t) == NVMTL_TESS_NVB, "nvk_pipeline.tess_vb holds NVMTL_TESS_NVB slots");
_Static_assert(NVMTL_LOAD_ALL == (1u << (NVMTL_NCOL + 2)) - 1u, "NVMTL_LOAD_ALL must be every load bit: NVMTL_NCOL colour + depth + stencil");
_Static_assert(NVMTL_RPX_MAX == (1u << (NVMTL_NCOL + 2)) - 4u, "NVMTL_RPX_MAX must be every nonzero load key minus the 3 that rpv[] holds");

static void nvmtl_failed_pipeline(nvk_pipeline *pipeline)
{
    if (pipeline->pipe) pvkDestroyPipeline(g_dev, (VkPipeline)pipeline->pipe, NULL);
    if (pipeline->mod) pvkDestroyShaderModule(g_dev, (VkShaderModule)pipeline->mod, NULL);
    if (pipeline->layout) pvkDestroyPipelineLayout(g_dev, (VkPipelineLayout)pipeline->layout, NULL);
    if (pipeline->rp) pvkDestroyRenderPass(g_dev, (VkRenderPass)pipeline->rp, NULL);
    free(pipeline->ag_src);
    memset(pipeline, 0, sizeof *pipeline);
}
_Static_assert(sizeof(VkRenderPass) == sizeof(void *) && _Alignof(VkRenderPass) == _Alignof(void *), "VkRenderPass bridge ABI");
/* NIR route (#105 N6.3): the build id containers must carry (NVMTLShaderRoute.m), and one kernel container per local size. */
const char *nvmtl_bsn_loaded_build_id(void);
NSData *nvmtl_bsn_kernel_container(void *kernel, const uint32_t local[3], int safe);
static int nvmtl_bsn_stage_facts(const void *p, size_t n, uint32_t stage, const char *what, nvmtl_bsn_facts *f)
{
    const int rc = nvmtl_bsn_facts_of(p, n, nvmtl_bsn_loaded_build_id(), stage, f);
    if (rc) nvlog("vk: %s container REFUSED (bsn_status %d: %s)", what, rc,
                  rc == BSN_E_BUILD_ID ? "another frontend or Mesa build" : "not a well-formed container of this stage");
    return rc;
}
/* Rule R4: the capabilities a container's NIR uses, against the device features nvmtl_spirv_ok checks. */
static int nvmtl_bsn_caps_ok(uint32_t caps, const char *what)
{
    const nvmtl_bsn_device d = { g_float16, g_storage16, g_uniform_storage16, g_vulkan_memory_model, g_vulkan_memory_device_scope,
                                 g_coop_matrix, g_atomic64_buffer && g_atomic64_shared };
    const uint32_t missing = nvmtl_bsn_caps_missing(caps, &d);
    if (missing) nvlog("vk: %s requires unavailable capability (bsn_capability 0x%x)", what, missing);
    return !missing;
}
#define NVMTL_PIPELINE_STAGE(call, what) do { VkResult stage_result = (call); if (stage_result != VK_SUCCESS) { nvlog("vk: %s -> %d", what, stage_result); goto pipeline_failed; } } while (0)
static int nvmtl_vk_pipeline_create_impl(const void *vs, size_t vn, const void *fs, size_t fn, uint32_t vkfmt, uint32_t depthfmt, const void *blend_,
                                         const void *vin_, uint32_t samples, const nvk_tess_desc *td, const nvk_rt *rt, int cache_only, void *out_);
int nvmtl_vk_pipeline_create_vin_ms(const void *vs, size_t vn, const void *fs, size_t fn, uint32_t vkfmt, uint32_t depthfmt, const void *blend_,
                                    const void *vin_, uint32_t samples, void *out_)
{ return nvmtl_vk_pipeline_create_impl(vs, vn, fs, fn, vkfmt, depthfmt, blend_, vin_, samples, NULL, NULL, 0, out_); }
int nvmtl_vk_pipeline_create_tess(const void *vs, size_t vn, const void *fs, size_t fn, uint32_t vkfmt, uint32_t depthfmt, const void *blend,
                                  const void *vin, uint32_t samples, const nvk_tess_desc *td, void *out)
{
    if (!td) { nvlog("tess pipeline REFUSED: no tessellation description"); return -1; }
    return nvmtl_vk_pipeline_create_impl(vs, vn, fs, fn, vkfmt, depthfmt, blend, vin, samples, td, NULL, 0, out);
}
int nvmtl_vk_pipeline_create_rt(const void *vs, size_t vn, const void *fs, size_t fn, const nvk_rt *rt, const void *vin, uint32_t samples,
                                const nvk_tess_desc *td, void *out)
{
    if (!rt || rt->ncol > NVMTL_NCOL) { nvlog("pipeline REFUSED: %u colour attachments (this driver carries %u)", rt ? rt->ncol : 0u, NVMTL_NCOL); return -1; }
    if (nvmtl_vk_init()) return -1;
    uint32_t f0 = 0; while (f0 < rt->ncol && !rt->cfmt[f0]) f0++;
    for (uint32_t i = f0 + 1; !g_indep && i < rt->ncol; i++)
        if (rt->cfmt[i] && memcmp(&rt->blend[i], &rt->blend[f0], sizeof rt->blend[i])) {
            nvlog("pipeline REFUSED: colour attachments %u and %u blend differently and this device has no independentBlend", f0, i); return -1; }
    return nvmtl_vk_pipeline_create_impl(vs, vn, fs, fn, rt->ncol ? rt->cfmt[0] : 0u, rt->dfmt, NULL, vin, samples, td, rt, 0, out);
}
// The original PSO has already validated this exact rt, vertex input and sample count.
int nvmtl_vk_bound_pipeline_create(const void *vs, size_t vn, const void *fs, size_t fn, const nvk_rt *rt,
                                   const void *vin, uint32_t samples, nvk_pipeline *out)
{
    if (!g_pipeline_cache_control) return NVMTL_BOUND_UNSUPPORTED;
    const char *process = getprogname();
    const char *fill = getenv("NVMTL_A32_PREWARM");
    const int prewarm = fill && !strcmp(fill, "1") && process &&
                        (!strcmp(process, "pso") || !strcmp(process, "offset"));
    return nvmtl_vk_pipeline_create_impl(vs, vn, fs, fn, rt->ncol ? rt->cfmt[0] : 0u, rt->dfmt, NULL,
                                         vin, samples, NULL, rt, !prewarm, out);
}
static int nvmtl_vk_pipeline_create_impl_lifetime_body(const void *vs, size_t vn, const void *fs, size_t fn, uint32_t vkfmt, uint32_t depthfmt, const void *blend_,
                                         const void *vin_, uint32_t samples, const nvk_tess_desc *td, const nvk_rt *rt, int cache_only, void *out_);
static int nvmtl_vk_pipeline_create_impl(const void *vs, size_t vn, const void *fs, size_t fn, uint32_t vkfmt, uint32_t depthfmt, const void *blend_,
                                         const void *vin_, uint32_t samples, const nvk_tess_desc *td, const nvk_rt *rt, int cache_only, void *out_)
{
    nvk_pipeline pending = {0};
    int result = nvmtl_vk_pipeline_create_impl_lifetime_body(vs, vn, fs, fn, vkfmt, depthfmt, blend_, vin_, samples, td, rt, cache_only, &pending);
    if (result) { nvmtl_failed_pipeline(&pending); memset(out_, 0, sizeof pending); }
    else *(nvk_pipeline *)out_ = pending;
    return result;
}
static int nvmtl_vk_pipeline_create_impl_lifetime_body(const void *vs, size_t vn, const void *fs, size_t fn, uint32_t vkfmt, uint32_t depthfmt, const void *blend_,
                                         const void *vin_, uint32_t samples, const nvk_tess_desc *td, const nvk_rt *rt, int cache_only, void *out_)
{
    const nvk_blend_state *blend = (const nvk_blend_state *)blend_; const nvk_vertex_input *vin = (const nvk_vertex_input *)vin_; nvk_pipeline *out = (nvk_pipeline *)out_;
    int failure = -1;
    nvk_rt lrt;
    if (!rt) {
        memset(&lrt, 0, sizeof lrt); lrt.ncol = vkfmt ? 1u : 0u; lrt.cfmt[0] = vkfmt; lrt.dfmt = depthfmt;
        lrt.blend[0] = blend ? *blend : (nvk_blend_state){ VK_FALSE, VK_BLEND_FACTOR_ONE, VK_BLEND_FACTOR_ZERO, VK_BLEND_OP_ADD,
                                                           VK_BLEND_FACTOR_ONE, VK_BLEND_FACTOR_ZERO, VK_BLEND_OP_ADD, 0xf };
        rt = &lrt;
    }
    if (samples != 1 && samples != 2 && samples != 4 && samples != 8) { nvlog("pipeline: rasterSampleCount %u is not carried (1, 2, 4, 8)", samples); return -1; }
    /* NIR route (#105 N6.3): a stage given as a container (nvmtl_shader_route.h) skips the SPIR-V passes; its
       sidecar carries what the scanners below read from SPIR-V (contract section 1). The stub fragment stays SPIR-V. */
    const int vbsn = nvmtl_blob_kind(vs, vn) == NVMTL_BLOB_CONTAINER, fbsn = nvmtl_blob_kind(fs, fn) == NVMTL_BLOB_CONTAINER;
    nvmtl_bsn_facts vsc, fsc;
    if ((vbsn && nvmtl_bsn_stage_facts(vs, vn, BSN_STAGE_VERTEX, "vertex", &vsc)) ||
        (fbsn && nvmtl_bsn_stage_facts(fs, fn, BSN_STAGE_FRAGMENT, "fragment", &fsc))) return -1;
    if (vbsn && td) { nvlog("tess pipeline REFUSED: a NIR container is never a post-tessellation stage"); return -1; }
    NSData *vdata = vbsn ? nil : nvmtl_address_shader(vs, vn), *fdata = fbsn ? nil : nvmtl_address_shader(fs, fn);
    if ((!vbsn && !vdata) || (!fbsn && !fdata)) return -1;
    if (!vbsn) { vs = vdata.bytes; vn = vdata.length; }
    if (!fbsn) { fs = fdata.bytes; fn = fdata.length; }
    if (nvmtl_vk_init()) return -1;
    memset(out, 0, sizeof *out);
    NSData *tvsd = nil, *ttcd = nil;
    if (td) {
        if (!g_tess) { nvlog("tess pipeline REFUSED: this device reports no tessellationShader"); return -1; }
        nvt_tese t0;
        if (nvt_scan_tese((const uint32_t *)vs, vn / 4, &t0) || t0.model != 2) { nvlog("tess pipeline REFUSED: the vertex module is not a TessellationEvaluation module after address lowering"); return -1; }
        uint32_t spacing = td->partition == 2 ? 3 : td->partition == 3 ? 2 : 1;
        const char *flip = getenv("NVMTL_TESS_ORDER_FLIP"); int fl = flip && *flip == '1';
        uint32_t order = ((td->winding == 0) != fl) ? 5 : 4;
        size_t ten = 0, tcn = 0, gvn = 0; uint32_t pidloc = ~0u, nvb = 0; const char *why = NULL; char why2[256] = "";
        uint32_t *te = nvmtl_tess_patch_tese((const uint32_t *)vs, vn / 4, spacing, order, &ten, &pidloc, &why);
        if (!te) { nvlog("tess pipeline REFUSED: %s", why ? why : "?"); return -1; }
        uint32_t *tc = nvmtl_tess_make_tcs(&t0, td, vin, pidloc, out->tess_vb, &nvb, &tcn, why2, sizeof why2);
        uint32_t *gv = tc ? nvmtl_tess_make_vs(&gvn) : NULL;
        if (!tc || !gv) { nvlog("tess pipeline REFUSED: %s", tc ? "out of memory building the tessellation vertex stage" : why2); free(te); free(tc); return -1; }
        vdata = [NSData dataWithBytesNoCopy:te length:ten * 4 freeWhenDone:YES];
        ttcd = [NSData dataWithBytesNoCopy:tc length:tcn * 4 freeWhenDone:YES];
        tvsd = [NSData dataWithBytesNoCopy:gv length:gvn * 4 freeWhenDone:YES];
        vs = vdata.bytes; vn = vdata.length;
        out->tess = 1; out->tess_n = td->n; out->tess_cpidx = td->cpidx; out->tess_nvb = nvb;
        nvlog("tess pipeline: %s patch, %u control points, partition %u, winding %u%s, factor step %u, scale %u, cp index %u, max %.0f, "
              "%u vertex buffer(s) pulled, patch_id at Location %d, instance_id Location %d",
              td->patch_type == 2 ? "quad" : "triangle", td->n, td->partition, td->winding, fl ? " (vertex order STRAIGHT by NVMTL_TESS_ORDER_FLIP - the negative control)" : "",
              td->stepfn, td->scale_en, td->cpidx, (double)td->maxf, nvb, (int)pidloc, (int)td->inst_loc);
    }
    VkVertexInputBindingDescription vib[NVMTL_NVIN]; VkVertexInputAttributeDescription via[NVMTL_NVIN]; uint32_t nvib = 0, nvia = 0;
    out->vin_dyn = 0;
    if (!td && nvmtl_vertex_input_build(vin, vs, vn, vbsn ? vsc.vertex_input_kind : NULL, vib, &nvib, via, &nvia, &out->vin_mask, &out->vin_dyn, out->vin_stride)) return -1;
    if (out->vin_dyn && !pvkCmdBindVertexBuffers2) { nvlog("apps-dyn pipeline: layout(s) %#x are MTLBufferLayoutStrideDynamic and "
        "vkCmdBindVertexBuffers2 is not loaded — REFUSED", out->vin_dyn); return -1; }
    int hasDepth = rt->dfmt != 0;
    out->has_depth = hasDepth; out->dfmt = rt->dfmt; out->cfmt = rt->ncol ? rt->cfmt[0] : 0u; out->samples = samples;
    out->ncol = rt->ncol; memcpy(out->cfmts, rt->cfmt, sizeof out->cfmts);
    out->has_stencil = rt->dfmt >= VK_FORMAT_S8_UINT && rt->dfmt <= VK_FORMAT_D32_SFLOAT_S8_UINT;
    for (uint32_t i = 0; samples > 1 && i < rt->ncol; i++) if (rt->cfmt[i]) out->rmask |= 1u << i;
    out->stex_hi[0] = vbsn ? vsc.stex_hi : nvmtl_spirv_stex_hi(vs, vn); out->stex_hi[1] = fbsn ? fsc.stex_hi : nvmtl_spirv_stex_hi(fs, fn);
    if (vbsn) memcpy(out->tbm[0], vsc.texel_mask, sizeof out->tbm[0]); else nvmtl_spirv_texel_mask(vs, vn, out->tbm[0]);
    if (fbsn) memcpy(out->tbm[1], fsc.texel_mask, sizeof out->tbm[1]); else nvmtl_spirv_texel_mask(fs, fn, out->tbm[1]);
    out->tbany = 0; for (int k = 0; k < 4; k++) out->tbany |= (out->tbm[0][k] | out->tbm[1][k]) != 0;
    (void)vkfmt;
    VkRenderPass pass = VK_NULL_HANDLE;
    VKCK(nvmtl_make_render_pass(out, 0, &pass), "vkCreateRenderPass");
    out->rp = pass;

    if (!(vbsn ? nvmtl_bsn_caps_ok(vsc.caps, "vertex container") : nvmtl_spirv_ok(vs, vn, "vertex module")) ||
        !(fbsn ? nvmtl_bsn_caps_ok(fsc.caps, "fragment container") : nvmtl_spirv_ok(fs, fn, "fragment module"))) return -1;
    out->esrc = (vbsn ? 1u : 0u) | (fbsn ? 2u : 0u);   /* #667 */
    if (vbsn) memcpy(out->gmask[0], vsc.slot_mask, sizeof out->gmask[0]);
    if (fbsn) memcpy(out->gmask[1], fsc.slot_mask, sizeof out->gmask[1]);
    if (!td) out->gmask_ok = (uint32_t)((vbsn || nvmtl_spirv_bmask(vs, vn, out->gmask[0])) && (fbsn || nvmtl_spirv_bmask(fs, fn, out->gmask[1])));
    VkShaderModuleCreateInfo vsm = { VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO, NULL, 0, vn, (const uint32_t *)vs };
    uint32_t *fcopy = (uint32_t *)malloc(fn);
    if (!fcopy) { nvlog("vk: out of memory copying the fragment module"); return -1; }
    memcpy(fcopy, fs, fn);
    if (ensure_descriptors()) { free(fcopy); return -1; }
    if (!g_heapSet && ((vbsn ? vsc.heap : nvmtl_spirv_uses_set(vs, vn / 4, 2)) || (fbsn ? fsc.heap : nvmtl_spirv_uses_set(fs, fn / 4, 2)))) {
        free(fcopy); nvlog("vk: render pipeline REFUSED - a shader indexes the bindless heap (set 2) and this device has none"); return -1; }
    /* #405 B1: which stages read the heap (the table then carries texture heap slots), and the layout class */
    out->heapr[0] = 1u | (uint32_t)((vbsn ? vsc.heap : nvmtl_spirv_uses_set(vs, vn / 4, 2)) ? 2 : 0);
    out->heapr[1] = 1u | (uint32_t)((fbsn ? fsc.heap : nvmtl_spirv_uses_set(fs, fn / 4, 2)) ? 2 : 0);
    out->lcompat = td ? 2 : 1;
    /* #405 B3: a container that reads the table by push constant needs the push ranges 0x100 adds (the frontend gets
       BSN_OPT_TABLE_PUSH only under the bit, and the option is in the container key) */
    out->tpush[0] = vbsn && vsc.tpush; out->tpush[1] = fbsn && fsc.tpush;
    if (((vbsn && vsc.samph) || (fbsn && fsc.samph)) && !nvmtl_vk_heap_samplers()) {
        free(fcopy); nvlog("vk: render pipeline REFUSED - a container reads the sampler heap and this device has none (bigsurf-metal-opt 0x200)"); return -1; }
    if ((out->tpush[0] || out->tpush[1]) && (!nvmtl_tab_push() || td)) {
        free(fcopy); nvlog("vk: render pipeline REFUSED - a container reads the address table by push constant and bigsurf-metal-opt 0x100 is off "
                           "or the pipeline is tessellated"); return -1; }
    if (nvmtl_lean()) {
        /* with per-stage set layouts the vertex stage sees only set 0 and the fragment stage only set 1 */
        int cross = vbsn ? nvmtl_declared_any(vsc.declared[1]) : nvmtl_spirv_uses_set(vs, vn / 4, 1);
        if (fbsn) cross |= nvmtl_declared_any(fsc.declared[1]);
        if (cross) { free(fcopy); nvlog("vk: render pipeline REFUSED under bigsurf-metal-opt 0x40 - a vertex stage reads set 1 or a fragment stage set 0"); return -1; }
    }
    if (!fbsn) nvmtl_spirv_retarget_set(fcopy, fn / 4, 1);   /* a fragment container's resources are in set 1 already */
    VkShaderModuleCreateInfo fsm = { VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO, NULL, 0, fn, fcopy };
    VkShaderModule vmod = VK_NULL_HANDLE, fmod = VK_NULL_HANDLE, tvm = VK_NULL_HANDLE, tcm = VK_NULL_HANDLE;
    if (!vbsn) NVMTL_PIPELINE_STAGE(pvkCreateShaderModule(g_dev, &vsm, NULL, &vmod), "vkCreateShaderModule(vertex)");
    if (!fbsn) NVMTL_PIPELINE_STAGE(pvkCreateShaderModule(g_dev, &fsm, NULL, &fmod), "vkCreateShaderModule(fragment)");
    /* A container reaches the patched ICD through the private pNext (bsn.h); module stays VK_NULL_HANDLE. */
    const bsn_pipeline_shader_stage_container_info vci = { BSN_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CONTAINER, NULL, vs, vn },
                                                   fci = { BSN_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CONTAINER, NULL, fcopy, fn };
    VkPipelineShaderStageCreateInfo stages[4] = {
        { VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO, vbsn ? &vci : NULL, 0, td ? VK_SHADER_STAGE_TESSELLATION_EVALUATION_BIT : VK_SHADER_STAGE_VERTEX_BIT, vmod, vbsn ? vsc.entry : "main", NULL },
        { VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO, fbsn ? &fci : NULL, 0, VK_SHADER_STAGE_FRAGMENT_BIT, fmod, fbsn ? fsc.entry : "main", NULL } };
    uint32_t nstages = 2;
    if (td) {
        VkShaderModuleCreateInfo tvi = { VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO, NULL, 0, tvsd.length, (const uint32_t *)tvsd.bytes };
        VkShaderModuleCreateInfo tci = { VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO, NULL, 0, ttcd.length, (const uint32_t *)ttcd.bytes };
        NVMTL_PIPELINE_STAGE(pvkCreateShaderModule(g_dev, &tvi, NULL, &tvm), "vkCreateShaderModule(tessellation vertex)");
        NVMTL_PIPELINE_STAGE(pvkCreateShaderModule(g_dev, &tci, NULL, &tcm), "vkCreateShaderModule(tessellation control)");
        stages[nstages++] = (VkPipelineShaderStageCreateInfo){ VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO, NULL, 0, VK_SHADER_STAGE_VERTEX_BIT, tvm, "main", NULL };
        stages[nstages++] = (VkPipelineShaderStageCreateInfo){ VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO, NULL, 0, VK_SHADER_STAGE_TESSELLATION_CONTROL_BIT, tcm, "main", NULL };
    }

    if (ensure_descriptors()) goto pipeline_failed;
    VkDescriptorSetLayout sl2[3] = { nvmtl_set_layout(0), nvmtl_set_layout(1), g_heapLayout };
    VkPushConstantRange pc[3]; uint32_t npc = 0;
    if (td) pc[npc++] = (VkPushConstantRange){ VK_SHADER_STAGE_TESSELLATION_CONTROL_BIT, 0, NVMTL_TESS_PC_BYTES };
    /* #405 B3 / #711: the fragment range always reaches the null mask; with sample locations it starts there, else it
       spans the fragment table address and the mask directly (the vertex table range is separate; overlap across
       stages is allowed). */
    if (g_sample_locations)
        pc[npc++] = (VkPushConstantRange){ VK_SHADER_STAGE_FRAGMENT_BIT, NVMTL_SAMPLE_POSITION_OFFSET,
                                           NVMTL_NULL_TEX_MASK + 4 - NVMTL_SAMPLE_POSITION_OFFSET };
    else
        pc[npc++] = (VkPushConstantRange){ VK_SHADER_STAGE_FRAGMENT_BIT, NVMTL_TAB_PUSH_FRAGMENT,
                                           NVMTL_NULL_TEX_MASK + 4 - NVMTL_TAB_PUSH_FRAGMENT };
    if (nvmtl_tab_push())   /* #405 B3: every graphics layout, so containers and SPIR-V pipelines stay push-compatible */
        pc[npc++] = (VkPushConstantRange){ VK_SHADER_STAGE_VERTEX_BIT, NVMTL_TAB_PUSH_VERTEX, 8 };
    VkPipelineLayoutCreateInfo plci = { VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO, NULL, 0, g_heapSet ? 3 : 2, sl2, npc, npc ? pc : NULL };
    NVMTL_PIPELINE_STAGE(nvmtl_opaque_CreatePipelineLayout(g_dev, &plci, NULL, &out->layout), "vkCreatePipelineLayout");

    VkPipelineVertexInputStateCreateInfo vi = { VK_STRUCTURE_TYPE_PIPELINE_VERTEX_INPUT_STATE_CREATE_INFO, NULL, 0, nvib, vib, nvia, via };
    VkPipelineInputAssemblyStateCreateInfo ia = { VK_STRUCTURE_TYPE_PIPELINE_INPUT_ASSEMBLY_STATE_CREATE_INFO, NULL, 0,
        td ? VK_PRIMITIVE_TOPOLOGY_PATCH_LIST : VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST, VK_FALSE };
    VkPipelineTessellationStateCreateInfo tss = { VK_STRUCTURE_TYPE_PIPELINE_TESSELLATION_STATE_CREATE_INFO, NULL, 0, 1 };
    VkPipelineViewportStateCreateInfo vps = { VK_STRUCTURE_TYPE_PIPELINE_VIEWPORT_STATE_CREATE_INFO, NULL, 0, 1, NULL, 1, NULL };
    VkDynamicState dyn[16] = { VK_DYNAMIC_STATE_VIEWPORT, VK_DYNAMIC_STATE_SCISSOR, VK_DYNAMIC_STATE_CULL_MODE,
        VK_DYNAMIC_STATE_BLEND_CONSTANTS, VK_DYNAMIC_STATE_STENCIL_REFERENCE, VK_DYNAMIC_STATE_DEPTH_BIAS,
        VK_DYNAMIC_STATE_PRIMITIVE_TOPOLOGY, VK_DYNAMIC_STATE_PRIMITIVE_RESTART_ENABLE, VK_DYNAMIC_STATE_FRONT_FACE,
        VK_DYNAMIC_STATE_DEPTH_TEST_ENABLE, VK_DYNAMIC_STATE_DEPTH_WRITE_ENABLE, VK_DYNAMIC_STATE_DEPTH_COMPARE_OP,
        VK_DYNAMIC_STATE_STENCIL_TEST_ENABLE, VK_DYNAMIC_STATE_STENCIL_OP, VK_DYNAMIC_STATE_STENCIL_COMPARE_MASK, VK_DYNAMIC_STATE_STENCIL_WRITE_MASK };
    VkPipelineDynamicStateCreateInfo dsci = { VK_STRUCTURE_TYPE_PIPELINE_DYNAMIC_STATE_CREATE_INFO, NULL, 0,
        hasDepth ? (out->has_stencil ? 16u : 12u) : 9u, dyn };
    VkDynamicState dyn3s[19];
    if (g_dyn3) {
        uint32_t n3 = 0;
        for (uint32_t i = 0; i < (hasDepth ? (out->has_stencil ? 16u : 12u) : 9u); i++) dyn3s[n3++] = dyn[i];
        dyn3s[n3++] = VK_DYNAMIC_STATE_POLYGON_MODE_EXT;
        if (g_clip) dyn3s[n3++] = VK_DYNAMIC_STATE_DEPTH_CLIP_ENABLE_EXT;
        if (g_provoke) dyn3s[n3++] = VK_DYNAMIC_STATE_PROVOKING_VERTEX_MODE_EXT;   /* #971 */
        dsci.pDynamicStates = dyn3s; dsci.dynamicStateCount = n3;
    }
    VkDynamicState dynv[21];
    if (out->vin_dyn) {
        uint32_t nv = 0;
        for (uint32_t i = 0; i < dsci.dynamicStateCount; i++) dynv[nv++] = dsci.pDynamicStates[i];
        dynv[nv++] = VK_DYNAMIC_STATE_VERTEX_INPUT_BINDING_STRIDE;
        dsci.pDynamicStates = dynv; dsci.dynamicStateCount = nv;
    }
    VkDynamicState dynl[22];
    if (g_wide) {
        uint32_t nl = 0;
        for (uint32_t i = 0; i < dsci.dynamicStateCount; i++) dynl[nl++] = dsci.pDynamicStates[i];
        dynl[nl++] = VK_DYNAMIC_STATE_LINE_WIDTH;
        dsci.pDynamicStates = dynl; dsci.dynamicStateCount = nl;
    }
    VkDynamicState dynsample[23];
    if (g_sample_locations && samples > 1) {
        for (uint32_t i = 0; i < dsci.dynamicStateCount; ++i) dynsample[i] = dsci.pDynamicStates[i];
        dynsample[dsci.dynamicStateCount++] = VK_DYNAMIC_STATE_SAMPLE_LOCATIONS_EXT;
        dsci.pDynamicStates = dynsample;
    }
    VkPipelineRasterizationStateCreateInfo rs = { VK_STRUCTURE_TYPE_PIPELINE_RASTERIZATION_STATE_CREATE_INFO, NULL, 0,
        VK_FALSE, rt->discard ? VK_TRUE : VK_FALSE, VK_POLYGON_MODE_FILL, VK_CULL_MODE_NONE, VK_FRONT_FACE_COUNTER_CLOCKWISE, VK_FALSE, 0, 0, 0, 1.0f };
    if (rt->a2one && !g_a2one) { nvlog("pipeline REFUSED: alphaToOneEnabled and this device has no alphaToOne feature"); goto pipeline_failed; }
    VkPipelineMultisampleStateCreateInfo ms = { VK_STRUCTURE_TYPE_PIPELINE_MULTISAMPLE_STATE_CREATE_INFO, NULL, 0,
        (VkSampleCountFlagBits)(samples > 1 ? samples : 1), VK_FALSE, 0, NULL,
        rt->a2c ? VK_TRUE : VK_FALSE, rt->a2one ? VK_TRUE : VK_FALSE };
    nvmtl_sample_pattern default_sample;
    VkSampleLocationEXT default_vk[8];
    VkPipelineSampleLocationsStateCreateInfoEXT sample_state = { VK_STRUCTURE_TYPE_PIPELINE_SAMPLE_LOCATIONS_STATE_CREATE_INFO_EXT };
    if (g_sample_locations && samples > 1) {
        if (nvmtl_sample_default(samples > 1 ? samples : 1, &default_sample)) goto pipeline_failed;
        sample_state.sampleLocationsEnable = VK_TRUE;
        sample_state.sampleLocationsInfo = nvmtl_sample_info(&default_sample, default_vk);
        ms.pNext = &sample_state;
    }
    VkPipelineColorBlendAttachmentState cba[NVMTL_NCOL];
    for (uint32_t i = 0; i < rt->ncol; i++) {
        const nvk_blend_state *b = &rt->blend[i];
        cba[i] = rt->cfmt[i]
            ? (VkPipelineColorBlendAttachmentState){ b->enabled, b->src_rgb, b->dst_rgb, b->op_rgb, b->src_alpha, b->dst_alpha, b->op_alpha, b->write_mask }
            : (VkPipelineColorBlendAttachmentState){ VK_FALSE, VK_BLEND_FACTOR_ONE, VK_BLEND_FACTOR_ZERO, VK_BLEND_OP_ADD,
                                                     VK_BLEND_FACTOR_ONE, VK_BLEND_FACTOR_ZERO, VK_BLEND_OP_ADD, 0 };
    }
    VkPipelineColorBlendStateCreateInfo cb = { VK_STRUCTURE_TYPE_PIPELINE_COLOR_BLEND_STATE_CREATE_INFO, NULL, 0,
        VK_FALSE, VK_LOGIC_OP_COPY, rt->ncol, rt->ncol ? cba : NULL, { 0, 0, 0, 0 } };
    VkPipelineDepthStencilStateCreateInfo ds = { VK_STRUCTURE_TYPE_PIPELINE_DEPTH_STENCIL_STATE_CREATE_INFO, NULL, 0,
        VK_TRUE, VK_TRUE, VK_COMPARE_OP_LESS, VK_FALSE, VK_FALSE, { 0 }, { 0 }, 0.0f, 1.0f };
    VkPipelineCreateFlags feedback_flags = 0;
    for (uint32_t i = 0; i < out->ncol; i++)
        if (nvmtl_coverage_feedback_format((VkFormat)out->cfmts[i], out->samples))
            feedback_flags = VK_PIPELINE_CREATE_COLOR_ATTACHMENT_FEEDBACK_LOOP_BIT_EXT;
    VkGraphicsPipelineCreateInfo gp = { VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO, NULL, feedback_flags, nstages, stages,
        &vi, &ia, td ? &tss : NULL, &vps, &rs, &ms, hasDepth ? &ds : NULL, &cb, &dsci, out->layout, out->rp, 0, VK_NULL_HANDLE, -1 };
    if (cache_only) gp.flags |= VK_PIPELINE_CREATE_FAIL_ON_PIPELINE_COMPILE_REQUIRED_BIT;
    VkResult made = nvmtl_opaque_CreateGraphicsPipelines(g_dev, VK_NULL_HANDLE, 1, &gp, NULL, &out->pipe);
    if (cache_only && made == VK_PIPELINE_COMPILE_REQUIRED) { failure = NVMTL_BOUND_COLD; goto pipeline_failed; }
    NVMTL_PIPELINE_STAGE(made, "vkCreateGraphicsPipelines");
    if (tcm) pvkDestroyShaderModule(g_dev, tcm, NULL);
    if (tvm) pvkDestroyShaderModule(g_dev, tvm, NULL);
    pvkDestroyShaderModule(g_dev, fmod, NULL);
    pvkDestroyShaderModule(g_dev, vmod, NULL);
    free(fcopy);
    return 0;
pipeline_failed:
    if (tcm) pvkDestroyShaderModule(g_dev, tcm, NULL);
    if (tvm) pvkDestroyShaderModule(g_dev, tvm, NULL);
    if (fmod) pvkDestroyShaderModule(g_dev, fmod, NULL);
    if (vmod) pvkDestroyShaderModule(g_dev, vmod, NULL);
    free(fcopy);
    return failure;
}

int nvmtl_vk_pipeline_create_fmt(const void *vs, size_t vn, const void *fs, size_t fn, int bgra, nvk_pipeline *out)
{ return nvmtl_vk_pipeline_create_depth(vs, vn, fs, fn, bgra, 0, out); }

int nvmtl_vk_pipeline_create(const void *vs, size_t vn, const void *fs, size_t fn, nvk_pipeline *out)
{ return nvmtl_vk_pipeline_create_fmt(vs, vn, fs, fn, 0, out); }

int nvmtl_vk_sampler_create(int linear, int repeat, nvk_sampler *out)
{
    if (!out) return -1;
    memset(out, 0, sizeof *out);
    if (nvmtl_vk_init()) return -1;
    VkSamplerAddressMode am = repeat ? VK_SAMPLER_ADDRESS_MODE_REPEAT : VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
    VkSamplerCreateInfo sci = { VK_STRUCTURE_TYPE_SAMPLER_CREATE_INFO };
    sci.magFilter = sci.minFilter = linear ? VK_FILTER_LINEAR : VK_FILTER_NEAREST;
    sci.mipmapMode = linear ? VK_SAMPLER_MIPMAP_MODE_LINEAR : VK_SAMPLER_MIPMAP_MODE_NEAREST;
    sci.addressModeU = sci.addressModeV = sci.addressModeW = am;
    sci.maxLod = VK_LOD_CLAMP_NONE;
    VkSampler handle = VK_NULL_HANDLE;
    VKCK(nvmtl_sampler_acquire(&sci, &handle), "sampler acquire");
    out->s = (void *)handle; out->hslot = nvmtl_sampler_slot_of(handle);
    out->linear = linear; out->repeat = repeat; out->lod_max = VK_LOD_CLAMP_NONE;
    return 0;
}

int nvmtl_vk_sampler_create_desc(const nvmtl_sampler_desc *desc, nvk_sampler *out)
{
    if (!out) return -1;
    nvmtl_sampler_desc d = {0}; if (desc) d = *desc;
    memset(out, 0, sizeof *out);
    if (!desc || nvmtl_vk_init()) return -1;
    const nvmtl_sampler_caps caps = { g_sampler_anisotropy, g_sampler_mirror_clamp, g_lim.maxSamplerAnisotropy };
    VkSamplerCreateInfo sci;
    if (nvmtl_sampler_info(&d, &caps, &sci)) { nvlog("sampler descriptor unsupported or invalid - refused, not substituted"); return -1; }
    VkSampler h = VK_NULL_HANDLE;
    VkResult r = nvmtl_sampler_acquire(&sci, &h);
    if (r != VK_SUCCESS || h == VK_NULL_HANDLE) { nvlog("vkCreateSampler (full state) -> %d", r); return -1; }
    out->s = (void *)h; out->desc = d; out->full_state = 1; out->lod_min = d.lod_min; out->lod_max = d.lod_max;
    out->hslot = nvmtl_sampler_slot_of(h);
    out->linear = d.min_filter || d.mag_filter; out->repeat = d.address_s == 2;
    return 0;
}

void nvmtl_vk_sampler_destroy(nvk_sampler *s)
{
    if (!s || !s->s) return;
    VkSampler handle = (VkSampler)s->s;
    s->s = NULL;
    nvmtl_sampler_release(handle);
}

static int nvmtl_vk_compute_pipeline_create_g(const void *cs, size_t n, uint32_t flags, nvk_pipeline *out);
int nvmtl_vk_compute_pipeline_create(const void *cs, size_t n, nvk_pipeline *out) { return nvmtl_vk_compute_pipeline_create_g(cs, n, 0, out); }
static int nvmtl_vk_compute_pipeline_create_g_lifetime_body(const void *cs, size_t n, uint32_t flags, nvk_pipeline *out);
static int nvmtl_vk_compute_pipeline_create_g(const void *cs, size_t n, uint32_t flags, nvk_pipeline *out)
{
    nvk_pipeline pending = {0};
    int result = nvmtl_vk_compute_pipeline_create_g_lifetime_body(cs, n, flags, &pending);
    if (result) { nvmtl_failed_pipeline(&pending); memset(out, 0, sizeof pending); }
    else *(nvk_pipeline *)out = pending;
    return result;
}
static int nvmtl_vk_compute_pipeline_create_g_lifetime_body(const void *cs, size_t n, uint32_t flags, nvk_pipeline *out)
{
    const void *const ag_src = cs; const size_t ag_srcn = n; uint32_t ag[4];
    NSData *data = nvmtl_address_shader_g(cs, n, flags, ag); if (!data) return -1;
    if (!(flags & 1) && ag[2]) {
        const unsigned long long k = atomic_fetch_add(&g_ag_untraceable, 1) + 1;
        if (!(k & (k - 1))) nvlog("align guard: %llu compute module(s) built SAFE - a promised access could not be traced to a binding", k);
        data = nvmtl_address_shader_g(cs, n, 1, NULL); if (!data) return -1;
        ag[0] = 0;
    }
    cs = data.bytes; n = data.length;
    if (nvmtl_vk_init()) return -1;
    if (ensure_descriptors()) return -1;
    if (!g_heapSet && nvmtl_spirv_uses_set(cs, n / 4, 2)) {
        nvlog("vk: compute pipeline REFUSED - the kernel indexes the bindless heap (set 2) and this device has none"); return -1; }
    memset(out, 0, sizeof *out);
    if (!(flags & 1) && ag[0]) {
        if (!(out->ag_src = malloc(ag_srcn))) { nvlog("align guard: out of memory keeping a module's source - pipeline REFUSED"); return -1; }
        memcpy(out->ag_src, ag_src, ag_srcn); out->ag_srcn = ag_srcn; out->ag_mask = ag[0]; out->ag_req = ag[1] >= 8 ? ag[1] : 8;
        atomic_fetch_add(&g_ag_guarded, 1);
    }
    if (!nvmtl_spirv_ok(cs, n, "compute module")) return -1;
    out->stex_hi[0] = nvmtl_spirv_stex_hi(cs, n);
    nvmtl_spirv_texel_mask(cs, n, out->tbm[0]); memset(out->tbm[1], 0, sizeof out->tbm[1]);
    out->tbany = (out->tbm[0][0] | out->tbm[0][1] | out->tbm[0][2] | out->tbm[0][3]) != 0;
    out->lin = nvmtl_spirv_has_specid(cs, n / 4, 3);
    out->bmask_ok = (uint32_t)nvmtl_spirv_bmask(cs, n, out->bmask);
    VkShaderModuleCreateInfo smi = { VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO, NULL, 0, n, (const uint32_t *)cs };
    VkShaderModule mod = VK_NULL_HANDLE;
    VKCK(pvkCreateShaderModule(g_dev, &smi, NULL, &mod), "vkCreateShaderModule(compute)");
    out->mod = mod;
    VkDescriptorSetLayout sl2c[3] = { nvmtl_set_layout(0), nvmtl_set_layout(1), g_heapLayout };
    VkPushConstantRange pcr = { VK_SHADER_STAGE_COMPUTE_BIT, 0, NVMTL_DISPATCH_PC_BYTES };
    VkPipelineLayoutCreateInfo plci = { VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO, NULL, 0, g_heapSet ? 3 : 2, sl2c, 1, &pcr };
    VKCK(nvmtl_opaque_CreatePipelineLayout(g_dev, &plci, NULL, &out->layout), "vkCreatePipelineLayout(compute)");
    VkComputePipelineCreateInfo cpi = { VK_STRUCTURE_TYPE_COMPUTE_PIPELINE_CREATE_INFO, NULL, 0,
        { VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO, NULL, 0, VK_SHADER_STAGE_COMPUTE_BIT, mod, "main", NULL },
        out->layout, VK_NULL_HANDLE, -1 };
    VKCK(nvmtl_opaque_CreateComputePipelines(g_dev, VK_NULL_HANDLE, 1, &cpi, NULL, &out->pipe), "vkCreateComputePipelines");
    out->mod = mod;
    return 0;
}

/* NIR route (#105 N6.3, rules R5 and R7): the facts come from the kernel's container at local size 1x1x1, whose pipeline
   is built here so the ICD's verdict is known at creation; every other local size is its own container
   (nvmtl_compute_variant). No linearized variant: a local size over a device axis is refused (lin 0). */
static int nvmtl_vk_compute_pipeline_create_bsn_body(void *kernel, int safe, nvk_pipeline *out)
{
    static const uint32_t one[3] = { 1, 1, 1 };
    NSData *c = nvmtl_bsn_kernel_container(kernel, one, safe); nvmtl_bsn_facts f;
    if (!c || nvmtl_bsn_stage_facts(c.bytes, c.length, BSN_STAGE_KERNEL, "compute", &f)) return -1;
    if (!safe && f.align_untraceable) {
        const unsigned long long k = atomic_fetch_add(&g_ag_untraceable, 1) + 1;
        if (!(k & (k - 1))) nvlog("align guard: %llu compute module(s) built SAFE - a promised access could not be traced to a binding", k);
        safe = 1;
        c = nvmtl_bsn_kernel_container(kernel, one, 1);
        if (!c || nvmtl_bsn_stage_facts(c.bytes, c.length, BSN_STAGE_KERNEL, "compute", &f)) return -1;
    }
    if (nvmtl_vk_init()) return -1;
    if (ensure_descriptors()) return -1;
    if (!g_heapSet && f.heap) { nvlog("vk: compute pipeline REFUSED - the kernel indexes the bindless heap (set 2) and this device has none"); return -1; }
    if (f.samph && !nvmtl_vk_heap_samplers()) { nvlog("vk: compute pipeline REFUSED - the kernel reads the sampler heap and this device has none (bigsurf-metal-opt 0x200)"); return -1; }
    memset(out, 0, sizeof *out);
    if (!safe && f.align_mask) { out->ag_mask = f.align_mask; out->ag_req = f.align_req >= 8 ? f.align_req : 8; atomic_fetch_add(&g_ag_guarded, 1); }
    if (!nvmtl_bsn_caps_ok(f.caps, "compute container")) return -1;
    out->stex_hi[0] = f.stex_hi;
    memcpy(out->tbm[0], f.texel_mask, sizeof out->tbm[0]); memset(out->tbm[1], 0, sizeof out->tbm[1]);
    out->tbany = (out->tbm[0][0] | out->tbm[0][1] | out->tbm[0][2] | out->tbm[0][3]) != 0;
    out->lin = 0;
    memcpy(out->bmask, f.slot_mask, sizeof out->bmask); out->bmask_ok = 1;
    VkDescriptorSetLayout sl2c[3] = { nvmtl_set_layout(0), nvmtl_set_layout(1), g_heapLayout };
    VkPushConstantRange pcr = { VK_SHADER_STAGE_COMPUTE_BIT, 0, NVMTL_DISPATCH_PC_BYTES };
    VkPipelineLayoutCreateInfo plci = { VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO, NULL, 0, g_heapSet ? 3 : 2, sl2c, 1, &pcr };
    VKCK(nvmtl_opaque_CreatePipelineLayout(g_dev, &plci, NULL, &out->layout), "vkCreatePipelineLayout(compute)");
    const bsn_pipeline_shader_stage_container_info ci = { BSN_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CONTAINER, NULL, c.bytes, c.length };
    VkComputePipelineCreateInfo cpi = { VK_STRUCTURE_TYPE_COMPUTE_PIPELINE_CREATE_INFO, NULL, 0,
        { VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO, &ci, 0, VK_SHADER_STAGE_COMPUTE_BIT, VK_NULL_HANDLE, f.entry, NULL },
        out->layout, VK_NULL_HANDLE, -1 };
    VKCK(nvmtl_opaque_CreateComputePipelines(g_dev, VK_NULL_HANDLE, 1, &cpi, NULL, &out->pipe), "vkCreateComputePipelines(container)");
    out->bsn = (void *)CFBridgingRetain((__bridge id)kernel); out->bsn_safe = (uint32_t)safe;
    return 0;
}
int nvmtl_vk_compute_pipeline_create_bsn(void *kernel, int safe, nvk_pipeline *out)
{
    nvk_pipeline pending = {0};
    int result = kernel ? nvmtl_vk_compute_pipeline_create_bsn_body(kernel, safe, &pending) : -1;
    if (result) { nvmtl_failed_pipeline(&pending); memset(out, 0, sizeof pending); }
    else *out = pending;
    return result;
}
/* One more local size of a NIR kernel: its own container through the private pNext. */
static VkResult nvmtl_bsn_variant_pipeline(nvk_pipeline *p, const uint32_t l[3], VkPipeline *found)
{
    NSData *c = nvmtl_bsn_kernel_container(p->bsn, l, (int)p->bsn_safe); nvmtl_bsn_facts f;
    if (!c || nvmtl_bsn_stage_facts(c.bytes, c.length, BSN_STAGE_KERNEL, "compute variant", &f)) return VK_ERROR_INITIALIZATION_FAILED;
    const bsn_pipeline_shader_stage_container_info ci = { BSN_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CONTAINER, NULL, c.bytes, c.length };
    VkComputePipelineCreateInfo cpi = { VK_STRUCTURE_TYPE_COMPUTE_PIPELINE_CREATE_INFO, NULL, 0,
        { VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO, &ci, 0, VK_SHADER_STAGE_COMPUTE_BIT, VK_NULL_HANDLE, f.entry, NULL },
        (VkPipelineLayout)p->layout, VK_NULL_HANDLE, -1 };
    return pvkCreateComputePipelines(g_dev, VK_NULL_HANDLE, 1, &cpi, NULL, found);
}
int nvmtl_vk_tg_reject(const uint32_t l[3], const uint32_t *t, const char *kernel, uint32_t lin)
{
    static _Atomic unsigned zero_n, over_n, lin_n;
    if (!l[0] || !l[1] || !l[2] || (t && (!t[0] || !t[1] || !t[2]))) {
        if (!zero_n++) nvlog("dispatch: zero dimension (%s grid %ux%ux%u tg %ux%ux%u) is a silent no-op, as on Apple - first of its kind in this process",
            kernel ? kernel : "-", t ? t[0] : 0, t ? t[1] : 0, t ? t[2] : 0, l[0], l[1], l[2]);
        return 1;
    }
    if (g_state != 1) return 0;
    const uint32_t *w = g_lim.maxComputeWorkGroupSize;
    if (lin && (l[0] > w[0] || l[1] > w[1] || l[2] > w[2]) && (uint64_t)l[0] * l[1] * l[2] <= g_lim.maxComputeWorkGroupInvocations) {
        if (!lin_n++) nvlog("dispatch: %s threadgroup %ux%ux%u runs LINEARIZED as %ux1x1 (SpecId 3) - over the per-dimension limit %ux%ux%u, inside %u invocations",
            kernel ? kernel : "-", l[0], l[1], l[2], l[0] * l[1] * l[2], w[0], w[1], w[2], g_lim.maxComputeWorkGroupInvocations);
        return 0;
    }
    if (l[0] > w[0] || l[1] > w[1] || l[2] > w[2] || (uint64_t)l[0] * l[1] * l[2] > g_lim.maxComputeWorkGroupInvocations) {
        unsigned n = ++over_n;
        if (n <= 16 || !(n & 1023))
            nvlog("dispatch REFUSED: %s threadgroup %ux%ux%u exceeds the hardware limit %ux%ux%u (%u invocations) - launched, QMD CTA_THREAD_DIMENSION2 (8 bits) wraps and SKEDCHECK16 kills the channel (Xid 13); skipped [%u so far]",
                  kernel ? kernel : "-", l[0], l[1], l[2], w[0], w[1], w[2], g_lim.maxComputeWorkGroupInvocations, n);
        return 1;
    }
    return 0;
}
static pthread_mutex_t g_var_lock = PTHREAD_MUTEX_INITIALIZER;
static pthread_mutex_t g_ag_lock = PTHREAD_MUTEX_INITIALIZER;
static nvk_pipeline *nvmtl_align_guard_pick(nvk_cmdbuf *c, nvk_pipeline *p)
{
    if (!p->ag_mask) return p;
    const nvmtl_bindtable *t = (const nvmtl_bindtable *)c->table;
    const uint64_t m = (uint64_t)p->ag_req - 1;
    int bad = -1; uint64_t at = 0;
    for (uint32_t b = 0; b < 32 && b < NVMTL_NBUF; b++) {
        if (!(p->ag_mask & (1u << b))) continue;
        const nvmtl_slot *s = t ? &t->s[0][b] : NULL;
        if (s && s->kind == NVMTL_SLOT_BUF && ((s->address + s->off) & m)) { bad = (int)b; at = s->address + s->off; break; }
    }
    if (bad < 0) return p;
    pthread_mutex_lock(&g_ag_lock);
    nvk_pipeline *sp = (nvk_pipeline *)p->ag_safe;
    if (!sp && (p->ag_src || p->bsn)) {
        sp = calloc(1, sizeof *sp);
        if (sp && (p->bsn ? nvmtl_vk_compute_pipeline_create_bsn(p->bsn, 1, sp) : nvmtl_vk_compute_pipeline_create_g(p->ag_src, p->ag_srcn, 1, sp))) { free(sp); sp = NULL; }
        p->ag_safe = sp;
        nvlog("align guard: buffer %d bound at GPU address %#llx is not %u-aligned - %s", bad, (unsigned long long)at, p->ag_req,
              sp ? "this kernel now runs its SAFE module on such bindings (Apple runs a broken alignment promise exactly)" : "SAFE module FAILED - such dispatches are SKIPPED");
    }
    pthread_mutex_unlock(&g_ag_lock);
    const unsigned long long k = atomic_fetch_add(&g_ag_switched, 1) + 1;
    if (!(k & (k - 1))) nvlog("align guard: %llu dispatch(es) ran a SAFE module (%llu modules guarded)", k, (unsigned long long)atomic_load(&g_ag_guarded));
    return sp;
}
static VkPipeline nvmtl_compute_variant(nvk_pipeline *p, const uint32_t l[3])
{
    if (nvmtl_vk_tg_reject(l, NULL, "(variant)", p->lin)) return VK_NULL_HANDLE;
    if (!p->mod && !p->bsn) return (VkPipeline)p->pipe;
    if (p->bsn && l[0] == 1 && l[1] == 1 && l[2] == 1) return (VkPipeline)p->pipe;   /* built at creation */
    VkPipeline found = VK_NULL_HANDLE;
    pthread_mutex_lock(&g_var_lock);
    for (uint32_t i = 0; i < p->nvar; i++) if (!memcmp(p->var[i].l, l, sizeof p->var[i].l)) { found = (VkPipeline)p->var[i].pipe; break; }
    if (!found) {
        VkResult r;
        if (p->bsn) r = nvmtl_bsn_variant_pipeline(p, l, &found);
        else {
        const uint32_t *wl = g_lim.maxComputeWorkGroupSize;
        uint32_t sd[4] = { l[0], l[1], l[2], (p->lin && (l[0] > wl[0] || l[1] > wl[1] || l[2] > wl[2])) ? 1u : 0u };
        VkSpecializationMapEntry me[4] = { { 0, 0, 4 }, { 1, 4, 4 }, { 2, 8, 4 }, { 3, 12, 4 } };
        VkSpecializationInfo si = { 4, me, 16, sd };
        VkComputePipelineCreateInfo cpi = { VK_STRUCTURE_TYPE_COMPUTE_PIPELINE_CREATE_INFO, NULL, 0,
            { VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO, NULL, 0, VK_SHADER_STAGE_COMPUTE_BIT, (VkShaderModule)p->mod, "main", &si },
            (VkPipelineLayout)p->layout, VK_NULL_HANDLE, -1 };
        r = pvkCreateComputePipelines(g_dev, VK_NULL_HANDLE, 1, &cpi, NULL, &found);
        }
        if (r != VK_SUCCESS) {
            if (found) pvkDestroyPipeline(g_dev, found, NULL);
            nvlog("vk: compute variant %ux%ux%u -> %d — this dispatch is SKIPPED", l[0], l[1], l[2], r); found = VK_NULL_HANDLE;
        }
        else {
            if (p->nvar == p->capvar && p->capvar < NVMTL_NVAR_MAX) {
                uint32_t cap = p->capvar ? p->capvar * 2 : NVMTL_NVAR;
                struct nvmtl_cvar *g = realloc(p->var, cap * sizeof *g);
                if (g) { p->var = g; p->capvar = cap;
                    if (cap > NVMTL_NVAR) nvlog("vk: cvar1 one kernel now has %u threadgroup-size variants (table grown to %u)", p->nvar, cap); }
            }
            if (p->nvar < p->capvar) { memcpy(p->var[p->nvar].l, l, sizeof p->var[p->nvar].l); p->var[p->nvar].pipe = found; p->nvar++; }
            else { static int said; if (!said++) nvlog("vk: one kernel was dispatched with more than %u threadgroup sizes — variants now leak", p->capvar); }
        }
    }
    pthread_mutex_unlock(&g_var_lock);
    return found;
}

int nvmtl_vk_cmd_dispatch_sass(nvk_cmdbuf *c,
                               const void *sass, uint32_t sass_len,
                               uint32_t regs, uint32_t smem, uint32_t barriers, uint32_t nparams,
                               const uint32_t threads[3], const uint32_t tg[3])
{
    static int (*hook)(void *, const void *, uint32_t, uint32_t, uint32_t, uint32_t,
                       const uint64_t *, uint32_t, const uint32_t *, const uint32_t *);
    static int looked;
    uint64_t params[16];
    uint32_t grid[3];

    if (!c || !c->cb || !sass || !sass_len) return -1;
    if (nvmtl_vk_vendor() != 0x10de) return -3;     /* NVIDIA machine code: the caller dispatches the SPIR-V instead */
    if (nparams > 16) { nvlog("sass dispatch: %u parameters is more than 16 — REFUSED", nparams); return -2; }

    if (!looked) {

        const char *path = getenv("NVMTL_NVK_DYLIB");
        void *h = dlopen(path && *path ? path : "/Library/GPUBundles/nvmtl/libvulkan_nouveau.dylib",
                         RTLD_NOW | RTLD_LOCAL);
        looked = 1;
        if (!h) nvlog("sass dispatch: cannot open NVK: %s", dlerror());
        else {
            hook = (int (*)(void *, const void *, uint32_t, uint32_t, uint32_t, uint32_t,
                            const uint64_t *, uint32_t, const uint32_t *, const uint32_t *))
                       dlsym(h, "nvmtl_nvk_dispatch_sass_v1");
            nvlog("sass dispatch: NVK hook %s", hook ? "found" : "MISSING — this NVK predates it");
        }
    }
    if (!hook) return -3;

    for (int d = 0; d < 3; d++) {
        if (!tg[d] || !threads[d]) return -4;
        if (threads[d] % tg[d]) {
            nvlog("sass dispatch: %u threads is not a whole number of %u-wide groups on axis %d — "
                  "REFUSED, the SPIR-V path owns the partial tail", threads[d], tg[d], d);
            return -5;
        }
        grid[d] = threads[d] / tg[d];
    }

    if (!c->table) { nvlog("sass dispatch: no bind table"); return -6; }
    nvmtl_bindtable *t = (nvmtl_bindtable *)c->table;
    for (uint32_t i = 0; i < nparams; i++) {
        nvmtl_slot *s = &t->s[0][i];
        if (s->kind != NVMTL_SLOT_BUF || !s->address) {
            nvlog("sass dispatch: parameter %u wants a buffer at [[buffer(%u)]] and slot kind is %u "
                  "— REFUSED", i, i, s->kind);
            return -7;
        }
        params[i] = s->address + (uint64_t)s->off;
    }

    int rc = hook(c->cb, sass, sass_len, regs, smem, barriers, params, nparams, tg, grid);
    if (rc) { nvlog("sass dispatch: NVK refused it, rc=%d", rc); return -8; }
    if (nvmtl_trace_on())
        nvtrace("SASS DISPATCH %u B, regs %u, %u param(s) | tg %ux%ux%u grid %ux%ux%u | p0 0x%llx",
                sass_len, regs, nparams, tg[0], tg[1], tg[2], grid[0], grid[1], grid[2],
                nparams ? (unsigned long long)params[0] : 0ull);
    return 0;
}

void nvmtl_vk_cmd_dispatch_threads(nvk_cmdbuf *c, nvk_pipeline *p, const uint32_t threads[3], const uint32_t tgIn[3])
{
    uint32_t tg[3], groups[3];
    for (int d = 0; d < 3; d++) { if (!tgIn[d] || !threads[d]) return; tg[d] = tgIn[d]; groups[d] = (threads[d] + tg[d] - 1) / tg[d]; }
    if (!(p = nvmtl_align_guard_pick(c, p))) { c->skipped++; return; }
    VkDescriptorSet s[3] = { nvmtl_snapshot_set_c(c, 0, p), nvmtl_snapshot_set_c(c, 1, p), g_heapSet };
    if (!s[0] || !s[1]) { c->nobind = 1; return; }
    c->nobind = 0;
    int bound = 0;
    for (uint32_t mask = 0; mask < 8; mask++) {
        uint32_t local[3], gc[3], tbase[3] = { 0, 0, 0 }, gbase[3] = { 0, 0, 0 }; int nonempty = 1;
        for (int d = 0; d < 3; d++) {
            uint32_t full = threads[d] / tg[d], tail = threads[d] % tg[d];
            local[d] = tg[d]; gc[d] = 0;
            if (!(mask & (1u << d))) gc[d] = full;
            else if (!tail) nonempty = 0;
            else { local[d] = tail; gc[d] = 1; tbase[d] = full * tg[d]; gbase[d] = full; }
            if (!gc[d]) nonempty = 0;
        }
        if (!nonempty) continue;
        VkPipeline vp = nvmtl_compute_variant(p, local);
        if (!vp) { c->skipped++; continue; }
        pvkCmdBindPipeline(c->cb, VK_PIPELINE_BIND_POINT_COMPUTE, vp);
        nvmtl_crumb_bound(c, p, vp, BSXE_TDR_CRUMB_KIND_COMPUTE, local, NULL);
        if (!bound) { pvkCmdBindDescriptorSets(c->cb, VK_PIPELINE_BIND_POINT_COMPUTE, (VkPipelineLayout)p->layout, 0, g_heapSet ? 3 : 2, s, nvmtl_table_ubo() ? 2 : 0, c->addr_dyn); bound = 1; }
        // Metal allows any group count per axis; Vulkan caps it (NVK: 0x7fffffff x 65535 x 65535, the width of the QMD
        // grid fields). Geekbench's OpenCL Face Detection dispatched past 65535 on y and NAK's nak_fill_qmd aborted the
        // process. Split into chunks and advance thread_base/threadgroup_base, which the translated kernel adds to
        // GlobalInvocationId/WorkgroupId, so every chunk sees the positions of the whole grid.
        uint32_t cap[3];
        for (int d = 0; d < 3; d++) cap[d] = g_lim.maxComputeWorkGroupCount[d] ? g_lim.maxComputeWorkGroupCount[d] : 65535;
        if ((gc[0] > cap[0] || gc[1] > cap[1] || gc[2] > cap[2])) {
            static int said;
            if (!said++) nvlog("vk: dispatch of %ux%ux%u groups exceeds the device's %ux%ux%u — split into chunks",
                               gc[0], gc[1], gc[2], cap[0], cap[1], cap[2]);
        }
        for (uint32_t z = 0; z < gc[2]; z += cap[2])
        for (uint32_t y = 0; y < gc[1]; y += cap[1])
        for (uint32_t x = 0; x < gc[0]; x += cap[0]) {
            uint32_t off[3] = { x, y, z }, n[3];
            for (int d = 0; d < 3; d++) n[d] = gc[d] - off[d] < cap[d] ? gc[d] - off[d] : cap[d];
            uint32_t pc[12] = { threads[0], threads[1], threads[2],
                                tbase[0] + off[0] * local[0], tbase[1] + off[1] * local[1], tbase[2] + off[2] * local[2],
                                gbase[0] + off[0], gbase[1] + off[1], gbase[2] + off[2], groups[0], groups[1], groups[2] };
            pvkCmdPushConstants(c->cb, (VkPipelineLayout)p->layout, VK_SHADER_STAGE_COMPUTE_BIT, 0, NVMTL_DISPATCH_PC_BYTES, pc);
            pvkCmdDispatch(c->cb, n[0], n[1], n[2]);
        }
    }
}
void nvmtl_vk_cmd_dispatch_indirect_tg(nvk_cmdbuf *c, nvk_pipeline *p, nvk_buffer *b, size_t off, const uint32_t tgIn[3])
{
    uint32_t tg[3], g[3] = { 0, 0, 0 };
    for (int d = 0; d < 3; d++) { if (!tgIn[d]) return; tg[d] = tgIn[d]; }
    if (!(p = nvmtl_align_guard_pick(c, p))) { c->skipped++; return; }
    VkPipeline vp = nvmtl_compute_variant(p, tg);
    if (!vp) { c->skipped++; return; }
    VkDescriptorSet s[3] = { nvmtl_snapshot_set_c(c, 0, p), nvmtl_snapshot_set_c(c, 1, p), g_heapSet };
    if (!s[0] || !s[1]) { c->nobind = 1; return; }
    c->nobind = 0;
    if (b->map && off + 12 <= b->size) memcpy(g, (const char *)b->map + off, 12);
    else { static int said; if (!said++) nvlog("vk: indirect dispatch grid is not CPU-visible — a kernel asking [[threads_per_grid]] reads 0"); }
    pvkCmdBindPipeline(c->cb, VK_PIPELINE_BIND_POINT_COMPUTE, vp);
    nvmtl_crumb_bound(c, p, vp, BSXE_TDR_CRUMB_KIND_COMPUTE, tg, NULL);
    pvkCmdBindDescriptorSets(c->cb, VK_PIPELINE_BIND_POINT_COMPUTE, (VkPipelineLayout)p->layout, 0, g_heapSet ? 3 : 2, s, nvmtl_table_ubo() ? 2 : 0, c->addr_dyn);
    uint32_t pc[12] = { g[0] * tg[0], g[1] * tg[1], g[2] * tg[2], 0, 0, 0, 0, 0, 0, g[0], g[1], g[2] };
    pvkCmdPushConstants(c->cb, (VkPipelineLayout)p->layout, VK_SHADER_STAGE_COMPUTE_BIT, 0, NVMTL_DISPATCH_PC_BYTES, pc);
    pvkCmdDispatchIndirect(c->cb, (VkBuffer)b->buf, off);
}
void nvmtl_vk_cmd_dispatch(nvk_cmdbuf *c, nvk_pipeline *p, uint32_t gx, uint32_t gy, uint32_t gz)
{
    pvkCmdBindPipeline(c->cb, VK_PIPELINE_BIND_POINT_COMPUTE, (VkPipeline)p->pipe);
    nvmtl_crumb_bound(c, p, (VkPipeline)p->pipe, BSXE_TDR_CRUMB_KIND_COMPUTE, NULL, NULL);
    VkDescriptorSet s[3] = { nvmtl_snapshot_set_t(c, 0, p->stex_hi[0], p->tbany ? p->tbm[0] : NULL),
                             nvmtl_snapshot_set_t(c, 1, p->stex_hi[1], p->tbany ? p->tbm[1] : NULL), g_heapSet };
    if (!s[0] || !s[1]) { c->nobind = 1; return; }
    c->nobind = 0;
    pvkCmdBindDescriptorSets(c->cb, VK_PIPELINE_BIND_POINT_COMPUTE, (VkPipelineLayout)p->layout, 0, g_heapSet ? 3 : 2, s, nvmtl_table_ubo() ? 2 : 0, c->addr_dyn);
    // This path reads WorkgroupId raw (no base push constants), so it cannot be chunked. Past the device's group
    // count NAK aborts the whole app inside nak_fill_qmd; refuse the one dispatch loudly instead.
    if ((g_lim.maxComputeWorkGroupCount[1] && gy > g_lim.maxComputeWorkGroupCount[1]) ||
        (g_lim.maxComputeWorkGroupCount[2] && gz > g_lim.maxComputeWorkGroupCount[2]) ||
        (g_lim.maxComputeWorkGroupCount[0] && gx > g_lim.maxComputeWorkGroupCount[0])) {
        nvlog("vk: raw dispatch of %ux%ux%u groups exceeds the device limit — SKIPPED", gx, gy, gz);
        c->skipped++; return;
    }
    pvkCmdDispatch(c->cb, gx, gy, gz);
}

int nvmtl_vk_queue_create(nvk_queue *out)
{
    if (nvmtl_vk_init()) return -1;
    memset(out, 0, sizeof *out);
    VkCommandPoolCreateInfo cpci = { VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO, NULL,
        VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT, g_qfam };
    VKCK(nvmtl_opaque_CreateCommandPool(g_dev, &cpci, NULL, &out->pool), "vkCreateCommandPool");
    return 0;
}

static long double nvmtl_tick_delta(uint64_t value, uint64_t anchor, unsigned bits)
{
    uint64_t d = value - anchor;
    if (bits < 64) d &= (1ull << bits) - 1;
    if (d & (1ull << (bits - 1))) {
        uint64_t magnitude = bits == 64 ? (~d + 1) : ((1ull << bits) - d);
        return -(long double)magnitude;
    }
    return (long double)d;
}
void nvmtl_vk_clock_refresh(void)
{
    static int reported;
    if (g_state == 1 && (!pvkGetCalibratedTimestampsEXT || !g_timestamp_bits) && !reported) {
        reported = 1;
        nvlog("vk: no GPU clock: calibrated device timestamps %s, timestampValidBits %u",
              pvkGetCalibratedTimestampsEXT ? "present" : "absent", g_timestamp_bits);
    }
    if (g_state != 1 || !pvkGetCalibratedTimestampsEXT || !g_timestamp_bits) return;
    // The lock only reads and publishes the clock: nvmtl_vk_submit_begin takes it for its snapshot, and a sample's ioctl
    // can take milliseconds (13.2 ms for the first one of a process).
    pthread_mutex_lock(&g_gpu_clock_lock);
    uint64_t now = clock_gettime_nsec_np(CLOCK_UPTIME_RAW);
    const int fresh = g_gpu_clock.valid && now >= g_gpu_clock.uptime_ns && now - g_gpu_clock.uptime_ns < 1000000000ull;
    pthread_mutex_unlock(&g_gpu_clock_lock);
    if (fresh) return;
    nvmtl_gpu_clock best = {0}, previous = {0};
    unsigned advancing = 0;
    int fail_rc = 0; uint64_t fail_trip = 0, fail_deviation = 0; long double fail_drift = 0;
    VkCalibratedTimestampInfoEXT info = { VK_STRUCTURE_TYPE_CALIBRATED_TIMESTAMP_INFO_EXT, NULL, VK_TIME_DOMAIN_DEVICE_EXT };
    // Three consecutive good samples, at most six calls: a slow or uncertain sample is dropped and the run starts again.
    for (unsigned i = 0; i < 6 && advancing < 2; ++i) {
        uint64_t tick = 0, deviation = UINT64_MAX;
        uint64_t before = clock_gettime_nsec_np(CLOCK_UPTIME_RAW);
        VkResult rc = pvkGetCalibratedTimestampsEXT(g_dev, 1, &info, &tick, &deviation);
        uint64_t after = clock_gettime_nsec_np(CLOCK_UPTIME_RAW);
        fail_rc = rc; fail_trip = after - before; fail_deviation = deviation;
        uint64_t error = after >= before ? (after - before + 1) / 2 + deviation : UINT64_MAX;
        if (rc != VK_SUCCESS || after < before || after - before > 2000000ull || deviation > 1000000ull || error > 1000000ull) {
            previous = best = (nvmtl_gpu_clock){0}; advancing = 0; continue;
        }
        nvmtl_gpu_clock sample = { tick, before + (after-before)/2, error,
                                  g_timestamp_bits, g_lim.timestampPeriod, 1 };
        if (previous.valid) {
            long double elapsed = nvmtl_tick_delta(tick, previous.gpu_tick, g_timestamp_bits) * sample.period_ns;
            long double host = (long double)sample.uptime_ns - previous.uptime_ns;
            long double tolerance = (long double)error + previous.uncertainty_ns + 2000;
            fail_drift = elapsed - host;
            if (elapsed <= 0 || fabsl(elapsed - host) > tolerance) { best = (nvmtl_gpu_clock){0}; advancing = 0; }
            else ++advancing;
        }
        previous = sample;
        if (!best.valid || error < best.uncertainty_ns) best = sample;
    }
    pthread_mutex_lock(&g_gpu_clock_lock);
    g_gpu_clock = advancing == 2 ? best : (nvmtl_gpu_clock){0};
    pthread_mutex_unlock(&g_gpu_clock_lock);
    if (advancing != 2 && !reported) {
        reported = 1;
        nvlog("vk: GPU clock calibration rejected after %u consistent samples in 6 calls: last sample rc %d, round trip %llu ns, deviation %llu ns, GPU-minus-host drift %.0f ns; last accepted tick %llu, period %.9g ns, valid bits %u",
              advancing, fail_rc, (unsigned long long)fail_trip, (unsigned long long)fail_deviation, (double)fail_drift,
              (unsigned long long)previous.gpu_tick, (double)g_lim.timestampPeriod, g_timestamp_bits);
    }
}
static nvmtl_gpu_clock nvmtl_clock_snapshot(void)
{
    pthread_mutex_lock(&g_gpu_clock_lock);
    nvmtl_gpu_clock clock = g_gpu_clock;
    pthread_mutex_unlock(&g_gpu_clock_lock);
    return clock;
}
int nvmtl_vk_interval_seconds(const nvmtl_gpu_interval *t, double *start, double *end)
{
    if (start) *start = 0;
    if (end) *end = 0;
    if (!t || !t->valid || !t->clock.valid || !t->clock.valid_bits || t->clock.valid_bits > 64) return -1;
    long double a = (long double)t->clock.uptime_ns +
        nvmtl_tick_delta(t->start_tick, t->clock.gpu_tick, t->clock.valid_bits) * t->clock.period_ns;
    long double b = (long double)t->clock.uptime_ns +
        nvmtl_tick_delta(t->end_tick, t->clock.gpu_tick, t->clock.valid_bits) * t->clock.period_ns;
    long double error = t->clock.uncertainty_ns;
    if (!isfinite(a) || !isfinite(b) || a <= 0 || b < a) return -1;
    const long double lo = (long double)t->host_before_ns - error, hi = (long double)t->host_after_ns + error, dur = b - a;
    if (a < lo || b > hi) {
        if (dur > hi - lo) return -1;
        if (b > hi) { b = hi; a = b - dur; }
        if (a < lo) { a = lo; b = a + dur; }
    }
    if (start) *start = (double)(a / 1e9L);
    if (end) *end = (double)(b / 1e9L);
    return 0;
}
#define NVMTL_TSPOOL_MAX 256
static VkQueryPool g_tspool[NVMTL_TSPOOL_MAX]; static unsigned g_ntspool; static pthread_mutex_t g_tspool_lock = PTHREAD_MUTEX_INITIALIZER;
static unsigned nvmtl_tspool_cap(void) {
    static int cap = -1;
    if (cap < 0) { const char *e = getenv("NVMTL_TSPOOL_KEEP"); int v = e ? atoi(e) : NVMTL_TSPOOL_MAX;
        cap = v < 0 ? 0 : v > NVMTL_TSPOOL_MAX ? NVMTL_TSPOOL_MAX : v;
        nvlog("vk: timing query pools recycled (keep <= %d, NVMTL_TSPOOL_KEEP=%s) - one mapped allocation per pool, not per command buffer", cap, e ? e : "unset"); }
    return (unsigned)cap;
}
static VkQueryPool nvmtl_tspool_pop(void) {
    VkQueryPool q = VK_NULL_HANDLE;
    if (!nvmtl_tspool_cap()) return q;
    pthread_mutex_lock(&g_tspool_lock); if (g_ntspool) q = g_tspool[--g_ntspool]; pthread_mutex_unlock(&g_tspool_lock);
    return q;
}
static void nvmtl_tspool_push(VkQueryPool q) {
    int kept = 0;
    pthread_mutex_lock(&g_tspool_lock);
    if (g_ntspool < nvmtl_tspool_cap()) { g_tspool[g_ntspool++] = q; kept = 1; }
    pthread_mutex_unlock(&g_tspool_lock);
    if (!kept) pvkDestroyQueryPool(g_dev, q, NULL);
}
int nvmtl_vk_cmd_begin(nvk_queue *q, nvk_cmdbuf *out)
{
    (void)q;
    if (nvmtl_vk_init()) return -1;
    if (g_empty_on) nvmtl_empty_poll();   /* #667 */
    const uint64_t b0 = nvmtl_perf_now();
    memset(out, 0, sizeof *out);
    VkCommandPool pool = nvmtl_keep_pool_pop();
    VkCommandPoolCreateInfo cpci = { VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO, NULL,
        VK_COMMAND_POOL_CREATE_TRANSIENT_BIT, g_qfam };
    VkResult result = pool != VK_NULL_HANDLE ? VK_SUCCESS : pvkCreateCommandPool(g_dev, &cpci, NULL, &pool);
    if (result != VK_SUCCESS) { nvlog("vk: recording pool creation -> %d", result); return -1; }
    out->pool = pool;
    VkCommandBufferAllocateInfo ai = { VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO, NULL, pool,
        VK_COMMAND_BUFFER_LEVEL_PRIMARY, 1 };
    result = nvmtl_opaque_AllocateCommandBuffers(g_dev, &ai, &out->cb);
    if (result != VK_SUCCESS) { pvkDestroyCommandPool(g_dev, pool, NULL); memset(out, 0, sizeof *out); return -1; }
    VkCommandBufferBeginInfo bi = { VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO, NULL,
        VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT, NULL };
    result = pvkBeginCommandBuffer(out->cb, &bi);
    if (result != VK_SUCCESS) { pvkDestroyCommandPool(g_dev, pool, NULL); memset(out, 0, sizeof *out); return -1; }
    if (pvkGetCalibratedTimestampsEXT && g_timestamp_bits) {
        VkQueryPoolCreateInfo qi = { VK_STRUCTURE_TYPE_QUERY_POOL_CREATE_INFO, NULL, 0, VK_QUERY_TYPE_TIMESTAMP, 2, 0 };
        VkQueryPool timing = nvmtl_tspool_pop();
        if (timing != VK_NULL_HANDLE || pvkCreateQueryPool(g_dev, &qi, NULL, &timing) == VK_SUCCESS) {
            out->timing_pool = timing;
            pvkCmdResetQueryPool(out->cb, timing, 0, 2);
            pvkCmdWriteTimestamp(out->cb, VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, timing, 0);
        }
    }
    if (g_crumb) {   /* #731: the GPU writes this buffer's number when it starts it */
        out->crumb_seq = nvmtl_crumb_next(&g_crumb_seq);
        pvkCmdWriteBufferMarkerAMD(out->cb, VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, g_crumb_buf,
                                   offsetof(struct bsxe_tdr_crumb, started), out->crumb_seq);
    }
    g_cmd_begun++;
    nvmtl_perf_note(NVP_BEGIN, b0, 0);
    return 0;
}

static pthread_mutex_t g_rpv_lock = PTHREAD_MUTEX_INITIALIZER;
static void *nvmtl_rp_variant(nvk_pipeline *p, uint32_t load)
{
    uint32_t cf[NVMTL_NCOL], rmask, ncol = nvmtl_rt_shape(p, cf, &rmask), keep = 0;
    for (uint32_t i = 0; i < ncol; i++) if (cf[i]) keep |= NVMTL_LOAD_COLOUR(i);
    if (p->has_depth) keep |= NVMTL_LOAD_DEPTH | (p->has_stencil ? NVMTL_LOAD_STENCIL : 0u);
    load &= keep;
    {
        static uint32_t seenmrt, seenany;
        if (ncol >= 2 && !(__atomic_fetch_or(&seenmrt, 1u << ncol, __ATOMIC_RELAXED) & (1u << ncol)))
            nvlog("vk: apps2 MRT PASS: %u colour slots (load 0x%x of 0x%x possible, depth %d, stencil %u, samples %u, resolve 0x%x)",
                  ncol, load, keep, p->has_depth, p->has_stencil, p->samples, rmask);
        if (!__atomic_fetch_or(&seenany, 1u, __ATOMIC_RELAXED))
            nvlog("vk: apps2 pass-shape instrument LIVE (first pass: %u colour slot(s), depth %d) — a run with no "
                  "'MRT PASS' line above therefore MEASURED that every render pass in this process had one colour slot",
                  ncol, p->has_depth);
    }
    if (!load) return p->rp;
    pthread_mutex_lock(&g_rpv_lock);
    int legacy = load < 4u; void *rp = legacy ? p->rpv[load] : NULL;
    for (uint32_t i = 0; !legacy && i < p->nrpx; i++) if (p->rpxk[i] == load) { rp = p->rpx[i]; break; }
    if (!rp && !legacy && p->nrpx >= p->crpx && p->crpx < NVMTL_RPX_MAX) {
        uint32_t cap = p->crpx ? p->crpx * 2u : NVMTL_RPX_GROW;
        if (cap > NVMTL_RPX_MAX) cap = NVMTL_RPX_MAX;
        void **gx = (void **)realloc(p->rpx, cap * sizeof *gx);
        if (gx) { p->rpx = gx; uint32_t *gk = (uint32_t *)realloc(p->rpxk, cap * sizeof *gk); if (gk) { p->rpxk = gk; p->crpx = cap; } }
    }
    if (!rp && !legacy && p->nrpx >= p->crpx)
        nvlog("vk: apps2 load variant 0x%x on pipeline %p: rpx holds %u of a DERIVED ceiling of %u and did not grow — "
              "THIS PASS CLEARS INSTEAD OF LOADING and the attachment's previous contents are LOST",
              load, (void *)p, p->crpx, NVMTL_RPX_MAX);
    else if (!rp) {
        VkRenderPass made = VK_NULL_HANDLE;
        VkResult r = nvmtl_make_render_pass(p, load, &made);
        if (r == VK_SUCCESS && legacy) { rp = p->rpv[load] = (void *)made; nvlog("vk: G11 load-action render pass variant %u made (%u colour slot(s), colour %s, depth %s)", load, ncol, (load & 1u) ? "LOAD" : "clear", (load & 2u) ? "LOAD" : "clear"); }
        else if (r == VK_SUCCESS) { rp = (void *)made; p->rpxk[p->nrpx] = load; p->rpx[p->nrpx++] = rp;
            nvlog("vk: apps2 load variant 0x%x made (%u colour slot(s), stencil %s)", load, ncol, (load & NVMTL_LOAD_STENCIL) ? "LOAD" : "clear"); }
        else if (legacy) nvlog("vk: G11 vkCreateRenderPass(variant %u) -> %d — this pass CLEARS instead of loading", load, r);
        else nvlog("vk: apps2 vkCreateRenderPass(variant 0x%x) -> %d — this pass CLEARS instead of loading", load, r);
    }
    pthread_mutex_unlock(&g_rpv_lock);
    return rp;
}

int nvmtl_vk_cmd_begin_render_ex(nvk_cmdbuf *c, nvk_image *img, nvk_pipeline *p, const float clear[4], uint32_t load)
{ return nvmtl_vk_cmd_begin_render_ms(c, img, p, clear, load, NULL); }
static void nvmtl_clear_colour(VkClearColorValue *cv, uint32_t fmt, const float c[4])
{
    int kind = 0; double lo = 0, hi[4] = { 0, 0, 0, 0 }, m = 0;
    switch (fmt) {
        case VK_FORMAT_R8_UINT: case VK_FORMAT_R8G8_UINT: case VK_FORMAT_R8G8B8A8_UINT: case VK_FORMAT_B8G8R8A8_UINT: kind = 1; m = 255; break;
        case VK_FORMAT_R16_UINT: case VK_FORMAT_R16G16_UINT: case VK_FORMAT_R16G16B16A16_UINT: kind = 1; m = 65535; break;
        case VK_FORMAT_R32_UINT: case VK_FORMAT_R32G32_UINT: case VK_FORMAT_R32G32B32A32_UINT: kind = 1; m = 4294967295.0; break;
        case VK_FORMAT_A2B10G10R10_UINT_PACK32: case VK_FORMAT_A2R10G10B10_UINT_PACK32: kind = 1; m = -1; break;
        case VK_FORMAT_R8_SINT: case VK_FORMAT_R8G8_SINT: case VK_FORMAT_R8G8B8A8_SINT: kind = 2; m = 127; break;
        case VK_FORMAT_R16_SINT: case VK_FORMAT_R16G16_SINT: case VK_FORMAT_R16G16B16A16_SINT: kind = 2; m = 32767; break;
        case VK_FORMAT_R32_SINT: case VK_FORMAT_R32G32_SINT: case VK_FORMAT_R32G32B32A32_SINT: kind = 2; m = 2147483647.0; break;
        default: memcpy(cv->float32, c, 4 * sizeof(float)); return;
    }
    for (int i = 0; i < 4; i++) hi[i] = m < 0 ? (i == 3 ? 3 : 1023) : m;
    for (int i = 0; i < 4; i++) {
        double v = c[i];
        if (kind == 1) { lo = 0; v = v < lo ? lo : v > hi[i] ? hi[i] : v; cv->uint32[i] = (uint32_t)v; }
        else { lo = -hi[i] - 1; v = v < lo ? lo : v > hi[i] ? hi[i] : v; cv->int32[i] = (int32_t)v; }
    }
}

// nvk_image stores one layout. When siblings have a different resting layout, transition the
// whole image from its tracked layout and restrict only the clear to the Metal view.
static void nvmtl_clear_colour_range(nvk_cmdbuf *c, nvk_image *img, VkImageSubresourceRange view,
                                     const float clear[4], VkAccessFlags src_access, VkPipelineStageFlags src_stage,
                                     VkAccessFlags dst_access, VkPipelineStageFlags dst_stage)
{
    VkImageMemoryBarrier b = { VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER, NULL, src_access, VK_ACCESS_TRANSFER_WRITE_BIT,
        VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_QUEUE_FAMILY_IGNORED, VK_QUEUE_FAMILY_IGNORED,
        (VkImage)img->img, view };
    if (img->layout != NVMTL_COLOUR_REST && (img->mips > 1 || img->layers > 1)) {
        b.oldLayout = (VkImageLayout)img->layout;
        dst_access = NVMTL_RP_DST_ACCESS;
        dst_stage = VK_PIPELINE_STAGE_ALL_COMMANDS_BIT;
        b.subresourceRange = (VkImageSubresourceRange){ VK_IMAGE_ASPECT_COLOR_BIT, 0, VK_REMAINING_MIP_LEVELS,
                                                        0, VK_REMAINING_ARRAY_LAYERS };
    }
    pvkCmdPipelineBarrier(c->cb, src_stage, VK_PIPELINE_STAGE_TRANSFER_BIT, 0, 0, NULL, 0, NULL, 1, &b);
    VkClearColorValue cv;
    nvmtl_clear_colour(&cv, img->fmt, clear);
    pvkCmdClearColorImage(c->cb, (VkImage)img->img, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, &cv, 1, &view);
    b.srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
    b.dstAccessMask = dst_access;
    b.oldLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
    b.newLayout = NVMTL_COLOUR_REST;
    pvkCmdPipelineBarrier(c->cb, VK_PIPELINE_STAGE_TRANSFER_BIT, dst_stage, 0, 0, NULL, 0, NULL, 1, &b);
    img->layout = NVMTL_COLOUR_REST;
}

static void nvmtl_private_depth_layout(nvk_cmdbuf *, nvk_image *, VkImageLayout);
static void img_to(nvk_cmdbuf *c, nvk_image *img, VkImageLayout to,
                   VkAccessFlags srcA, VkAccessFlags dstA, VkPipelineStageFlags srcS, VkPipelineStageFlags dstS);
static VkQueryPool nvmtl_pt_pool_pop(void);   /* #920, with the pass timer below */
int nvmtl_vk_cmd_begin_pass(nvk_cmdbuf *c, const nvk_pass *ps, nvk_pipeline *p)
{
    if (!p->rp || !ps->w || !ps->h) { nvlog("begin_render: apps2 no render pass or a %ux%u pass — pass REFUSED", ps->w, ps->h); return -1; }
    nvmtl_sample_pattern pattern = ps->sample_pattern;
    if (!pattern.count && nvmtl_sample_default(p->samples > 1 ? p->samples : 1, &pattern)) return -1;
    if (!nvmtl_sample_pattern_valid(&pattern) || pattern.count != (p->samples > 1 ? p->samples : 1)) {
        nvlog("sample positions: count/pattern incompatible with render pipeline"); return -1;
    }
    if (nvmtl_sample_pattern_quantize(&pattern, &pattern)) return -1;
    if (ps->sample_pattern.count && !g_sample_locations) {
        /* No programmable-position backend: the pass draws at the standard positions. A pass asking for exactly those
           (what getDefaultSamplePositions returns) is plain MSAA. Any other pattern is drawn at the standard positions
           too, said once, instead of refusing the pass: refusing it left Chess's 4x MSAA passes black. */
        nvmtl_sample_pattern std;
        int same = !nvmtl_sample_default(pattern.count, &std) && !nvmtl_sample_pattern_quantize(&std, &std) &&
                   !memcmp(std.position, pattern.position, pattern.count * sizeof pattern.position[0]);
        static int said;
        if (!same && said++ < 4) nvlog("sample positions: backend unavailable; custom %u-sample pattern drawn at the standard positions", pattern.count);
    }
    uint32_t cf[NVMTL_NCOL], rmask, ncol = nvmtl_rt_shape(p, cf, &rmask);
    unsigned feedback = 0;
    for (uint32_t i = 0; i < ncol; i++) {
        if (!cf[i]) continue;
        nvk_image *img = ps->col[i], *resolve = ps->res[i];
        if (!img || !ps->colview[i]) { nvlog("begin_render: apps2 the pipeline draws colour attachment %u and the pass has no texture there — pass REFUSED", i); return -1; }
        const int fb = nvmtl_feedback_pass(g_coverage_feedback, (VkFormat)cf[i], p->samples, img->usage);
        if (fb < 0) { nvlog("begin_render: color attachment lacks feedback usage (pass format %u, image format %u, usage 0x%x)", cf[i], img->fmt, img->usage); return -1; }
        if (fb) feedback = 1;
        if (p->samples > 1) {
            if (img->samples != p->samples) { nvlog("begin_render: pipeline has %u samples but the colour target has %u — pass REFUSED", p->samples, img->samples); return -1; }
            if ((rmask & (1u << i)) && resolve && (resolve->samples > 1 || ps->resw[i] != ps->colw[i] || ps->resh[i] != ps->colh[i])) { nvlog("begin_render: resolve texture must be 1-sample and the same size — pass REFUSED"); return -1; }
        } else if (img->samples > 1) { nvlog("begin_render: a 1-sample pipeline on a %u-sample target — pass REFUSED", img->samples); return -1; }
        // The render pass is built in the pipeline's format and the attachment view is in the texture's: Vulkan's render
        // pass begin asserts they are equal, and that assert aborted the app (1.13 crash report, iOS Simulator). WAS a
        // census line only. The pass is refused instead, like the sample-count mismatches above.
        if ((ps->colfmt[i] ? ps->colfmt[i] : img->fmt) != cf[i]) { static int said; if (said++ < 4) nvlog("begin_render: colour %u: the pipeline's format %u draws into a format-%u attachment - pass REFUSED", i, cf[i], ps->colfmt[i] ? ps->colfmt[i] : img->fmt); return -1; }
    }
    if (p->has_depth && !ps->dsview) { nvlog("begin_render: pipeline has a depth attachment but the encoder has no depth texture — pass REFUSED"); return -1; }
    if (p->has_depth && ps->ds) {
        uint32_t ds_s = ps->ds->samples > 1 ? ps->ds->samples : 1u, p_s = p->samples > 1 ? p->samples : 1u;
        if (ds_s != p_s) { nvlog("begin_render: apps2 pipeline has %u samples but the depth target has %u — pass REFUSED", p_s, ds_s); return -1; }
        if (ps->ds->fmt != p->dfmt) { static int said; if (said++ < 4) nvlog("begin_render: apps2 depth: the pipeline's format %u on a format-%u texture (census)", p->dfmt, ps->ds->fmt); }
    }
    nvk_pass full;
    /* #123 fix 2: the Vulkan render area and framebuffer extent. Metal's Clear load action clears the whole
       attachment, not the render area. When every attachment the pass draws has the same size, larger than the render
       area, and each either Clears (whole, as below) or Loads, the render pass itself covers the whole attachment: its
       CLEAR loadOp then clears exactly what the vkCmdClearColorImage below would, and LOAD/STORE outside the area
       writes back what is there. Draws stay inside the Metal area: the default scissor is that area and
       nvmtl_vk_cmd_set_scissor clamps to it (clip_w/clip_h). Single-sample colour-only passes, feedback-loop ones
       included: B8G8R8A8_UNORM is a coverage-feedback format (nvmtl_coverage_feedback_format), so excluding them left
       out every WindowServer pass (clear_rp 0 on the Surface); the loadOp clear and the area do not depend on the
       attachment's layout. */
    uint32_t fbw = ps->w, fbh = ps->h;
    c->clip_w = c->clip_h = 0;
    if ((g_opt & NVMTL_OPT_WIDE_CLEAR) && !c->in_rp && p->samples <= 1 && !p->has_depth) {
        uint32_t ew = 0, eh = 0; int ok = 1, clears = 0;
        for (uint32_t i = 0; ok && i < ncol; i++) {
            if (!cf[i]) continue;
            if (!ew) { ew = ps->colw[i]; eh = ps->colh[i]; }
            if (ps->colw[i] != ew || ps->colh[i] != eh) ok = 0;
            else if (!(ps->load & NVMTL_LOAD_COLOUR(i))) {
                if (ps->col[i]->mtl_type == 7 || (ps->colfmt[i] && ps->colfmt[i] != ps->col[i]->fmt)) ok = 0;
                else clears = 1;
            }
        }
        if (ok && clears && (ew > ps->w || eh > ps->h)) {
            fbw = ew; fbh = eh; c->clip_w = ps->w; c->clip_h = ps->h;
            nvmtl_vk_op_note(NVMTL_OC_CLEAR_RP);
            static int said; if (said++ < 4) nvlog("begin_render: %ux%u render area on %ux%u Clear attachments - the render pass covers them whole (#123)", ps->w, ps->h, ew, eh);
        }
    }
    {
        uint32_t add = 0;
        const uint32_t nl = ps->layers > 1 ? ps->layers : 1u;
        /* #123 fix 2: the clear's first scope is every stage that can read or write a colour image, not ALL_COMMANDS */
        const int wide = (g_opt & NVMTL_OPT_WIDE_CLEAR) != 0;
        const VkPipelineStageFlags s0 = !wide ? VK_PIPELINE_STAGE_ALL_COMMANDS_BIT
            : VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT | VK_PIPELINE_STAGE_VERTEX_SHADER_BIT | VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT |
              VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT | VK_PIPELINE_STAGE_TRANSFER_BIT |
              (g_tess ? VK_PIPELINE_STAGE_TESSELLATION_CONTROL_SHADER_BIT | VK_PIPELINE_STAGE_TESSELLATION_EVALUATION_SHADER_BIT : 0);
        const VkAccessFlags a0 = !wide ? VK_ACCESS_MEMORY_WRITE_BIT
            : VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT | VK_ACCESS_SHADER_WRITE_BIT | VK_ACCESS_TRANSFER_WRITE_BIT;
        for (uint32_t i = 0; fbw == ps->w && fbh == ps->h && i < ncol; i++) {
            nvk_image *img = ps->col[i];
            if (!cf[i] || !img || (ps->load & NVMTL_LOAD_COLOUR(i)) || (ps->colw[i] <= ps->w && ps->colh[i] <= ps->h)) continue;
            if (c->in_rp || img->mtl_type == 7 || (ps->colfmt[i] && ps->colfmt[i] != img->fmt)) {
                static int said; if (said++ < 4) nvlog("begin_render: fullclear colour %u (%ux%u) is larger than the %ux%u render area but is a %s — only the area is cleared",
                    i, ps->colw[i], ps->colh[i], ps->w, ps->h, c->in_rp ? "pass in progress" : img->mtl_type == 7 ? "3D slice" : "format view");
                continue;
            }
            // This transfer clears one view. Other subresources of a reused allocation still need their first-use zero.
            if (img->park_dirty && !nvmtl_tex_park_single_subresource(img->mips, img->layers, img->mtl_type))
                nvmtl_vk_tex_park_use(c, img);
            VkImageSubresourceRange r = { VK_IMAGE_ASPECT_COLOR_BIT, ps->col_level[i], 1, ps->col_layer[i], nl };
            nvmtl_vk_op_note(NVMTL_OC_CLEAR_IMG);
            nvmtl_clear_colour_range(c, img, r, ps->clear[i], a0, s0,
                                     VK_ACCESS_COLOR_ATTACHMENT_READ_BIT | VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT,
                                     VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT);
            if (img->park_dirty && bs_encode_active()) c->park_clear_folded++;
            img->park_dirty = 0;
            add |= NVMTL_LOAD_COLOUR(i);
        }
        if (p->has_depth && ps->ds && !c->in_rp) {
            nvk_image *d = ps->ds;
            const uint32_t dw = (d->w >> ps->ds_level) ? (d->w >> ps->ds_level) : 1u, dh = (d->h >> ps->ds_level) ? (d->h >> ps->ds_level) : 1u;
            const int dl = (ps->load & NVMTL_LOAD_DEPTH) != 0, sl = p->has_stencil ? (ps->load & NVMTL_LOAD_STENCIL) != 0 : dl;
            VkImageAspectFlags all = nvmtl_copy_aspect(d), clr = 0;
            if (d->fmt == VK_FORMAT_D16_UNORM_S8_UINT || d->fmt == VK_FORMAT_D24_UNORM_S8_UINT || d->fmt == VK_FORMAT_D32_SFLOAT_S8_UINT)
                all |= VK_IMAGE_ASPECT_STENCIL_BIT;
            if (!dl && (all & VK_IMAGE_ASPECT_DEPTH_BIT)) clr |= VK_IMAGE_ASPECT_DEPTH_BIT;
            if (p->has_stencil && !sl && (all & VK_IMAGE_ASPECT_STENCIL_BIT)) clr |= VK_IMAGE_ASPECT_STENCIL_BIT;
            if (clr && (dw > ps->w || dh > ps->h)) {
                VkImageSubresourceRange r = { all, ps->ds_level, 1, ps->ds_layer, nl };
                VkImageMemoryBarrier b0 = { VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER, NULL, VK_ACCESS_MEMORY_WRITE_BIT, VK_ACCESS_TRANSFER_WRITE_BIT,
                    clr == all ? VK_IMAGE_LAYOUT_UNDEFINED : (VkImageLayout)d->layout, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
                    VK_QUEUE_FAMILY_IGNORED, VK_QUEUE_FAMILY_IGNORED, (VkImage)d->img, r };
                pvkCmdPipelineBarrier(c->cb, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT, 0, 0, NULL, 0, NULL, 1, &b0);
                VkClearDepthStencilValue dv = { ps->clear_depth, ps->clear_stencil };
                VkImageSubresourceRange rc = r; rc.aspectMask = clr;
                pvkCmdClearDepthStencilImage(c->cb, (VkImage)d->img, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, &dv, 1, &rc);
                VkImageMemoryBarrier b1 = { VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER, NULL, VK_ACCESS_TRANSFER_WRITE_BIT,
                    VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_READ_BIT | VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT,
                    VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL,
                    VK_QUEUE_FAMILY_IGNORED, VK_QUEUE_FAMILY_IGNORED, (VkImage)d->img, r };
                pvkCmdPipelineBarrier(c->cb, VK_PIPELINE_STAGE_TRANSFER_BIT,
                    VK_PIPELINE_STAGE_EARLY_FRAGMENT_TESTS_BIT | VK_PIPELINE_STAGE_LATE_FRAGMENT_TESTS_BIT, 0, 0, NULL, 0, NULL, 1, &b1);
                d->layout = VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL;
                add |= ((clr & VK_IMAGE_ASPECT_DEPTH_BIT) ? NVMTL_LOAD_DEPTH : 0u) | ((clr & VK_IMAGE_ASPECT_STENCIL_BIT) ? NVMTL_LOAD_STENCIL : 0u);
                if (!p->has_stencil) add |= NVMTL_LOAD_STENCIL;
            }
        }
        if (add) {
            static int said; if (said++ < 8) nvlog("begin_render: fullclear %ux%u render area — Clear attachments 0x%x are larger and were cleared WHOLE, as Apple and AMD do",
                                                   ps->w, ps->h, add);
            full = *ps; full.load |= add; ps = &full;
        }
    }
    // ANV CmdBeginRendering clears the Vulkan render area. Draw scissors can cover a smaller Metal area.
    // Keep the first-use mark until the loadOp is recorded, since framebuffer creation can still fail.
    nvk_pass unparked;
    uint32_t park_loadop = 0;
    uint32_t prm = 0;
    for (uint32_t i = 0; p->samples > 1 && i < ncol; i++) if (cf[i] && (rmask & (1u << i)) && ps->res[i] && ps->resview[i]) prm |= 1u << i;
    for (uint32_t i = 0; i < ncol; i++) {
        nvk_image *res = ps->res[i];
        if ((prm & (1u << i)) && res->park_dirty &&
            nvmtl_tex_park_pass_rule(res->mips, res->layers, res->mtl_type, ps->resw[i], ps->resh[i],
                                     ps->w, ps->h, 0) == NVMTL_TEX_PARK_PASS_CLEAR_FIRST)
            nvmtl_vk_tex_park_use(c, res);
        nvk_image *img = ps->col[i];
        if (!img || !img->park_dirty) continue;
        const uint32_t bit = NVMTL_LOAD_COLOUR(i);
        const int rule = nvmtl_tex_park_pass_rule(img->mips, img->layers, img->mtl_type,
                ps->colw[i], ps->colh[i], fbw, fbh, (ps->load & bit) != 0);
        if (!cf[i] || rule == NVMTL_TEX_PARK_PASS_CLEAR_FIRST) {
            nvmtl_vk_tex_park_use(c, img);
            continue;
        }
        park_loadop |= bit;
        if (rule == NVMTL_TEX_PARK_PASS_LOAD_AS_CLEAR) {
            if (ps != &unparked) { unparked = *ps; ps = &unparked; }
            unparked.load &= ~bit;
            memset(unparked.clear[i], 0, sizeof unparked.clear[i]);
        }
    }
    for (uint32_t i = 0; i < NVMTL_NCOL; i++) {
        nvk_image *img = ps->col[i];
        if (!img || (i < ncol && cf[i]) || (ps->load & NVMTL_LOAD_COLOUR(i))) continue;
        if (ps->colview[i] == img->view && img->samples <= 1) { if (nvmtl_vk_cmd_clear_image(c, img, ps->clear[i])) nvlog("begin_render: apps2 colour %u clear FAILED", i); }
        else { static int said; if (said++ < 4) nvlog("begin_render: apps2 colour %u is not drawn by this pipeline and is a level/slice/multisample view — its Clear is NOT applied", i); }
    }
    if (p->has_depth && ps->ds && ps->ds->samples > 1 && g_sample_locations &&
        (ps->load & (NVMTL_LOAD_DEPTH | NVMTL_LOAD_STENCIL)))
        nvmtl_private_depth_layout(c, ps->ds, VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL);
    else if (p->has_depth && ps->ds && ((ps->load & NVMTL_LOAD_DEPTH) || (p->has_stencil && (ps->load & NVMTL_LOAD_STENCIL))) &&
             ps->ds->layout != VK_IMAGE_LAYOUT_UNDEFINED && ps->ds->layout != VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL)
        /* #124: a loading pass's render pass starts the depth attachment in DEPTH_STENCIL_ATTACHMENT_OPTIMAL; a sampled
           depth target rests in SHADER_READ_ONLY_OPTIMAL after its last pass (nvmtl_vk_cmd_end_render) */
        img_to(c, ps->ds, VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL, VK_ACCESS_SHADER_READ_BIT,
               VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_READ_BIT | VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT,
               VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, VK_PIPELINE_STAGE_EARLY_FRAGMENT_TESTS_BIT | VK_PIPELINE_STAGE_LATE_FRAGMENT_TESTS_BIT);
    // Render pass transitions cover only the attachment subresource (Mesa transition_attachment).
    // Sibling mips and array layers must share its final layout for whole-image barriers after the pass.
    // A partial resolve or clear must also preserve pixels outside the render area and other 3D slices.
    uint32_t keep_col = 0, keep_res = 0;
    for (uint32_t i = 0; i < ncol; i++) {
        if (!cf[i]) continue;
        nvk_image *img = ps->col[i];
        const uint32_t bit = 1u << i;
        const int load = (ps->load & NVMTL_LOAD_COLOUR(i)) != 0;
        if (!load && (img->mtl_type == 7 || ps->colw[i] > fbw || ps->colh[i] > fbh)) keep_col |= bit;
        if (load || (keep_col & bit) || img->mips > 1 || img->layers > 1)
            img_to(c, img, NVMTL_COLOUR_REST, NVMTL_RP_SRC_ACCESS, NVMTL_RP_DST_ACCESS,
                   VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT);
        if (!(prm & bit)) continue;
        nvk_image *res = ps->res[i];
        if (res->mtl_type == 7 || ps->resw[i] > fbw || ps->resh[i] > fbh) keep_res |= bit;
        if ((keep_res & bit) || res->mips > 1 || res->layers > 1)
            img_to(c, res, NVMTL_COLOUR_REST, NVMTL_RP_SRC_ACCESS, NVMTL_RP_DST_ACCESS,
                   VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT);
    }
    VkImageView views[2 * NVMTL_NCOL + 2]; uint32_t nviews = 0;
    const int dres = p->samples > 1 && p->has_depth && ps->dres && ps->dresview && (ps->dresmode || ps->sresmode);
    void *rpShape = NULL;
    if (keep_col || keep_res || (p->samples > 1 && (prm != (rmask & ((1u << ncol) - 1u)) || dres))) {
        rpShape = nvmtl_rp_shape_variant(p, ps->load, prm, keep_col, keep_res, dres ? ps->dresmode : 0, dres ? ps->sresmode : 0);
        if (!rpShape) { nvlog("begin_render: par1 no resolve-shape render pass — pass REFUSED"); return -1; }
        static int said; if (said++ < 8) nvlog("begin_render: par1 %u-sample pass resolves colour 0x%x of 0x%x%s", p->samples, prm, rmask, dres ? " + depth/stencil" : "");
    }
    for (uint32_t i = 0; i < ncol; i++) {
        if (!cf[i]) continue;
        views[nviews++] = (VkImageView)ps->colview[i];
    }
    if (p->has_depth) { views[nviews++] = (VkImageView)ps->dsview; if (ps->ds) ps->ds->layout = VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL; }
    c->pass_ds[0] = p->has_depth ? ps->ds : NULL;
    for (uint32_t i = 0; p->samples > 1 && i < ncol; i++) {
        if (!cf[i] || !(prm & (1u << i))) continue;
        views[nviews++] = (VkImageView)ps->resview[i];
    }
    if (dres) { views[nviews++] = (VkImageView)ps->dresview; if (ps->dres) ps->dres->layout = VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL; }
    c->pass_ds[1] = dres ? ps->dres : NULL;
    VkFramebufferCreateInfo fci = { VK_STRUCTURE_TYPE_FRAMEBUFFER_CREATE_INFO, NULL, 0, rpShape ? (VkRenderPass)rpShape : p->rp,
        nviews, views, fbw, fbh, ps->layers > 1 ? ps->layers : 1 };
    VkFramebuffer fb = VK_NULL_HANDLE, retire = VK_NULL_HANDLE;   /* retire: kept by c, destroyed when c retires */
    /* #123 fix 2: the framebuffer for this render pass, these views and this extent, made once (nvmtl_fb_cache.h) */
    /* Keyed by the pipeline's attachment shape, not its own render pass handle (nvmtl_fb_cache.h): every pipeline
       has a render pass of its own (nvmtl_make_render_pass, built from that shape alone), and the pipeline that opens
       a target's pass changes from frame to frame, so a handle key missed for the same views and extent. */
    nvmtl_fbc_key key;
    const int cached = (g_opt & NVMTL_OPT_FB_CACHE) &&
        nvmtl_fbc_key_make(&key, rpShape, ncol, cf, rmask, p->has_depth ? (p->dfmt ? p->dfmt : (uint32_t)VK_FORMAT_D32_SFLOAT) : 0u,
                           p->has_depth ? p->has_stencil : 0u, p->samples, (const void *const *)views, nviews, fbw, fbh, fci.layers);
    if (cached) {
        pthread_mutex_lock(&g_fbc_lock);
        fb = (VkFramebuffer)nvmtl_fbc_find(&g_fbc, &key);
        if (!fb) {   /* why it missed: a view made for this command buffer alone, else what the cache holds */
            int pview = 0;
            for (uint32_t i = 0; !pview && i < nviews; i++)
                for (unsigned j = c->nrv; !pview && j-- > 0; ) pview = c->rvs[j] == (void *)views[i];
            const int why = nvmtl_fbc_miss_reason(&g_fbc, &key);
            nvmtl_vk_op_note(pview ? NVMTL_OC_FB_MISS_PVIEW : why == NVMTL_FBC_MISS_EXTENT ? NVMTL_OC_FB_MISS_EXTENT
                                            : why == NVMTL_FBC_MISS_SHAPE ? NVMTL_OC_FB_MISS_SHAPE : NVMTL_OC_FB_MISS_VIEWS);
        }
        if (!fb && pvkCreateFramebuffer(g_dev, &fci, NULL, &fb) == VK_SUCCESS) {
            nvmtl_vk_op_note(NVMTL_OC_FB_NEW);
            /* a full cache hands back the framebuffer it displaced, which earlier passes may still name: c retires it */
            retire = (VkFramebuffer)nvmtl_fbc_put(&g_fbc, &key, (void *)fb);
            if (retire) nvmtl_vk_op_note(NVMTL_OC_FB_EVICT);
        } else if (fb) nvmtl_vk_op_note(NVMTL_OC_FB_HIT);
        pthread_mutex_unlock(&g_fbc_lock);
        if (!fb) { nvlog("vk: vkCreateFramebuffer FAILED - pass refused"); return -1; }
    } else {
        VKCK(pvkCreateFramebuffer(g_dev, &fci, NULL, &fb), "vkCreateFramebuffer");
        nvmtl_vk_op_note(NVMTL_OC_FB_NEW);
        retire = fb;
    }
    c->fb = fb;
    if (retire && c->nfb == c->capfb) {
        unsigned cap = c->capfb ? c->capfb * 2 : 16;
        void **grown = (void **)realloc(c->fbs, cap * sizeof *grown);
        if (grown) { c->fbs = grown; c->capfb = cap; }
    }
    if (!retire) {}
    else if (c->nfb < c->capfb) c->fbs[c->nfb++] = retire;
    else if (cached) { pvkDestroyFramebuffer(g_dev, retire, NULL); nvlog("vk: framebuffer retention allocation failed; a displaced cached framebuffer destroyed now"); }
    else {
        pvkDestroyFramebuffer(g_dev, fb, NULL); c->fb = NULL;
        nvlog("vk: framebuffer retention allocation failed; pass refused");
        return -1;
    }
    VkClearValue cv[2 * NVMTL_NCOL + 1]; uint32_t ncv = 0; memset(cv, 0, sizeof cv);
    for (uint32_t i = 0; i < ncol; i++) if (cf[i]) { nvmtl_clear_colour(&cv[ncv].color, cf[i], ps->clear[i]); ncv++; }
    if (p->has_depth) { cv[ncv].depthStencil.depth = ps->clear_depth; cv[ncv].depthStencil.stencil = ps->clear_stencil; ncv++; }
    void *rpUse = rpShape ? rpShape : nvmtl_rp_variant(p, ps->load);
    if (!rpUse) rpUse = p->rp;
    VkRenderPassBeginInfo rbi = { VK_STRUCTURE_TYPE_RENDER_PASS_BEGIN_INFO, NULL, (VkRenderPass)rpUse, c->fb,
        { { 0, 0 }, { fbw, fbh } }, ncv, cv };
    c->sample_pattern = pattern;
    VkSampleLocationEXT vkpos[8];
    VkSampleLocationsInfoEXT locations = nvmtl_sample_info(&pattern, vkpos);
    VkAttachmentSampleLocationsEXT attachment = { p->has_depth ? ncv - 1 : 0, locations };
    VkSubpassSampleLocationsEXT subpass = { 0, locations };
    VkRenderPassSampleLocationsBeginInfoEXT location_begin = {
        VK_STRUCTURE_TYPE_RENDER_PASS_SAMPLE_LOCATIONS_BEGIN_INFO_EXT, NULL,
        p->has_depth ? 1u : 0u, p->has_depth ? &attachment : NULL,
        p->has_depth ? 1u : 0u, p->has_depth ? &subpass : NULL };
    if (g_sample_locations && pattern.count > 1) {

        rbi.pNext = &location_begin;
        pvkCmdSetSampleLocationsEXT(c->cb, &locations);
    }
    { extern int nvmtl_pt_armed(void);
      const int req = ps->trace_encoder ? g_pt_left > 0 : nvmtl_pt_armed();   /* Metal encoders checked before binding */
      if ((req || c->pt_sample) && c->pt_n < 128 && g_timestamp_bits) {
          if (!c->pt_pool) { VkQueryPool qp = nvmtl_pt_pool_pop();
              if (qp != VK_NULL_HANDLE) { pvkCmdResetQueryPool(c->cb, qp, 0, 256); c->pt_pool = (void *)qp; } }
          if (c->pt_pool) { pvkCmdWriteTimestamp(c->cb, VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT, (VkQueryPool)c->pt_pool, 2 * c->pt_n);
              c->pt_w[c->pt_n] = ps->w; c->pt_h[c->pt_n] = ps->h; c->pt_f[c->pt_n] = ncol ? cf[0] : (p->has_depth ? 1000u + p->dfmt : 0u); c->pt_open = 1;
              c->pt_k[c->pt_n] = (uint8_t)ps->backing;
              c->pt_load[c->pt_n] = (uint8_t)ps->load_action; c->pt_draws[c->pt_n] = 0;
              c->pt_aw[c->pt_n] = ncol ? ps->colw[0] : 0; c->pt_ah[c->pt_n] = ncol ? ps->colh[0] : 0;
              c->pt_surface[c->pt_n] = ps->trace_surface;
              if (c->pt_use && ps->trace_encoder && ps->trace_encoder != UINT32_MAX && ps->trace_surface) {
                  c->pt_use->key[c->pt_n] = (uint64_t)ps->trace_surface << 32 | ps->trace_plane;
                  c->pt_use->encoders[c->pt_n] = ps->trace_encoder;
                  c->pt_use->feedback_armed[c->pt_n] = req;
                  if (req && feedback && ncol == 1 && !p->has_depth && ps->backing == 1 && cf[0] == VK_FORMAT_B8G8R8A8_UNORM) {
                      const nvk_image *image = ps->col[0];
                      c->pt_use->draw_map[c->pt_n].image = image->img;
                      c->pt_use->draw_map[c->pt_n].memory = image->mem;
                  }
              }
              if (req) c->pt_req = 1;
              memset(c->pt_fs[c->pt_n], 0, sizeof c->pt_fs[c->pt_n]); }
      } }
    pvkCmdBeginRenderPass(c->cb, &rbi, VK_SUBPASS_CONTENTS_INLINE);
    for (uint32_t i = 0; i < ncol; i++) {
        if (!cf[i]) continue;
        ps->col[i]->layout = NVMTL_COLOUR_REST;
        if (prm & (1u << i)) {
            ps->res[i]->park_dirty = 0;
            ps->res[i]->layout = NVMTL_COLOUR_REST;
        }
        if (park_loadop & NVMTL_LOAD_COLOUR(i)) {
            ps->col[i]->park_dirty = 0;
            if ((fbw > ps->w || fbh > ps->h) && bs_encode_active()) c->park_clear_folded++;
        }
    }
    c->in_rp = 1;
    c->coverage_pass = feedback;
    if (p->pipe) { pvkCmdBindPipeline(c->cb, VK_PIPELINE_BIND_POINT_GRAPHICS, p->pipe); nvmtl_vk_op_note(NVMTL_OC_PIPE_BIND);
                   nvmtl_crumb_bound(c, p, (VkPipeline)p->pipe, BSXE_TDR_CRUMB_KIND_RENDER, NULL, NULL); }
    nvmtl_dyn_forget(&c->dyn);   /* D4b DP7: each pass starts from nothing known */
    if (p->pipe) (void)nvmtl_dyn_pipeline(&c->dyn, p->pipe, p->vin_dyn != 0);
    VkViewport vp = { 0, (float)ps->h, (float)ps->w, -(float)ps->h, 0, 1 }; VkRect2D sc = { { 0, 0 }, { ps->w, ps->h } };
    pvkCmdSetViewport(c->cb, 0, 1, &vp); pvkCmdSetScissor(c->cb, 0, 1, &sc);
    return 0;
}
int nvmtl_vk_cmd_begin_render_ms(nvk_cmdbuf *c, nvk_image *img, nvk_pipeline *p, const float clear[4], uint32_t load, nvk_image *resolve)
{
    nvk_pass ps; memset(&ps, 0, sizeof ps);
    ps.col[0] = img; ps.colview[0] = img->view; ps.colw[0] = img->w; ps.colh[0] = img->h;
    if (resolve) { ps.res[0] = resolve; ps.resview[0] = resolve->view; ps.resw[0] = resolve->w; ps.resh[0] = resolve->h; }
    memcpy(ps.clear[0], clear, 4 * sizeof(float));
    ps.dsview = c->depth_view; ps.clear_depth = 1.0f;
    ps.load = load | ((load & NVMTL_LOAD_DEPTH) ? NVMTL_LOAD_STENCIL : 0u);
    ps.load_action = (load & NVMTL_LOAD_COLOUR(0)) ? 1u : 2u;
    ps.w = img->w; ps.h = img->h;
    return nvmtl_vk_cmd_begin_pass(c, &ps, p);
}

/* #123 (bigsurf-metal-opt 0x01): an attachment view other than the image's own is kept with the image
   (nvmtl_aview.h), so the next pass on the same level, slice and format names the same handle and finds its
   framebuffer. nvmtl_aview_lookup: the kept view for k, or NULL (*keyed: k may be kept). nvmtl_aview_settle: a view
   just made for k is kept, or retired with c as before. The set is shared by every texture over the image (views,
   IOSurface wrappers), which can be encoded on several threads: g_aview_lock. */
static pthread_mutex_t g_aview_lock = PTHREAD_MUTEX_INITIALIZER;
static void *nvmtl_aview_lookup(nvk_image *img, nvmtl_aview_key *k, int *keyed, uint32_t fmt, uint32_t level, uint32_t slice,
                                uint32_t nl, uint32_t vt, uint32_t flags)
{
    *keyed = (g_opt & NVMTL_OPT_FB_CACHE) && nvmtl_aview_key_of(k, fmt, level, slice, nl, vt, flags);
    if (!*keyed) return NULL;
    pthread_mutex_lock(&g_aview_lock);
    void *v = nvmtl_aview_find(&img->aviews, k);
    pthread_mutex_unlock(&g_aview_lock);
    if (v) nvmtl_vk_op_note(NVMTL_OC_AV_KEPT);
    return v;
}
int nvmtl_vk_cmd_retire_view(nvk_cmdbuf *c, void *view);
static int nvmtl_aview_settle(nvk_cmdbuf *c, nvk_image *img, const nvmtl_aview_key *k, int keyed, void *v)
{
    nvmtl_vk_op_note(NVMTL_OC_AV_NEW);
    int kept = 0;
    if (keyed) { pthread_mutex_lock(&g_aview_lock); kept = nvmtl_aview_keep(&img->aviews, k, v); pthread_mutex_unlock(&g_aview_lock); }
    return kept ? 0 : nvmtl_vk_cmd_retire_view(c, v);
}
/* The image's kept attachment views, destroyed with it (each takes its framebuffers along: nvmtl_bl_destroy_view). */
static void nvmtl_aview_release(nvk_image *i)
{
    void *gone[NVMTL_AVIEW_N];
    pthread_mutex_lock(&g_aview_lock);
    const uint32_t n = nvmtl_aview_take_all(&i->aviews, gone);
    pthread_mutex_unlock(&g_aview_lock);
    for (uint32_t k = 0; k < n; k++) pvkDestroyImageView(g_dev, (VkImageView)gone[k], NULL);
}
int nvmtl_vk_cmd_retire_view(nvk_cmdbuf *c, void *view)
{
    if (c->nrv == c->caprv) {
        unsigned cap = c->caprv ? c->caprv * 2 : 8;
        void **grown = (void **)realloc(c->rvs, cap * sizeof *grown);
        if (grown) { c->rvs = grown; c->caprv = cap; }
    }
    if (c->nrv < c->caprv) { c->rvs[c->nrv++] = view; return 0; }
    nvlog("vk: apps2 attachment-view list realloc FAILED — view %p destroyed now and its pass REFUSED", view);
    pvkDestroyImageView(g_dev, (VkImageView)view, NULL);
    return -1;
}
int nvmtl_vk_cmd_attachment_view(nvk_cmdbuf *c, nvk_image *img, int depth, uint32_t level, uint32_t slice, void **out, uint32_t *w, uint32_t *h)
{
    const uint32_t mips = img->mips ? img->mips : 1, layers = img->layers ? img->layers : 1;
    *out = NULL;
    if (level >= mips || slice >= layers) { nvlog("encoder: apps2 attachment level %u slice %u is outside the image (%u level(s), %u slice(s)) — pass REFUSED", level, slice, mips, layers); return -1; }
    *w = img->w >> level ? img->w >> level : 1u; *h = img->h >> level ? img->h >> level : 1u;
    if ((mips <= 1 && layers <= 1) || ((depth || img->mtl_type == 7) && !level && !slice)) {
        if (!img->view) { nvlog("encoder: apps2 attachment image has no view — pass REFUSED"); return -1; }
        if (mips > 1 || layers > 1 || img->mtl_type == 7) { static int said; if (said++ < 4) nvlog("encoder: apps2 a %s attachment at level 0 slice 0 of a %u-level %u-slice image uses the image's own view (as before)", depth ? "depth/stencil" : "3D", mips, layers); }
        *out = img->view; return 0;
    }
    if (depth) { nvlog("encoder: apps2 a depth/stencil attachment at level %u slice %u is not carried — pass REFUSED", level, slice); return -1; }
    if (img->mtl_type == 7 && !(img->vkflags & VK_IMAGE_CREATE_2D_ARRAY_COMPATIBLE_BIT)) {
        nvlog("encoder: apps2 a 3D attachment at level %u slice %u needs 2D_ARRAY_COMPATIBLE, which this image did not get — pass REFUSED", level, slice);
        return -1; }
    if (img->mtl_type == 7 && mips > 1) {
        nvlog("encoder: apps2 a 3D attachment at level %u slice %u of a %u-level volume is not carried (a mip's depth is not `layers`) — pass REFUSED", level, slice, mips);
        return -1; }
    uint32_t vt = img->mtl_type <= 1 ? 0u : img->mtl_type == 4 ? 4u : 2u;
    nvmtl_aview_key ak; int keyed;
    void *v = nvmtl_aview_lookup(img, &ak, &keyed, img->fmt, level, slice, 1, vt, 0);
    if (v) { *out = v; return 0; }
    if (nvmtl_vk_image_view_create_range(img, img->fmt, 0, level, 1, slice, 1, vt, &v)) return -1;
    if (nvmtl_aview_settle(c, img, &ak, keyed, v)) return -1;
    *out = v; return 0;
}
int nvmtl_vk_cmd_attachment_view_fmt(nvk_cmdbuf *c, nvk_image *img, int depth, uint32_t level, uint32_t slice, uint32_t vkfmt, int a8,
                                     void **out, uint32_t *w, uint32_t *h)
{
    if (depth || !vkfmt || vkfmt == img->fmt) return nvmtl_vk_cmd_attachment_view(c, img, depth, level, slice, out, w, h);
    const uint32_t mips = img->mips ? img->mips : 1, layers = img->layers ? img->layers : 1;
    *out = NULL;
    if (level >= mips || slice >= layers) { nvlog("encoder: gl3 format-view attachment level %u slice %u is outside the image (%u level(s), %u slice(s)) — pass REFUSED", level, slice, mips, layers); return -1; }
    if (img->mtl_type == 7) { nvlog("encoder: gl3 a format view of a 3D attachment is not carried — pass REFUSED"); return -1; }
    *w = img->w >> level ? img->w >> level : 1u; *h = img->h >> level ? img->h >> level : 1u;
    uint32_t vt = img->mtl_type <= 1 ? 0u : img->mtl_type == 4 ? 4u : 2u;
    nvmtl_aview_key ak; int keyed;
    void *v = nvmtl_aview_lookup(img, &ak, &keyed, vkfmt, level, slice, 1, vt, a8 ? NVMTL_AVIEW_A8 : 0u);
    if (v) { *out = v; return 0; }
    if (nvmtl_vk_image_view_create_range(img, vkfmt, a8, level, 1, slice, 1, vt, &v)) return -1;
    if (nvmtl_aview_settle(c, img, &ak, keyed, v)) return -1;
    static int said; if (said++ < 4) nvlog("encoder: gl3 colour attachment in its VIEW's format %u over a format-%u image", vkfmt, img->fmt);
    *out = v; return 0;
}
void nvmtl_vk_pipeline_sig(const nvk_pipeline *p, nvk_rtsig *out)
{
    uint32_t rmask; memset(out, 0, sizeof *out);
    out->ncol = nvmtl_rt_shape(p, out->cfmts, &rmask);
    while (out->ncol && !out->cfmts[out->ncol - 1]) out->ncol--;
    out->has_depth = p->has_depth ? 1u : 0u; out->dfmt = p->has_depth ? p->dfmt : 0u; out->samples = p->samples > 1 ? p->samples : 1u;
}
int nvmtl_vk_pipeline_compatible(const nvk_rtsig *sig, const nvk_pipeline *p)
{ nvk_rtsig s; nvmtl_vk_pipeline_sig(p, &s); return !memcmp(&s, sig, sizeof s); }

static int nvmtl_fmt_stencil(uint32_t f) { return f >= VK_FORMAT_S8_UINT && f <= VK_FORMAT_D32_SFLOAT_S8_UINT; }
int nvmtl_vk_cmd_attachment_view_n(nvk_cmdbuf *c, nvk_image *img, int depth, uint32_t level, uint32_t slice, uint32_t nlayers,
                                   uint32_t vkfmt, int a8, void **out, uint32_t *w, uint32_t *h)
{
    if (nlayers <= 1 && !(depth && (level || slice || img->layers > 1 || img->mips > 1)))
        return nvmtl_vk_cmd_attachment_view_fmt(c, img, depth, level, slice, vkfmt, a8, out, w, h);
    if (!nlayers) nlayers = 1;
    const uint32_t mips = img->mips ? img->mips : 1, layers = img->layers ? img->layers : 1;
    *out = NULL;
    if (level >= mips || slice + nlayers > layers) {
        nvlog("encoder: par1 attachment level %u slices [%u,%u) is outside the image (%u level(s), %u slice(s)) — pass REFUSED", level, slice, slice + nlayers, mips, layers);
        return -1; }
    if (img->mtl_type == 7) { nvlog("encoder: par1 a %s 3D attachment is not carried — pass REFUSED", nlayers > 1 ? "layered" : "depth"); return -1; }
    *w = img->w >> level ? img->w >> level : 1u; *h = img->h >> level ? img->h >> level : 1u;
    const uint32_t vfmt = depth ? img->fmt : vkfmt ? vkfmt : img->fmt;
    const uint32_t vt = depth ? 0u : nlayers > 1 ? (img->mtl_type <= 1 ? 1u : 3u) : (img->mtl_type <= 1 ? 0u : img->mtl_type == 4 ? 4u : 2u);
    nvmtl_aview_key ak; int keyed;
    void *v = nvmtl_aview_lookup(img, &ak, &keyed, vfmt, level, slice, nlayers, vt,
                                 depth ? NVMTL_AVIEW_DEPTH : (!depth && a8) ? NVMTL_AVIEW_A8 : 0u);
    if (v) { *out = v; return 0; }
    if (depth) {
        VkImageAspectFlags asp = img->fmt == VK_FORMAT_S8_UINT ? VK_IMAGE_ASPECT_STENCIL_BIT
                               : (VkImageAspectFlags)(VK_IMAGE_ASPECT_DEPTH_BIT | (nvmtl_fmt_stencil(img->fmt) ? VK_IMAGE_ASPECT_STENCIL_BIT : 0));
        VkImageViewCreateInfo vci = { VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO, NULL, 0, (VkImage)img->img,
            nlayers > 1 ? VK_IMAGE_VIEW_TYPE_2D_ARRAY : VK_IMAGE_VIEW_TYPE_2D, (VkFormat)img->fmt, { 0 }, { asp, level, 1, slice, nlayers } };
        VkImageView vv = VK_NULL_HANDLE;
        VkResult r = pvkCreateImageView(g_dev, &vci, NULL, &vv);
        if (r != VK_SUCCESS) { nvlog("encoder: par1 depth attachment view level %u slices [%u,%u) -> %d — pass REFUSED", level, slice, slice + nlayers, r); return -1; }
        v = (void *)vv;
    } else {
        if (nvmtl_vk_image_view_create_range(img, vfmt, a8, level, 1, slice, nlayers, vt, &v)) return -1;
    }
    if (nvmtl_aview_settle(c, img, &ak, keyed, v)) return -1;
    *out = v; return 0;
}
static VkResolveModeFlagBits nvmtl_resolve_mode(uint32_t mtlp1, int stencil)
{
    if (!mtlp1) return VK_RESOLVE_MODE_NONE;
    uint32_t f = mtlp1 - 1;
    VkResolveModeFlagBits m = stencil ? VK_RESOLVE_MODE_SAMPLE_ZERO_BIT : f == 1 ? VK_RESOLVE_MODE_MIN_BIT : f == 2 ? VK_RESOLVE_MODE_MAX_BIT : VK_RESOLVE_MODE_SAMPLE_ZERO_BIT;
    if (stencil && f == 1) { static int said; if (!said++) nvlog("encoder: par1 MTLMultisampleStencilResolveFilterDepthResolvedSample has no Vulkan mode — stencil resolves sample 0"); }
    uint32_t have = stencil ? g_dsr_stencil_modes : g_dsr_depth_modes;
    if (!(have & m)) { static int said; if (said++ < 4) nvlog("encoder: par1 %s resolve mode 0x%x is not offered by this device (0x%x) — sample 0", stencil ? "stencil" : "depth", m, have); m = VK_RESOLVE_MODE_SAMPLE_ZERO_BIT; }
    return m;
}
static VkResult nvmtl_make_render_pass_shape(const nvk_pipeline *p, uint32_t load, uint32_t prm, uint32_t keep_col, uint32_t keep_res, uint32_t dmode, uint32_t smode, VkRenderPass *out)
{
    if (!pvkCreateRenderPass2) return VK_ERROR_FEATURE_NOT_PRESENT;
    VkSampleCountFlagBits sc = (VkSampleCountFlagBits)(p->samples > 1 ? p->samples : 1);
    int ms = p->samples > 1, anyres = 0, feedback = 0;
    uint32_t cf[NVMTL_NCOL], rmask, ncol = nvmtl_rt_shape(p, cf, &rmask);
    VkAttachmentDescription2 atts[2 * NVMTL_NCOL + 2]; uint32_t n = 0;
    VkAttachmentReference2 cref[NVMTL_NCOL], rref[NVMTL_NCOL];
    VkAttachmentReference2 dref = { VK_STRUCTURE_TYPE_ATTACHMENT_REFERENCE_2, NULL, VK_ATTACHMENT_UNUSED, VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL, 0 };
    VkAttachmentReference2 drref = dref;
    for (uint32_t i = 0; i < ncol; i++) {
        cref[i] = rref[i] = (VkAttachmentReference2){ VK_STRUCTURE_TYPE_ATTACHMENT_REFERENCE_2, NULL, VK_ATTACHMENT_UNUSED, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL, 0 };
        if (!cf[i]) continue;
        int ld = (load & NVMTL_LOAD_COLOUR(i)) != 0;
        cref[i].attachment = n;
        if (nvmtl_coverage_feedback_format((VkFormat)cf[i], sc)) {
            cref[i].layout = VK_IMAGE_LAYOUT_ATTACHMENT_FEEDBACK_LOOP_OPTIMAL_EXT;
            feedback = 1;
        }
        atts[n++] = (VkAttachmentDescription2){ VK_STRUCTURE_TYPE_ATTACHMENT_DESCRIPTION_2, NULL, 0, (VkFormat)cf[i], sc,
            ld ? VK_ATTACHMENT_LOAD_OP_LOAD : VK_ATTACHMENT_LOAD_OP_CLEAR, VK_ATTACHMENT_STORE_OP_STORE,
            VK_ATTACHMENT_LOAD_OP_DONT_CARE, VK_ATTACHMENT_STORE_OP_DONT_CARE,
            (ld || (keep_col & (1u << i))) ? NVMTL_COLOUR_REST : VK_IMAGE_LAYOUT_UNDEFINED, NVMTL_COLOUR_REST };
    }
    if (p->has_depth) {
        int dl = (load & NVMTL_LOAD_DEPTH) != 0, sl = p->has_stencil ? (load & NVMTL_LOAD_STENCIL) != 0 : dl;
        dref.attachment = n;
        atts[n++] = (VkAttachmentDescription2){ VK_STRUCTURE_TYPE_ATTACHMENT_DESCRIPTION_2, NULL, 0, (VkFormat)(p->dfmt ? p->dfmt : VK_FORMAT_D32_SFLOAT), sc,
            dl ? VK_ATTACHMENT_LOAD_OP_LOAD : VK_ATTACHMENT_LOAD_OP_CLEAR, VK_ATTACHMENT_STORE_OP_STORE,
            sl ? VK_ATTACHMENT_LOAD_OP_LOAD : p->has_stencil ? VK_ATTACHMENT_LOAD_OP_CLEAR : VK_ATTACHMENT_LOAD_OP_DONT_CARE,
            (sl || p->has_stencil) ? VK_ATTACHMENT_STORE_OP_STORE : VK_ATTACHMENT_STORE_OP_DONT_CARE,
            (dl || sl) ? VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL : VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL };
    }
    for (uint32_t i = 0; ms && i < ncol; i++) {
        if (!cf[i] || !(prm & (1u << i))) continue;
        rref[i].attachment = n; anyres = 1;
        const int preserve = (keep_res & (1u << i)) != 0;
        atts[n++] = (VkAttachmentDescription2){ VK_STRUCTURE_TYPE_ATTACHMENT_DESCRIPTION_2, NULL, 0, (VkFormat)cf[i], VK_SAMPLE_COUNT_1_BIT,
            preserve ? VK_ATTACHMENT_LOAD_OP_LOAD : VK_ATTACHMENT_LOAD_OP_DONT_CARE, VK_ATTACHMENT_STORE_OP_STORE, VK_ATTACHMENT_LOAD_OP_DONT_CARE, VK_ATTACHMENT_STORE_OP_DONT_CARE,
            preserve ? NVMTL_COLOUR_REST : VK_IMAGE_LAYOUT_UNDEFINED, NVMTL_COLOUR_REST };
    }
    VkResolveModeFlagBits dm = VK_RESOLVE_MODE_NONE, sm = VK_RESOLVE_MODE_NONE;
    const uint32_t df = p->dfmt ? p->dfmt : VK_FORMAT_D32_SFLOAT;
    if (ms && p->has_depth && (dmode || smode)) {
        dm = df == VK_FORMAT_S8_UINT ? VK_RESOLVE_MODE_NONE : nvmtl_resolve_mode(dmode, 0);
        sm = p->has_stencil ? nvmtl_resolve_mode(smode, 1) : VK_RESOLVE_MODE_NONE;
        if (dm && sm && dm != sm && !g_dsr_indep) dm = sm = VK_RESOLVE_MODE_SAMPLE_ZERO_BIT;
        if (p->has_stencil && df != VK_FORMAT_S8_UINT && (!dm || !sm) && !g_dsr_indep_none) { if (!dm) dm = VK_RESOLVE_MODE_SAMPLE_ZERO_BIT; if (!sm) sm = VK_RESOLVE_MODE_SAMPLE_ZERO_BIT; }
        drref.attachment = n;
        atts[n++] = (VkAttachmentDescription2){ VK_STRUCTURE_TYPE_ATTACHMENT_DESCRIPTION_2, NULL, 0, (VkFormat)df, VK_SAMPLE_COUNT_1_BIT,
            VK_ATTACHMENT_LOAD_OP_DONT_CARE, dm ? VK_ATTACHMENT_STORE_OP_STORE : VK_ATTACHMENT_STORE_OP_DONT_CARE,
            VK_ATTACHMENT_LOAD_OP_DONT_CARE, sm ? VK_ATTACHMENT_STORE_OP_STORE : VK_ATTACHMENT_STORE_OP_DONT_CARE,
            VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL };
    }
    VkSubpassDescriptionDepthStencilResolve dsr = { VK_STRUCTURE_TYPE_SUBPASS_DESCRIPTION_DEPTH_STENCIL_RESOLVE, NULL, dm, sm, &drref };
    VkSubpassDescription2 sp = { VK_STRUCTURE_TYPE_SUBPASS_DESCRIPTION_2, drref.attachment != VK_ATTACHMENT_UNUSED ? (const void *)&dsr : NULL, 0,
        VK_PIPELINE_BIND_POINT_GRAPHICS, 0, 0, NULL, ncol, ncol ? cref : NULL, anyres ? rref : NULL, p->has_depth ? &dref : NULL, 0, NULL };
    const VkSubpassDependency2 deps2[3] = {
        { VK_STRUCTURE_TYPE_SUBPASS_DEPENDENCY_2, NULL, VK_SUBPASS_EXTERNAL, 0, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT,
          NVMTL_RP_SRC_ACCESS, NVMTL_RP_DST_ACCESS, 0, 0 },   /* #118: as nvmtl_make_render_pass */
        { VK_STRUCTURE_TYPE_SUBPASS_DEPENDENCY_2, NULL, 0, VK_SUBPASS_EXTERNAL, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT,
          NVMTL_RP_SRC_ACCESS, NVMTL_RP_DST_ACCESS, 0, 0 },
        { VK_STRUCTURE_TYPE_SUBPASS_DEPENDENCY_2, NULL, 0, 0, VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT, VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT,
          VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT, VK_ACCESS_SHADER_READ_BIT,
          VK_DEPENDENCY_BY_REGION_BIT | VK_DEPENDENCY_FEEDBACK_LOOP_BIT_EXT, 0 } };
    VkRenderPassCreateInfo2 rci = { VK_STRUCTURE_TYPE_RENDER_PASS_CREATE_INFO_2, NULL, 0, n, atts, 1, &sp, feedback ? 3u : 2u, deps2, 0, NULL };
    return pvkCreateRenderPass2(g_dev, &rci, NULL, out);
}
typedef struct { uint64_t identity; uint32_t load, prm, keep_col, keep_res, dmode, smode; void *rp; } nvmtl_shape_rp;
static uint64_t g_shape_identity;
static nvmtl_shape_rp *g_srp; static uint32_t g_nsrp, g_csrp;
#define NVMTL_SRP_MAX 65536
static void *nvmtl_rp_shape_variant(nvk_pipeline *p, uint32_t load, uint32_t prm, uint32_t keep_col, uint32_t keep_res, uint32_t dmode, uint32_t smode)
{
    uint32_t cf[NVMTL_NCOL], rmask, ncol = nvmtl_rt_shape(p, cf, &rmask), keep = 0;
    for (uint32_t i = 0; i < ncol; i++) if (cf[i]) keep |= NVMTL_LOAD_COLOUR(i);
    if (p->has_depth) keep |= NVMTL_LOAD_DEPTH | (p->has_stencil ? NVMTL_LOAD_STENCIL : 0u);
    load &= keep;
    void *rp = NULL;
    pthread_mutex_lock(&g_rpv_lock);
    if (!p->shape_identity) {
        if (g_shape_identity == UINT64_MAX) { pthread_mutex_unlock(&g_rpv_lock); return NULL; }
        p->shape_identity = ++g_shape_identity;
    }
    for (uint32_t i = 0; i < g_nsrp; i++)
        if (g_srp[i].identity == p->shape_identity && g_srp[i].load == load && g_srp[i].prm == prm
            && g_srp[i].keep_col == keep_col && g_srp[i].keep_res == keep_res && g_srp[i].dmode == dmode && g_srp[i].smode == smode) { rp = g_srp[i].rp; break; }
    if (!rp && g_nsrp == g_csrp && g_csrp < NVMTL_SRP_MAX) {
        uint32_t cap = g_csrp ? g_csrp * 2u : 16u;
        nvmtl_shape_rp *gx = (nvmtl_shape_rp *)realloc(g_srp, cap * sizeof *gx);
        if (gx) { g_srp = gx; g_csrp = cap; }
    }
    if (!rp && g_nsrp < g_csrp) {
        VkRenderPass made = VK_NULL_HANDLE;
        VkResult r = nvmtl_make_render_pass_shape(p, load, prm, keep_col, keep_res, dmode, smode, &made);
        if (r == VK_SUCCESS) {
            g_srp[g_nsrp++] = (nvmtl_shape_rp){ p->shape_identity, load, prm, keep_col, keep_res, dmode, smode, (void *)made }; rp = (void *)made;
            nvlog("vk: par1 resolve-shape render pass made (%u colour slot(s), %u samples, resolves colour 0x%x of 0x%x, depth filter %d, stencil filter %d, load 0x%x)",
                  ncol, p->samples, prm, rmask, (int)dmode - 1, (int)smode - 1, load);
        } else nvlog("vk: par1 resolve-shape vkCreateRenderPass2 -> %d (%s)", r, pvkCreateRenderPass2 ? "the device refused it" : "vkCreateRenderPass2 not loaded");
    } else if (!rp) nvlog("vk: par1 resolve-shape list full (%u) — this pass is REFUSED", g_nsrp);
    pthread_mutex_unlock(&g_rpv_lock);
    return rp;
}
int nvmtl_vk_image_view_create_range_swz(nvk_image *img, uint32_t vkfmt, int a8, uint32_t baseLevel, uint32_t levelCount, uint32_t baseLayer,
                                         uint32_t layerCount, uint32_t mtl_view_type, const uint8_t mtl_swz[4], void **out_view)
{
    void *v = NULL;
    if (nvmtl_vk_image_view_create_range(img, vkfmt, a8, baseLevel, levelCount, baseLayer, layerCount, mtl_view_type, &v)) return -1;
    pvkDestroyImageView(g_dev, (VkImageView)v, NULL);
    static const VkComponentSwizzle a8map[6] = { VK_COMPONENT_SWIZZLE_ZERO, VK_COMPONENT_SWIZZLE_ONE, VK_COMPONENT_SWIZZLE_ZERO,
                                                 VK_COMPONENT_SWIZZLE_ZERO, VK_COMPONENT_SWIZZLE_ZERO, VK_COMPONENT_SWIZZLE_R };
    VkComponentSwizzle m[4];
    for (int i = 0; i < 4; i++) {
        uint8_t s = mtl_swz[i] <= 5 ? mtl_swz[i] : (uint8_t)(2 + i);
        m[i] = a8 ? a8map[s] : (VkComponentSwizzle)(s + 1);
    }
    const uint32_t mips = img->mips ? img->mips : 1, layers = img->layers ? img->layers : 1;
    if (!levelCount) levelCount = mips - baseLevel;
    if (!layerCount) layerCount = layers - baseLayer;
    VkImageViewType vt = mtl_view_type == 0 ? VK_IMAGE_VIEW_TYPE_1D : mtl_view_type == 1 ? VK_IMAGE_VIEW_TYPE_1D_ARRAY : (mtl_view_type == 3 || mtl_view_type == 8) ? VK_IMAGE_VIEW_TYPE_2D_ARRAY
                       : mtl_view_type == 5 ? VK_IMAGE_VIEW_TYPE_CUBE : mtl_view_type == 6 ? VK_IMAGE_VIEW_TYPE_CUBE_ARRAY : mtl_view_type == 7 ? VK_IMAGE_VIEW_TYPE_3D : VK_IMAGE_VIEW_TYPE_2D;
    if (mtl_view_type == 7) layerCount = 1;
    VkImageViewCreateInfo vci = { VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO, NULL, 0, (VkImage)img->img, vt, (VkFormat)vkfmt, { m[0], m[1], m[2], m[3] },
        { VK_IMAGE_ASPECT_COLOR_BIT, baseLevel, levelCount, baseLayer, layerCount } };
    VkImageViewUsageCreateInfo uci;
    int vg = nvmtl_vk_view_guard(img, vkfmt, a8, vci.viewType, vci.subresourceRange.levelCount, &uci, "image_view_create(swizzle)");
    if (vg < 0) return -1;
    if (vg > 0) {
        uci.usage &= ~(VkImageUsageFlags)VK_IMAGE_USAGE_STORAGE_BIT; vci.pNext = &uci; }
    else { uci = (VkImageViewUsageCreateInfo){ VK_STRUCTURE_TYPE_IMAGE_VIEW_USAGE_CREATE_INFO, NULL,
               (VkImageUsageFlags)(img->usage ? img->usage : (VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT)) & ~(VkImageUsageFlags)VK_IMAGE_USAGE_STORAGE_BIT };
           if (uci.usage) vci.pNext = &uci; }
    VkImageView vv = VK_NULL_HANDLE;
    VKCK(pvkCreateImageView(g_dev, &vci, NULL, &vv), "vkCreateImageView(swizzle)");
    *out_view = vv;
    return 0;
}
int nvmtl_vk_pass_kind(const nvk_pass *ps)
{
    int legacy = ps->col[0] && ps->colview[0] == ps->col[0]->view && !ps->res[0] && !ps->ds && !ps->dsview;
    int allLoad = 1, anyRes = 0, any = 0;
    for (uint32_t i = 0; i < NVMTL_NCOL; i++) {
        if (!ps->col[i]) continue;
        if (i) legacy = 0;
        any = 1;
        if (!(ps->load & NVMTL_LOAD_COLOUR(i))) allLoad = 0;
        if (ps->res[i]) anyRes = 1;
    }
    if (ps->ds) {
        any = 1;
        if (!(ps->load & NVMTL_LOAD_DEPTH) || (nvmtl_fmt_stencil(ps->ds->fmt) && !(ps->load & NVMTL_LOAD_STENCIL))) allLoad = 0;
    }
    if (ps->dres || ps->layers > 1) { legacy = 0; anyRes |= ps->dres != NULL; }
    if (legacy) return 0;
    if (!any || (allLoad && !anyRes)) return 1;
    return 2;
}
#define NVMTL_NSHAPE 32
static struct { nvk_rtsig k; uint32_t rmask; nvk_pipeline p; } g_shapes[NVMTL_NSHAPE]; static uint32_t g_nshapes;
int nvmtl_vk_cmd_empty_pass(nvk_cmdbuf *c, const nvk_pass *ps)
{
    nvk_rtsig k; memset(&k, 0, sizeof k); uint32_t rmask = 0, samples = 0;
    for (uint32_t i = 0; i < NVMTL_NCOL; i++) {
        if (!ps->col[i]) continue;
        uint32_t s = ps->col[i]->samples > 1 ? ps->col[i]->samples : 1u;
        if (samples && s != samples) { nvlog("encoder: apps2 a pass with no draws mixes %u- and %u-sample attachments — REFUSED", samples, s); return -1; }
        uint32_t vf = ps->colfmt[i] ? ps->colfmt[i] : ps->col[i]->fmt;
        samples = s; k.cfmts[i] = vf; k.ncol = i + 1;
        if (ps->res[i]) { uint32_t rf = ps->resfmt[i] ? ps->resfmt[i] : ps->res[i]->fmt;
            if (s > 1 && rf != vf) { nvlog("encoder: emptyfmt a pass with no draws resolves format %u into format %u — REFUSED (Vulkan and Metal both require one format)", vf, rf); return -1; }
            rmask |= 1u << i; }
    }
    if (ps->ds) {
        uint32_t s = ps->ds->samples > 1 ? ps->ds->samples : 1u;
        if (samples && s != samples) { nvlog("encoder: apps2 a pass with no draws mixes %u- and %u-sample attachments — REFUSED", samples, s); return -1; }
        samples = s; k.has_depth = 1; k.dfmt = ps->ds->fmt;
    }
    k.samples = samples ? samples : 1u;
    if (k.samples == 1) rmask = 0;
    pthread_mutex_lock(&g_rpv_lock);
    nvk_pipeline *p = NULL;
    for (uint32_t i = 0; i < g_nshapes; i++) if (!memcmp(&g_shapes[i].k, &k, sizeof k) && g_shapes[i].rmask == rmask) { p = &g_shapes[i].p; break; }
    if (!p && g_nshapes < NVMTL_NSHAPE) {
        nvk_pipeline *q = &g_shapes[g_nshapes].p; memset(q, 0, sizeof *q);
        q->ncol = k.ncol; memcpy(q->cfmts, k.cfmts, sizeof q->cfmts); q->cfmt = k.cfmts[0];
        q->has_depth = (int)k.has_depth; q->dfmt = k.dfmt; q->has_stencil = (uint32_t)nvmtl_fmt_stencil(k.dfmt); q->samples = k.samples; q->rmask = rmask;
        VkRenderPass made = VK_NULL_HANDLE; VkResult r = nvmtl_make_render_pass(q, 0, &made);
        if (r == VK_SUCCESS) { q->rp = (void *)made; g_shapes[g_nshapes].k = k; g_shapes[g_nshapes].rmask = rmask; g_nshapes++; p = q; }
        else nvlog("encoder: apps2 empty-pass vkCreateRenderPass -> %d", r);
    }
    pthread_mutex_unlock(&g_rpv_lock);
    if (!p) { static int said; if (!said++) nvlog("encoder: apps2 no empty pass for this shape (%u kept) — its clears and resolves are NOT applied", g_nshapes); return -1; }
    if (nvmtl_vk_cmd_begin_pass(c, ps, p)) return -1;
    nvmtl_vk_cmd_end_render(c);
    return 0;
}
int nvmtl_vk_cmd_begin_render(nvk_cmdbuf *c, nvk_image *img, nvk_pipeline *p, const float clear[4])
{ return nvmtl_vk_cmd_begin_render_ex(c, img, p, clear, 0); }
void nvmtl_vk_cmd_set_viewport(nvk_cmdbuf *c, float x, float y, float w, float h, float zn, float zf)
{
    /* Vulkan requires minDepth/maxDepth in [0,1] and NVK asserts it (nvk_emit_viewport "0.0 <= zmin && zmin <= 1.0");
       Apple GPUs take any value. 1.10 crash reports (10-11, RTX 4060): mediaanalysisd's Live Text draw aborted there on
       every run. The !(>=) form also sends NaN to Metal's defaults, 0 and 1. */
    if (!(zn >= 0.0f)) zn = 0.0f; else if (zn > 1.0f) zn = 1.0f;
    if (!(zf >= 0.0f)) zf = isnan(zf) ? 1.0f : 0.0f; else if (zf > 1.0f) zf = 1.0f;
    VkViewport vp = { x, y + h, w, -h, zn, zf }; pvkCmdSetViewport(c->cb, 0, 1, &vp);
}
static void nvmtl_vk_zero_dummies(void)
{
    static int done;
    if (done) return;
    done = 1;
    nvk_image *imgs[2] = { &g_dummyImg, g_dummyStex.view ? &g_dummyStex : NULL };
    VkCommandPool pool = VK_NULL_HANDLE; VkCommandBuffer cb = VK_NULL_HANDLE; VkFence fence = VK_NULL_HANDLE;
    VkCommandPoolCreateInfo cpci = { VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO, NULL, 0, g_qfam };
    if (pvkCreateCommandPool(g_dev, &cpci, NULL, &pool) != VK_SUCCESS) { nvlog("vk: dummy zero-fill SKIPPED — vkCreateCommandPool failed; an unbound texture still samples uninitialised memory"); return; }
    VkCommandBufferAllocateInfo cbai = { VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO, NULL, pool, VK_COMMAND_BUFFER_LEVEL_PRIMARY, 1 };
    if (pvkAllocateCommandBuffers(g_dev, &cbai, &cb) != VK_SUCCESS) { nvlog("vk: dummy zero-fill SKIPPED — vkAllocateCommandBuffers failed; an unbound texture still samples uninitialised memory"); return; }
    VkCommandBufferBeginInfo bi = { VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO, NULL, VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT, NULL };
    if (pvkBeginCommandBuffer(cb, &bi) != VK_SUCCESS) { nvlog("vk: dummy zero-fill SKIPPED — vkBeginCommandBuffer failed; an unbound texture still samples uninitialised memory"); return; }
    VkImageSubresourceRange range = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1 };
    VkClearColorValue zero; memset(&zero, 0, sizeof zero);
    for (int k = 0; k < 2; k++) {
        if (!imgs[k] || !imgs[k]->img) continue;
        VkImageLayout fin = (imgs[k] == &g_dummyStex) ? VK_IMAGE_LAYOUT_GENERAL : VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
        VkImageMemoryBarrier toDst = { VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER, NULL,
            0, VK_ACCESS_TRANSFER_WRITE_BIT, VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
            VK_QUEUE_FAMILY_IGNORED, VK_QUEUE_FAMILY_IGNORED, (VkImage)imgs[k]->img, range };
        pvkCmdPipelineBarrier(cb, VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT, 0, 0, NULL, 0, NULL, 1, &toDst);
        pvkCmdClearColorImage(cb, (VkImage)imgs[k]->img, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, &zero, 1, &range);
        VkImageMemoryBarrier toFin = { VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER, NULL,
            VK_ACCESS_TRANSFER_WRITE_BIT, VK_ACCESS_SHADER_READ_BIT, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, fin,
            VK_QUEUE_FAMILY_IGNORED, VK_QUEUE_FAMILY_IGNORED, (VkImage)imgs[k]->img, range };
        pvkCmdPipelineBarrier(cb, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, 0, 0, NULL, 0, NULL, 1, &toFin);
        imgs[k]->layout = (uint32_t)fin;
    }
    if (pvkEndCommandBuffer(cb) != VK_SUCCESS) { nvlog("vk: dummy zero-fill SKIPPED — vkEndCommandBuffer failed; an unbound texture still samples uninitialised memory"); return; }
    VkFenceCreateInfo fci = { VK_STRUCTURE_TYPE_FENCE_CREATE_INFO, NULL, 0 };
    if (pvkCreateFence(g_dev, &fci, NULL, &fence) != VK_SUCCESS) { nvlog("vk: dummy zero-fill SKIPPED — vkCreateFence failed; an unbound texture still samples uninitialised memory"); return; }
    VkSubmitInfo si = { VK_STRUCTURE_TYPE_SUBMIT_INFO, NULL, 0, NULL, NULL, 1, &cb, 0, NULL };
    VkResult sr = pvkQueueSubmit(g_queue, 1, &si, fence);
    if (sr != VK_SUCCESS) { nvlog("vk: dummy zero-fill FAILED — vkQueueSubmit -> %d; an unbound texture still samples uninitialised memory", sr); pvkDestroyFence(g_dev, fence, NULL); return; }
    VkResult wr = pvkWaitForFences(g_dev, 1, &fence, VK_TRUE, 2000000000ull);
    pvkDestroyFence(g_dev, fence, NULL);
    if (wr != VK_SUCCESS) { nvlog("vk: dummy zero-fill did not complete — vkWaitForFences -> %d; an unbound texture may still sample uninitialised memory", wr);
                            char what[96]; snprintf(what, sizeof what, "vk: dummy zero-fill vkWaitForFences -> %d", wr); nvmtl_route_device_lost(what); return; }
    nvlog("vk: dummy images ZEROED and transitioned (sampled -> SHADER_READ_ONLY_OPTIMAL%s) — a declared-but-unbound texture now reads opaque black, not uninitialised VRAM",
          g_dummyStex.view ? ", storage -> GENERAL" : "; no storage dummy");
}

int nvmtl_vk_cmd_clear_image(nvk_cmdbuf *c, nvk_image *img, const float clear[4])
{
    if (img && img->park_dirty) {   /* R6: this clear writes level 0, layer 0 */
        if (nvmtl_tex_park_single_subresource(img->mips, img->layers, img->mtl_type)) img->park_dirty = 0; else nvmtl_vk_tex_park_use(c, img); }
    VkImageSubresourceRange range = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1 };
    nvmtl_clear_colour_range(c, img, range, clear, NVMTL_RP_SRC_ACCESS, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT,
                             NVMTL_RP_DST_ACCESS, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT);
    return 0;
}

static inline void nvmtl_pt_draw(nvk_cmdbuf *c)
{
    if (c->pt_open) c->pt_draws[c->pt_n]++;
}
void nvmtl_vk_cmd_draw(nvk_cmdbuf *c, uint32_t first, uint32_t count, uint32_t instances, uint32_t baseInstance)
{
    if (c->nobind) return;
    nvmtl_pt_draw(c);
    pvkCmdDraw(c->cb, count, instances ? instances : 1, first, baseInstance);
}
void nvmtl_vk_cmd_set_scissor(nvk_cmdbuf *c, int32_t x, int32_t y, uint32_t w, uint32_t h)
{
    if (c->clip_w) {   /* #123: a widened render pass still draws only inside the Metal render area */
        const uint32_t ux = x > 0 ? (uint32_t)x : 0u, uy = y > 0 ? (uint32_t)y : 0u;
        x = (int32_t)(ux < c->clip_w ? ux : c->clip_w); y = (int32_t)(uy < c->clip_h ? uy : c->clip_h);
        if ((uint64_t)(uint32_t)x + w > c->clip_w) w = c->clip_w - (uint32_t)x;
        if ((uint64_t)(uint32_t)y + h > c->clip_h) h = c->clip_h - (uint32_t)y;
    }
    VkRect2D r = { { x, y }, { w, h } }; pvkCmdSetScissor(c->cb, 0, 1, &r);
}
void nvmtl_vk_cmd_bind_pipeline(nvk_cmdbuf *c, nvk_pipeline *p)
{
    if (!nvmtl_dyn_pipeline(&c->dyn, p->pipe, p->vin_dyn != 0)) return;   /* D4b DP7 */
    pvkCmdBindPipeline(c->cb, VK_PIPELINE_BIND_POINT_GRAPHICS, (VkPipeline)p->pipe);
    nvmtl_vk_op_note(NVMTL_OC_PIPE_BIND);
    nvmtl_crumb_bound(c, p, (VkPipeline)p->pipe, BSXE_TDR_CRUMB_KIND_RENDER, NULL, NULL);
}
int nvmtl_vk_cmd_set_topology(nvk_cmdbuf *c, unsigned mtlType) {
    /* 6 is Metal's private triangle fan (#971): the GL renderer draws it once supportsPrimitiveType: answers YES.
       5 (line loop) has no Vulkan topology; quads (7, 8) reach here as triangle lists. */
    static const VkPrimitiveTopology map[7] = { VK_PRIMITIVE_TOPOLOGY_POINT_LIST, VK_PRIMITIVE_TOPOLOGY_LINE_LIST,
        VK_PRIMITIVE_TOPOLOGY_LINE_STRIP, VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST, VK_PRIMITIVE_TOPOLOGY_TRIANGLE_STRIP,
        VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST, VK_PRIMITIVE_TOPOLOGY_TRIANGLE_FAN };
    if (c->nobind) return 0;
    if (mtlType > 4 && !(mtlType == NVMTL_PRIM_FAN && (g_gl_native & NVMTL_GLN_PRIMS))) {
        static int said; if (said++ < 4) nvlog("G14 draw: unknown MTLPrimitiveType %u — NOT drawn", mtlType); return -1; }
    if (mtlType < 3 && !g_topo_any) { static int said2; if (said2++ < 4) nvlog("G14 draw: point/line primitives need "
        "dynamicPrimitiveTopologyUnrestricted, which this device does not report — NOT drawn (was: rasterised as triangles)"); return -1; }
    if (nvmtl_dyn_topology(&c->dyn, mtlType)) {   /* D4b DP7 */
        pvkCmdSetPrimitiveTopology(c->cb, map[mtlType]);
        pvkCmdSetPrimitiveRestartEnable(c->cb, (mtlType == 2 || mtlType == 4) ? VK_TRUE : VK_FALSE);
    }
    if (mtlType != 3) { static int told[7]; if (!told[mtlType]++) nvlog("G14 first draw of MTLPrimitiveType %u in this process", mtlType); }
    return 0;
}
int nvmtl_vk_cmd_vertex_inputs(nvk_cmdbuf *c, const nvk_pipeline *p, const uint32_t *vstride, uint32_t vset)
{
    if (c->nobind || !p || !p->vin_mask) return 0;
    nvmtl_bindtable *t = (nvmtl_bindtable *)c->table;
    for (uint32_t i = 0; i < NVMTL_NVIN; i++) if (p->vin_mask & (1u << i)) {
        nvmtl_slot *sl = t ? &t->s[0][i] : NULL;
        if (!sl || sl->kind != NVMTL_SLOT_BUF || !sl->h) { static int said; if (said++ < 8) nvlog("G16 draw: the pipeline fetches vertex "
            "attributes from buffer index %u and nothing is bound there — NOT drawn", i); return -1; }
        VkBuffer b = (VkBuffer)sl->h; VkDeviceSize off = sl->off;
        if (!p->vin_dyn) {
            if (nvmtl_dyn_vertex_buffer(&c->dyn, i, b, off, 0)) pvkCmdBindVertexBuffers(c->cb, i, 1, &b, &off);
            continue;
        }
        VkDeviceSize st = p->vin_stride[i];
        if (p->vin_dyn & (1u << i)) {
            if (!vstride || !(vset & (1u << i))) { static int said; if (said++ < 8) nvlog("apps-dyn draw: buffer index %u has a dynamic stride "
                "(MTLBufferLayoutStrideDynamic) and no attributeStride was set there — NOT drawn", i); return -1; }
            st = vstride[i];
            if (st > g_lim.maxVertexInputBindingStride) { static int said; if (said++ < 8) nvlog("apps-dyn draw: attributeStride %llu at "
                "buffer index %u is past maxVertexInputBindingStride %u — NOT drawn", (unsigned long long)st, i, g_lim.maxVertexInputBindingStride); return -1; }
        }
        if (nvmtl_dyn_vertex_buffer(&c->dyn, i, b, off, st)) pvkCmdBindVertexBuffers2(c->cb, i, 1, &b, &off, NULL, &st);
    }
    return 0;
}
void nvmtl_vk_cmd_set_cull(nvk_cmdbuf *c, int mode)
{
    int m = mode & 3;
    pvkCmdSetCullMode(c->cb, m == 1 ? VK_CULL_MODE_FRONT_BIT : m == 2 ? VK_CULL_MODE_BACK_BIT : VK_CULL_MODE_NONE);
    pvkCmdSetFrontFace(c->cb, (mode & 4) ? VK_FRONT_FACE_COUNTER_CLOCKWISE : VK_FRONT_FACE_CLOCKWISE);
}
// An index offset at or past the end of the index buffer: Vulkan's whole-size bind then underflows to a range over
// 4 GB and NVK's assert aborted the app (1.13 crash report, a video app drawing through OpenGL). Metal treats such a draw
// as invalid; it is skipped here and logged once.
static int nvmtl_index_range_ok(const nvk_buffer *idx, size_t offset)
{
    if (idx && idx->buf && offset < idx->size && idx->size - offset <= 0xffffffffull) return 1;
    static int told; if (!told++) nvlog("draw: index offset %zu outside its %llu-byte buffer - draw skipped", offset,
                                        (unsigned long long)(idx ? idx->size : 0));
    return 0;
}
void nvmtl_vk_cmd_draw_indexed(nvk_cmdbuf *c, nvk_buffer *idx, size_t offset, uint32_t count, int is32,
                               uint32_t instances, int32_t baseVertex, uint32_t baseInstance)
{
    if (!nvmtl_index_range_ok(idx, offset)) return;
    if (nvmtl_dyn_index_buffer(&c->dyn, idx->buf, offset, is32))   /* #971 */
        pvkCmdBindIndexBuffer(c->cb, (VkBuffer)idx->buf, offset, is32 ? VK_INDEX_TYPE_UINT32 : VK_INDEX_TYPE_UINT16);
    if (g_early.mode && idx->map && offset < idx->size) nvmtl_vk_probe_note(c, (const uint8_t *)idx->map + offset, idx->size - offset);
    if (c->nobind) return;
    nvmtl_pt_draw(c);
    pvkCmdDrawIndexed(c->cb, count, instances ? instances : 1, 0, baseVertex, baseInstance);
}

void nvmtl_vk_cmd_set_blend_color(nvk_cmdbuf *c, const float rgba[4]) { pvkCmdSetBlendConstants(c->cb, rgba); }
void nvmtl_vk_cmd_set_stencil_ref(nvk_cmdbuf *c, uint32_t front, uint32_t back)
{
    pvkCmdSetStencilReference(c->cb, VK_STENCIL_FACE_FRONT_BIT, front);
    pvkCmdSetStencilReference(c->cb, VK_STENCIL_FACE_BACK_BIT, back);
}
void nvmtl_vk_cmd_set_stencil(nvk_cmdbuf *c, int enable, const uint32_t *f, const uint32_t *b)
{
    const uint32_t *o[2] = { f, b }; const VkStencilFaceFlags face[2] = { VK_STENCIL_FACE_FRONT_BIT, VK_STENCIL_FACE_BACK_BIT };
    pvkCmdSetStencilTestEnable(c->cb, enable ? VK_TRUE : VK_FALSE);
    for (int i = 0; i < 2; i++) {
        pvkCmdSetStencilOp(c->cb, face[i], (VkStencilOp)o[i][1], (VkStencilOp)o[i][3], (VkStencilOp)o[i][2], (VkCompareOp)o[i][0]);
        pvkCmdSetStencilCompareMask(c->cb, face[i], o[i][4]);
        pvkCmdSetStencilWriteMask(c->cb, face[i], o[i][5]);
    }
}
void nvmtl_vk_cmd_set_depth_bias(nvk_cmdbuf *c, float constant, float slope, float clamp)
{ pvkCmdSetDepthBias(c->cb, constant, clamp, slope); }
void nvmtl_vk_cmd_set_line_width(nvk_cmdbuf *c, float w)
{
    if (!g_wide) return;
    float px = !(w >= 1.0f) ? 1.0f : w > 64.0f ? 64.0f : (float)(int)(w + 0.5f);
    pvkCmdSetLineWidth(c->cb, px);
}

int nvmtl_vk_fill_buffer(nvk_queue *q, nvk_buffer *b, size_t offset, size_t size, uint8_t value)
{
    nvk_cmdbuf c; if (nvmtl_vk_cmd_begin(q, &c)) return -1;
    if (nvmtl_vk_cmd_fill_buffer(&c, b, offset, size, value)) { nvmtl_vk_cmd_abandon(&c); return -1; }
    return nvmtl_vk_submit_wait(&c);
}
static int nvmtl_counter_flush(nvk_cmdbuf *c);
static void nvmtl_counter_retire(nvk_cmdbuf *c);
static int nvmtl_counter_reset_finish(nvk_cmdbuf *c, VkCommandBuffer *reset);
static uint64_t g_pt_seq;
/* #920 (SM0): the pass timer's query pools are kept for the next timed buffer (a pool is a BO: vkCreateQueryPool per
   sampled buffer would take memory from the kernel on the frame path), and every timed buffer's passes are added to
   the sample WindowServer's `#428 frame stats gpu:` line reports. */
static pthread_mutex_t g_pt_lock = PTHREAD_MUTEX_INITIALIZER;
static nvmtl_pt_list g_pt_free;   /* nvmtl_pt_pool.h: kept up to the parts in flight */
static nvmtl_pass_stats g_pts;
static nvmtl_pt_names g_pt_names;   /* nvmtl_pt_names.h; under g_pt_lock */
static nvmtl_ptf_watch g_ptf_watch;   /* #923: under g_pt_lock; apart from the names, whose table can fill up */
static VkQueryPool nvmtl_pt_pool_pop(void)
{
    pthread_mutex_lock(&g_pt_lock);
    VkQueryPool qp = (VkQueryPool)nvmtl_pt_list_pop(&g_pt_free);
    pthread_mutex_unlock(&g_pt_lock);
    if (qp != VK_NULL_HANDLE) return qp;
    VkQueryPoolCreateInfo qi = { VK_STRUCTURE_TYPE_QUERY_POOL_CREATE_INFO, NULL, 0, VK_QUERY_TYPE_TIMESTAMP, 256, 0 };
    if (pvkCreateQueryPool(g_dev, &qi, NULL, &qp) != VK_SUCCESS) return VK_NULL_HANDLE;
    pthread_mutex_lock(&g_pt_lock); g_pts.pools_made++; pthread_mutex_unlock(&g_pt_lock);
    return qp;
}
static void nvmtl_pt_pool_push(VkQueryPool qp)
{
    pthread_mutex_lock(&g_pt_lock);
    if (nvmtl_pt_list_push(&g_pt_free, (void *)qp)) qp = VK_NULL_HANDLE;
    pthread_mutex_unlock(&g_pt_lock);
    if (qp != VK_NULL_HANDLE) pvkDestroyQueryPool(g_dev, qp, NULL);
}
static void nvmtl_pt_aggregate(const nvk_cmdbuf *c, const uint64_t *r, unsigned n)
{
    const double per = g_lim.timestampPeriod;
    const uint64_t mask = g_timestamp_bits >= 64 ? ~0ull : ((1ull << g_timestamp_bits) - 1);
    pthread_mutex_lock(&g_pt_lock);
    if (!g_pts.since_ns) g_pts.since_ns = clock_gettime_nsec_np(CLOCK_UPTIME_RAW);   /* the first sample of the process */
    g_pts.buffers++;
    if (c->pt_req) g_pts.requested++;
    if (!r) g_pts.unread++;
    for (unsigned i = 0; i < n; i++) {
        const uint64_t ns = r ? (uint64_t)((double)((r[2 * i + 1] - r[2 * i]) & mask) * per) : 0;
        const uint64_t px = (uint64_t)c->pt_w[i] * c->pt_h[i];
        const unsigned k = c->pt_k[i] == 1 ? 1u : 0u;
        const unsigned z = px >= 4000000ull ? 0u : px >= 1000000ull ? 1u : px >= 100000ull ? 2u : 3u;
        g_pts.passes++; g_pts.gpu_ns += ns; g_pts.n[k][z]++; g_pts.ns[k][z] += ns; g_pts.px[k][z] += px;
        nvmtl_ptf_add(&g_pts.fn, &g_ptf_watch, c->pt_fs[i][0], ns, px);   /* #923 */
        for (unsigned f = 0; f < 4 && c->pt_fs[i][f]; f++) {
            const uint32_t fs = c->pt_fs[i][f];
            unsigned s = 0;
            while (s < NVMTL_PTS_FS && g_pts.fs[s] && g_pts.fs[s] != fs) s++;
            if (s == NVMTL_PTS_FS) { g_pts.fs_other_ns += ns; g_pts.fs_other_n++; continue; }
            g_pts.fs[s] = fs; g_pts.fs_ns[s] += ns; g_pts.fs_n[s]++;
        }
    }
    pthread_mutex_unlock(&g_pt_lock);
}
void nvmtl_vk_pass_stats_take(nvmtl_pass_stats *out)
{
    pthread_mutex_lock(&g_pt_lock);
    const uint64_t now = clock_gettime_nsec_np(CLOCK_UPTIME_RAW);
    *out = g_pts; out->until_ns = now;
    const uint64_t made = g_pts.pools_made;
    memset(&g_pts, 0, sizeof g_pts); g_pts.pools_made = made;   /* pools_made: since process start */
    g_pts.since_ns = now;   /* #923: the next sample starts where this one ends */
    pthread_mutex_unlock(&g_pt_lock);
}
void nvmtl_vk_pt_watch(uint32_t fs)
{
    pthread_mutex_lock(&g_pt_lock);
    nvmtl_ptf_watch_add(&g_ptf_watch, fs);
    pthread_mutex_unlock(&g_pt_lock);
}
void nvmtl_vk_pt_name(uint32_t fs, const char *name, const char *vertex_name)
{
    if (!fs) return;
    pthread_mutex_lock(&g_pt_lock);
    const unsigned dropped = g_pt_names.dropped;
    nvmtl_pt_names_put(&g_pt_names, fs, name, vertex_name);
    const int first_drop = !dropped && g_pt_names.dropped;
    pthread_mutex_unlock(&g_pt_lock);
    if (first_drop) nvlog("pass timer: the fragment-function name table is full (%d); fs %08x and later ones print as ?", (int)NVMTL_PT_NAMES, fs);
}
const char *nvmtl_vk_pt_name_of(uint32_t fs)
{
    pthread_mutex_lock(&g_pt_lock);
    const char *name = nvmtl_pt_names_get(&g_pt_names, fs);
    pthread_mutex_unlock(&g_pt_lock);
    return name;   /* entries are never replaced: the pointer stays valid */
}
unsigned nvmtl_vk_pt_sample_next(void)
{
    static int ws = -1;
    if (!bs_gpu_stats) return 0;
    if (ws < 0) ws = bs_trial_process();
    static _Atomic unsigned seq;
    return ws && (atomic_fetch_add_explicit(&seq, 1, memory_order_relaxed) & 7u) == 7u;
}
void nvmtl_vk_pt_note(nvk_cmdbuf *c, uint32_t fs)
{
    if (!c || !c->pt_open || !c->pt_pool || c->pt_n >= 128) return;
    if (c->pt_use && c->pt_use->draw_map[c->pt_n].image) c->pt_use->draw_map[c->pt_n].fragment = fs;
    if (!fs) return;
    for (unsigned k = 0; k < 4; k++) { if (c->pt_fs[c->pt_n][k] == fs) return; if (!c->pt_fs[c->pt_n][k]) { c->pt_fs[c->pt_n][k] = fs; return; } }
}
/* Pass timer (R3): WindowServer only. A request is a touch of /tmp/nvmtl-passtime-request; the timer arms for 400
   passes when the file's mtime is newer than the request it last armed on (WindowServer, uid 88, cannot unlink a
   file another user made in the sticky /tmp, so the file stays). Checked every 250 ms while idle. */
int nvmtl_pt_armed(void)
{
    static uint64_t next; static struct timespec last;
    // A marker can outlive its diagnostic boot. Check permission before looking at the file or the clock.
    if (!bs_gpu_stats) return 0;
    if (g_pt_left > 0) return 1;
    const uint64_t now = clock_gettime_nsec_np(CLOCK_MONOTONIC_RAW);
    if (now < next || !bs_trial_process()) return 0;
    next = now + 250000000ull;
    static const char *path;   /* NVMTL_PASSTIME_REQUEST: another request file (host tests) */
    if (!path) { const char *e = getenv("NVMTL_PASSTIME_REQUEST"); path = e && *e ? e : "/tmp/nvmtl-passtime-request"; }
    struct stat st;
    if (stat(path, &st) == 0 && (st.st_mtimespec.tv_sec > last.tv_sec ||
        (st.st_mtimespec.tv_sec == last.tv_sec && st.st_mtimespec.tv_nsec > last.tv_nsec))) {
        last = st.st_mtimespec; g_pt_left = 400; nvlog("passtime: ARMED for 400 passes");
    }
    return g_pt_left > 0;
}
void nvmtl_vk_cmd_end_render(nvk_cmdbuf *c) {
    pvkCmdEndRenderPass(c->cb); c->in_rp = 0; c->coverage_pass = 0; c->clip_w = c->clip_h = 0;
    /* #124: a sampled depth target goes to SHADER_READ_ONLY_OPTIMAL, the layout its heap descriptor names. With Mesa
       9007 such an image has no HiZ on Xe2 without CCS, so ANV only flushes here; with HiZ it resolves.
       Colour needs no barrier: the render pass's final layout is already NVMTL_COLOUR_REST. */
    for (int k = 0; k < 2; k++) {
        nvk_image *d = (nvk_image *)c->pass_ds[k];
        c->pass_ds[k] = NULL;
        if (!d || !d->ds_sampled || d->layout != VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL) continue;
        img_to(c, d, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL,   /* img_to carries the pass's sample locations */
               VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT, VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_TRANSFER_READ_BIT,
               VK_PIPELINE_STAGE_EARLY_FRAGMENT_TESTS_BIT | VK_PIPELINE_STAGE_LATE_FRAGMENT_TESTS_BIT, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT);
    }
    // The slots still bound in the feedback-loop layout become plain bindings: the attachment leaves that layout
    // with the pass. Each rebind clears its bit.
    if (nvmtl_feedback_slots_any(c->coverage_feedback)) {
        nvmtl_bindtable *t = c->table;
        for (uint32_t i = 0; i < NVMTL_NTEX; i++) {
            nvmtl_slot *slot = &t->s[NVMTL_SET_FRAGMENT][NVMTL_NBUF + i];
            if (slot->kind == NVMTL_SLOT_TEX && slot->off)
                nvmtl_vk_bind_texture_view(c, NVMTL_SET_FRAGMENT, i, slot->h);
        }
        c->coverage_feedback[0] = c->coverage_feedback[1] = 0;
    }
    if (c->pt_open && c->pt_pool) { pvkCmdWriteTimestamp(c->cb, VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT, (VkQueryPool)c->pt_pool, 2 * c->pt_n + 1); c->pt_n++; c->pt_open = 0; if (c->pt_req && g_pt_left > 0) g_pt_left--; }
    (void)nvmtl_counter_flush(c); }

static void nvmtl_cmd_retire(nvk_cmdbuf *c)
{
    nvmtl_counter_retire(c);
    nvmtl_vk_cmd_retire_occlusion(c);
    if (c->pt_pool) { nvmtl_pt_pool_push((VkQueryPool)c->pt_pool); c->pt_pool = NULL; c->pt_n = 0; }   /* #920: abandoned or failed */
    if (c->timing_pool) {
        nvmtl_tspool_push((VkQueryPool)c->timing_pool);
        c->timing_pool = NULL;
    }
    for (unsigned i = 0; i < c->nfb; i++) pvkDestroyFramebuffer(g_dev, (VkFramebuffer)c->fbs[i], NULL);
    free(c->fbs); c->fbs = NULL; c->nfb = c->capfb = 0; c->fb = NULL;
    for (unsigned i = 0; i < c->nrv; i++) pvkDestroyImageView(g_dev, (VkImageView)c->rvs[i], NULL);
    free(c->rvs); c->rvs = NULL; c->nrv = c->caprv = 0;
    free(c->pclr); c->pclr = NULL; c->npclr = c->cappclr = 0;
    free(c->probe); c->probe = NULL; c->nprobe = c->capprobe = c->probe_from = c->probe_mark = 0;
    free(c->setkeys); c->setkeys = NULL; c->nsetkeys = 0;
    if (c->ndcache) {
        pthread_mutex_lock(&g_desc_lock);
        VkDescriptorSet back[NVMTL_DESC_BATCH_MAX]; unsigned nb = 0;
        for (unsigned i = 0; i < c->ndcache && i < NVMTL_DESC_BATCH_MAX; i++)
            if (!nvmtl_desc_recycle_put(&g_desc_recycle, c->dcachepool, c->dcache[i])) back[nb++] = (VkDescriptorSet)c->dcache[i];
        if (nb) pvkFreeDescriptorSets(g_dev, (VkDescriptorPool)c->dcachepool, nb, back);
        pthread_mutex_unlock(&g_desc_lock);
        c->ndcache = 0; c->dcachepool = NULL;
    }
    if (c->ndcache1) {   /* #405 B1 (0x40): the fragment layout's batch goes back to its own list */
        pthread_mutex_lock(&g_desc_lock);
        VkDescriptorSet back[NVMTL_DESC_BATCH_MAX]; unsigned nb = 0;
        for (unsigned i = 0; i < c->ndcache1 && i < NVMTL_DESC_BATCH_MAX; i++)
            if (!nvmtl_desc_recycle_put(&g_desc_recycle1, c->dcachepool1, c->dcache1[i])) back[nb++] = (VkDescriptorSet)c->dcache1[i];
        if (nb) pvkFreeDescriptorSets(g_dev, (VkDescriptorPool)c->dcachepool1, nb, back);
        pthread_mutex_unlock(&g_desc_lock);
        c->ndcache1 = 0; c->dcachepool1 = NULL;
    }
    if (c->nsets) {
        pthread_mutex_lock(&g_desc_lock);
        for (unsigned i = 0; i < c->nsets;) {
            VkDescriptorPool p = (VkDescriptorPool)c->sets[i].pool; VkDescriptorSet run[256]; unsigned n = 0;
            while (i < c->nsets && c->sets[i].pool == (void *)p && n < 256) {
                const unsigned lay = c->sets[i].lay; void *one = c->sets[i++].set;
                if (!nvmtl_desc_recycle_put(lay ? &g_desc_recycle1 : &g_desc_recycle, (void *)p, one)) run[n++] = (VkDescriptorSet)one;
            }
            if (n) pvkFreeDescriptorSets(g_dev, p, n, run);
        }
        pthread_mutex_unlock(&g_desc_lock);
    }
    free(c->sets); c->sets = NULL; c->nsets = c->capsets = 0; c->nobind = 0; c->skipped = 0;
    free(c->table); c->table = NULL;
    free(c->pt_use); c->pt_use = NULL;
    nvmtl_address_page *page = c->address_pages;
    const int keep = nvmtl_keep_verdict(c->wseq);
    while (page) { nvmtl_address_page *next = page->next;
        if (keep >= 0 && !(keep > 0 && nvmtl_keep_page_push(page))) { nvmtl_vk_buffer_destroy(&page->buffer); free(page); }
        page = next; }
    c->address_pages = NULL; c->address_count = 0;
    if (c->cb && c->pool) {
        VkCommandBuffer cb = (VkCommandBuffer)c->cb;
        pvkFreeCommandBuffers(g_dev, (VkCommandPool)c->pool, 1, &cb);
        if (keep >= 0 && !(keep > 0 && nvmtl_keep_pool_push((VkCommandPool)c->pool))) pvkDestroyCommandPool(g_dev, (VkCommandPool)c->pool, NULL);
        c->cb = NULL; c->pool = NULL;
    }
}

int nvmtl_vk_cmd_abandon(nvk_cmdbuf *c)
{
    if (g_state != 1 || !c || !c->cb) return 0;
    g_cmd_abandoned++;
    nvmtl_cmd_retire(c);
    return 0;
}

static pthread_mutex_t nvmtl_submit_mutex = PTHREAD_RECURSIVE_MUTEX_INITIALIZER;
void (*nvmtl_pre_submit_hook)(void);
void (*nvmtl_pre_release_hook)(void *);
typedef struct { nvk_cmdbuf cb; unsigned begun, n, fills, copies, nhold; unsigned long long bytes; void *hold[4]; } nvmtl_prologue;
static __thread nvmtl_prologue *g_pre_cur;
static _Atomic unsigned long long g_pre_subs, g_pre_copies, g_pre_fills, g_pre_bytes, g_pre_fail;
static int nvmtl_prologue_on(void)
{
    static int on = -1;
    if (on < 0) {
        const char *e = getenv("NVMTL_PRESUBMIT_PROLOGUE"); on = !(e && e[0] == '0');
        nvlog("vk: pre-submit prologue %s (NVMTL_PRESUBMIT_PROLOGUE=%s)", on ? "ON - managed uploads and zero fills ride the submit they serve"
              : "OFF - every managed upload is its own submit, as before b78", e ? e : "unset");
    }
    return on;
}
int nvmtl_vk_pre_open(void)
{
    nvmtl_prologue *p = g_pre_cur;
    if (!p || p->nhold >= sizeof p->hold / sizeof p->hold[0]) return 0;
    if (!p->begun) {
        if (nvmtl_vk_cmd_begin(NULL, &p->cb)) { g_pre_fail++; nvlog("vk: pre-submit prologue begin FAILED - this flush submits on its own"); return 0; }
        p->begun = 1;
        VkMemoryBarrier mb = { VK_STRUCTURE_TYPE_MEMORY_BARRIER, NULL, VK_ACCESS_MEMORY_WRITE_BIT, VK_ACCESS_TRANSFER_READ_BIT | VK_ACCESS_TRANSFER_WRITE_BIT };
        pvkCmdPipelineBarrier(p->cb.cb, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT, 0, 1, &mb, 0, NULL, 0, NULL);
    }
    return 1;
}
int nvmtl_vk_pre_copy(nvk_buffer *src, size_t srcOff, nvk_buffer *dst, size_t dstOff, size_t size)
{
    nvmtl_prologue *p = g_pre_cur;
    if (!p || !p->begun || !src || !dst) return -1;
    if (!size) return 0;
    if (srcOff > src->size || size > src->size - srcOff || dstOff > dst->size || size > dst->size - dstOff) return -1;
    if (p->fills && !p->copies) {
        VkMemoryBarrier mb = { VK_STRUCTURE_TYPE_MEMORY_BARRIER, NULL, VK_ACCESS_TRANSFER_WRITE_BIT, VK_ACCESS_TRANSFER_READ_BIT | VK_ACCESS_TRANSFER_WRITE_BIT };
        pvkCmdPipelineBarrier(p->cb.cb, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT, 0, 1, &mb, 0, NULL, 0, NULL);
    }
    VkBufferCopy bc = { srcOff, dstOff, size };
    pvkCmdCopyBuffer(p->cb.cb, (VkBuffer)src->buf, (VkBuffer)dst->buf, 1, &bc);
    p->n++; p->copies++; p->bytes += size;
    return 0;
}
int nvmtl_vk_pre_fill(nvk_buffer *b, size_t offset, size_t size, uint32_t word)
{
    nvmtl_prologue *p = g_pre_cur;
    if (!p || !p->begun || !b) return -1;
    if (!size) return 0;
    if ((offset | size) & 3 || offset > b->size || size > b->size - offset) return -1;
    pvkCmdFillBuffer(p->cb.cb, (VkBuffer)b->buf, offset, size, word);
    p->n++; p->fills++; p->bytes += size;
    return 0;
}
void nvmtl_vk_pre_hold(void *retained)
{
    nvmtl_prologue *p = g_pre_cur;
    if (p && retained && p->nhold < sizeof p->hold / sizeof p->hold[0]) p->hold[p->nhold++] = retained;
}
static void nvmtl_pre_drop(nvmtl_prologue *p)
{
    for (unsigned i = 0; i < p->nhold; i++) if (p->hold[i] && nvmtl_pre_release_hook) nvmtl_pre_release_hook(p->hold[i]);
    p->nhold = 0;
}
/* R6 texture park (plugin/nvmtl_tex_park.h): dead Private render-target images for the next texture of their key,
   under g_tpark_lock. NVMTL_NO_TEXREUSE=1 turns it off; it needs the pre-submit prologue for its clears. */
#define NVMTL_TPARK_BYTES (256ull << 20)
/* #922 SM2b: with texture memory by size bucket (bigsurf-metal-opt 0x800) the park is the plugin's BO cache, and iris
   bounds its BO cache by time only (refs/mesa-xe/src/gallium/drivers/iris/iris_bufmgr.c, cleanup_bo_cache), freeing
   under pressure. 256 MB was the binding limit for Stage Manager: Chess<->TextEdit switches park more than that, the
   oldest go, and the next switch takes those buckets from the kernel again (run 1121c, 19-27 times per 10 s). The
   byte cap rises to 1 GB; the 30 s age, NVMTL_TEX_PARK_N entries and the drain at a VRAM refusal still bound it.
   #970: NVMTL_TEX_PARK_N rose from 128 to 4096, so the byte cap is the bound: a window scene's 290 targets of distinct
   sizes stay parked for the next scene (run 1121h evicted 251-290 per 10 s and took as many from the kernel). */
#define NVMTL_TPARK_BYTES_BUCKET (1024ull << 20)
static pthread_mutex_t g_tpark_lock = PTHREAD_MUTEX_INITIALIZER;
static nvmtl_tex_park g_tpark = { .cap = NVMTL_TPARK_BYTES };
static _Atomic unsigned g_tpark_n;   /* entries, read without the lock to skip it when empty */
static _Atomic uint64_t g_tpark_parked, g_tpark_reused, g_tpark_evicted, g_tpark_expired, g_tpark_drained, g_tpark_clears[3];
static uint64_t tpark_cap(void) { return (g_opt & NVMTL_OPT_MEM_BUCKET) ? NVMTL_TPARK_BYTES_BUCKET : NVMTL_TPARK_BYTES; }   /* #922 SM2b */
/* #978: the compositor's parked images do not go by age. A window scene comes back after any pause (the Surface's log
   of 2026-11-21: 320 entries expired in 24 windows, 466 images from the kernel; a scene after a pause took 109 in
   98.69 ms, as a cold one does), so there the byte cap and memory pressure are the bounds. Every other process keeps
   NVMTL_TEX_PARK_AGE_NS (NVMTL_TEX_PARK_AGE_MS sets another age, for host tests). */
static uint64_t tpark_age(void)
{
    static uint64_t age;
    if (!age) {
        const char *e = getenv("NVMTL_TEX_PARK_AGE_MS"); const long long ms = e ? atoll(e) : 0;
        const int ws = bs_trial_process();
        age = ws ? UINT64_MAX : ms > 0 ? (uint64_t)ms * 1000000ull : NVMTL_TEX_PARK_AGE_NS;
        if (ws) nvlog("texture park: the compositor's parked images do not go by age (#978); the byte cap and memory pressure bound them");
        else nvlog("texture park: parked images go after %llu ms (NVMTL_TEX_PARK_AGE_MS=%s)", (unsigned long long)(age / 1000000ull), e ?: "unset");
    }
    return age;
}
static int tpark_on(void)
{
    static int on = -1;
    if (on < 0) { on = !getenv("NVMTL_NO_TEXREUSE") && nvmtl_prologue_on();
        nvlog("texture park: %s (NVMTL_NO_TEXREUSE=%s)", on ? "a dead Private render target's image serves the next texture of its key"
              : "OFF - every dead texture's image is freed", getenv("NVMTL_NO_TEXREUSE") ?: "unset"); }
    return on;
}
/* parked, reused, evicted, expired, drained, clears in buffer / in prologue / at once (tests/TexBucketTests.m) */
void nvmtl_vk_tex_park_counts(uint64_t out[8])
{
    out[0] = atomic_load(&g_tpark_parked); out[1] = atomic_load(&g_tpark_reused); out[2] = atomic_load(&g_tpark_evicted);
    out[3] = atomic_load(&g_tpark_expired); out[4] = atomic_load(&g_tpark_drained);
    for (unsigned k = 0; k < 3; k++) out[5 + k] = atomic_load(&g_tpark_clears[k]);
}
/* #922 SM2b: entries and bytes the park holds now, for the SM0 cpu: line */
void nvmtl_vk_tex_park_held(uint64_t out[2])
{
    out[0] = atomic_load_explicit(&g_tpark_n, memory_order_relaxed);
    out[1] = atomic_load_explicit(&g_ab[NVMTL_AB_TPARK], memory_order_relaxed);
}
static void tpark_census(const char *what)
{
    const uint64_t n = atomic_load(&g_tpark_parked) + atomic_load(&g_tpark_reused);
    if (n & (n - 1)) return;
    nvlog("texture park (%s): %llu parked, %llu reused, %llu evicted, %llu expired, %llu drained; clears %llu in buffer, %llu in prologue, "
          "%llu at once; %u held", what, (unsigned long long)atomic_load(&g_tpark_parked), (unsigned long long)atomic_load(&g_tpark_reused),
          (unsigned long long)atomic_load(&g_tpark_evicted), (unsigned long long)atomic_load(&g_tpark_expired),
          (unsigned long long)atomic_load(&g_tpark_drained), (unsigned long long)atomic_load(&g_tpark_clears[0]),
          (unsigned long long)atomic_load(&g_tpark_clears[1]), (unsigned long long)atomic_load(&g_tpark_clears[2]), atomic_load(&g_tpark_n));
}
static void nvmtl_image_destroy_body(nvk_image *i, int keep_mem);
/* #988: time the destroy batches on their actual thread. The reporting window takes totals and maxima together. */
static pthread_mutex_t g_tpark_cost_lock = PTHREAD_MUTEX_INITIALIZER;
static nvmtl_tpark_cost g_tpark_cost[NVMTL_TP_FREE_N];
void nvmtl_vk_tex_park_cost_take(nvmtl_tpark_cost out[NVMTL_TP_FREE_N])
{
    pthread_mutex_lock(&g_tpark_cost_lock);
    memcpy(out, g_tpark_cost, sizeof g_tpark_cost);
    memset(g_tpark_cost, 0, sizeof g_tpark_cost);
    pthread_mutex_unlock(&g_tpark_cost_lock);
}
static void tpark_free(nvk_image *gone, unsigned n, unsigned reason)
{
    if (!n) return;
    const uint64_t start = NVMTL_CPU_NS();
    for (unsigned k = 0; k < n; k++) {
        if (gone[k].img) nvmtl_vk_image_destroy(&gone[k]);
        else nvmtl_image_destroy_body(&gone[k], 0);   /* an unbound reserve BO */
    }
    const uint64_t ns = NVMTL_CPU_NS() - start;
    pthread_mutex_lock(&g_tpark_cost_lock);
    g_tpark_cost[reason].ns += ns;
    if (ns > g_tpark_cost[reason].max_ns) g_tpark_cost[reason].max_ns = ns;
    pthread_mutex_unlock(&g_tpark_cost_lock);
}
static dispatch_queue_t tpark_retire_queue(void)
{
    static dispatch_queue_t queue;
    static dispatch_once_t once;
    dispatch_once(&once, ^{
        queue = dispatch_queue_create("org.bigsurf.nvmtl.texture-retire",
                    dispatch_queue_attr_make_with_qos_class(DISPATCH_QUEUE_SERIAL, QOS_CLASS_UTILITY, 0));
    });
    return queue;
}
static void tpark_wait_retired(void)
{
    dispatch_sync(tpark_retire_queue(), ^{});
}
/* Warm one BO after repeat demand empties its size/type bucket. Spares use the park's cap, LRU and pressure
   path. The reservation charges room before the worker calls Vulkan; at most one allocation is in flight. */
static uint8_t g_tpark_reuse_demand[NVMTL_TEX_PARK_BS * NVMTL_TEX_PARK_MT];
static uint8_t g_tpark_cold_learned[NVMTL_TEX_PARK_BS * NVMTL_TEX_PARK_MT];
static uint64_t g_tpark_last_cold[NVMTL_TEX_PARK_BS * NVMTL_TEX_PARK_MT];
#define NVMTL_TPARK_COLD_GAP_NS 1000000000ull
static uint64_t g_tpark_reserved;
static uint32_t g_tpark_reserved_slot;
static unsigned g_tpark_reclaims;
static _Atomic uint64_t g_tpark_spare_made, g_tpark_spare_taken;
/* #880: one explicitly armed WindowServer scene, for the measured 14 MiB/type-0 bucket only.
   Append under the existing pool lock, drain through the existing frame report. */
#define TPARK_TRACE_BYTES (14ull << 20)
#define TPARK_TRACE_LIMIT 128
enum { TP_TRACE_ENQUEUE, TP_TRACE_START, TP_TRACE_ALLOC_BEGIN, TP_TRACE_ALLOC_END,
       TP_TRACE_PARK, TP_TRACE_CANCEL, TP_TRACE_CONSUME, TP_TRACE_RETIRE, TP_TRACE_FOREGROUND };
enum { TP_CANCEL_PRESSURE = 1, TP_CANCEL_DEVICE = 2, TP_CANCEL_REAL_ENTRY = 4,
       TP_CANCEL_CAP = 8, TP_CANCEL_ALLOC = 16 };
typedef struct {
    uint64_t generation, tick, begin, end, parked_bytes;
    int value, type;
    unsigned stage;
} tpark_trace_row;
static tpark_trace_row g_tpark_trace[TPARK_TRACE_LIMIT];
static _Atomic uint64_t g_tpark_trace_until;
static _Atomic uint64_t g_fence_until_ticks;
uint64_t nvmtl_vk_fence_deadline(uint64_t created)
{
    const uint64_t end = atomic_load_explicit(&g_fence_until_ticks, memory_order_relaxed);
    return created < end ? end : 0;
}
static uint64_t g_tpark_trace_next, g_tpark_trace_pending, g_tpark_trace_parked, g_tpark_trace_dropped;
static void *g_tpark_trace_mem;
static unsigned g_tpark_trace_count, g_tpark_trace_read;
static uint64_t g_tpark_trace_dropped_read;
static int tpark_trace_active(uint64_t bytes, uint32_t mtype1)
{
    if (bytes != TPARK_TRACE_BYTES || mtype1 != 1) return 0;
    const uint64_t deadline = atomic_load_explicit(&g_tpark_trace_until, memory_order_relaxed);
    return deadline && clock_gettime_nsec_np(CLOCK_UPTIME_RAW) < deadline;
}
static void tpark_trace_add_locked(unsigned stage, uint64_t generation, uint64_t tick,
                                   uint64_t begin, uint64_t end, int value, int type)
{
    if (g_tpark_trace_count == TPARK_TRACE_LIMIT) { g_tpark_trace_dropped++; return; }
    g_tpark_trace[g_tpark_trace_count++] = (tpark_trace_row){
        generation, tick, begin, end, g_tpark.bytes, value, type, stage
    };
}
static void tpark_trace_step_locked(unsigned stage, uint64_t generation, int result)
{
    if (generation) tpark_trace_add_locked(stage, generation, mach_absolute_time(), 0, 0, result, 0);
}
static void tpark_trace_removed_locked(const nvk_image *images, unsigned count, unsigned stage, int reason)
{
    if (!g_tpark_trace_mem) return;
    for (unsigned i = 0; i < count; ++i) {
        if (images[i].mem != g_tpark_trace_mem) continue;
        tpark_trace_step_locked(stage, g_tpark_trace_parked, reason);
        g_tpark_trace_mem = NULL;
        g_tpark_trace_parked = 0;
        break;
    }
}
static void tpark_trace_report(void)
{
    if (!bs_trial_process()) return;
    if (!atomic_load_explicit(&g_tpark_trace_until, memory_order_relaxed) &&
        !access("/tmp/nvmtl-reserve-trace-request", F_OK)) {
        const uint64_t now = clock_gettime_nsec_np(CLOCK_UPTIME_RAW);
        uint64_t off = 0;
        if (atomic_compare_exchange_strong(&g_tpark_trace_until, &off, now + 150000000000ull)) {
            mach_timebase_info_data_t tb;
            mach_timebase_info(&tb);
            const uint64_t fence_end = mach_absolute_time() + 150000000000ull * tb.denom / tb.numer;
            atomic_store_explicit(&g_fence_until_ticks, fence_end, memory_order_relaxed);
            nvlog_uncapped("#880 reserve trace armed start-ns=%llu bytes=%llu type=0 limit=%u",
                           (unsigned long long)now, TPARK_TRACE_BYTES, TPARK_TRACE_LIMIT);
        }
    }
    if (!atomic_load_explicit(&g_tpark_trace_until, memory_order_relaxed)) return;
    static const char *const names[] = { "enqueue", "worker-start", "alloc-begin", "alloc-end",
                                       "park", "cancel", "consume", "retire", "foreground" };
    tpark_trace_row rows[TPARK_TRACE_LIMIT];
    pthread_mutex_lock(&g_tpark_lock);
    const unsigned from = g_tpark_trace_read, to = g_tpark_trace_count;
    memcpy(rows, g_tpark_trace + from, (to - from) * sizeof(*rows));
    g_tpark_trace_read = to;
    const uint64_t dropped = g_tpark_trace_dropped;
    const int new_drops = dropped != g_tpark_trace_dropped_read;
    g_tpark_trace_dropped_read = dropped;
    pthread_mutex_unlock(&g_tpark_lock);
    for (unsigned i = 0; i < to - from; ++i) {
        const tpark_trace_row *r = &rows[i];
        nvlog_uncapped("#880 reserve trace event=%s serial=%u generation=%llu tick=%llu begin=%llu end=%llu"
                       " slot=%u bytes=%llu type=0 actual-type=%d value=%d parked-bytes=%llu",
                       names[r->stage], from + i + 1, r->generation, r->tick, r->begin, r->end,
                       nvmtl_tex_park_bslot(TPARK_TRACE_BYTES, 1), TPARK_TRACE_BYTES, r->type, r->value, r->parked_bytes);
    }
    if (new_drops) nvlog_uncapped("#880 reserve trace dropped=%llu", (unsigned long long)dropped);
}
static void tpark_trace_foreground(const nvmtl_kmem_slow *event)
{
    pthread_mutex_lock(&g_tpark_lock);
    tpark_trace_add_locked(TP_TRACE_FOREGROUND, event->reservation, event->reservation_tick,
                          event->begin, event->end, event->result, event->actual_type);
    pthread_mutex_unlock(&g_tpark_lock);
}
static int tpark_trace_cancel_locked(uint32_t slot, uint64_t bytes)
{
    int reason = 0;
    if (g_tpark_reclaims) reason |= TP_CANCEL_PRESSURE;
    if (g_state != 1) reason |= TP_CANCEL_DEVICE;
    if (g_tpark.btail[slot]) reason |= TP_CANCEL_REAL_ENTRY;
    if (g_tpark.n == NVMTL_TEX_PARK_N || g_tpark.bytes + bytes > tpark_cap()) reason |= TP_CANCEL_CAP;
    return reason;
}
static int tpark_learned_locked(uint32_t slot)
{
    return g_tpark_reuse_demand[slot] >= 2 || g_tpark_cold_learned[slot];
}
static void tpark_warm_locked(uint64_t bytes, uint32_t mtype1, int reused)
{
    if (!mtype1 || !g_mm.unified || tpark_age() != UINT64_MAX
        || !(g_opt & NVMTL_OPT_MEM_BUCKET) || g_tpark_reclaims) return;
    const uint32_t slot = nvmtl_tex_park_bslot(bytes, mtype1);
    if (reused && g_tpark_reuse_demand[slot] < 2) g_tpark_reuse_demand[slot]++;
    if (!tpark_learned_locked(slot) || g_tpark.btail[slot] || g_tpark_reserved || g_tpark.n == NVMTL_TEX_PARK_N
        || g_tpark.bytes + bytes > tpark_cap()) return;
    g_tpark_reserved = bytes;
    g_tpark_reserved_slot = slot;
    const uint64_t trace = tpark_trace_active(bytes, mtype1) ? ++g_tpark_trace_next : 0;
    if (trace) {
        g_tpark_trace_pending = trace;
        tpark_trace_step_locked(TP_TRACE_ENQUEUE, trace, 0);
    }
    dispatch_async(tpark_retire_queue(), ^{
        const uint64_t worker_start = trace ? mach_absolute_time() : 0;
        const VkMemoryAllocateInfo mai = { VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO, NULL, bytes, mtype1 - 1 };
        VkDeviceMemory mem = VK_NULL_HANDLE;
        pthread_mutex_lock(&g_tpark_lock);
        const int warm = !g_tpark_reclaims && !g_tpark.btail[slot] && g_state == 1;
        const int skipped = trace && !warm ? tpark_trace_cancel_locked(slot, bytes) : 0;
        if (trace) tpark_trace_add_locked(TP_TRACE_START, trace, worker_start, 0, 0, skipped, 0);
        pthread_mutex_unlock(&g_tpark_lock);
        uint64_t begin = trace && warm ? mach_absolute_time() : 0;
        VkResult result = warm ? pvkAllocateMemory(g_dev, &mai, NULL, &mem) : VK_NOT_READY;
        const uint64_t end = trace && warm ? mach_absolute_time() : 0;
        if (result != VK_SUCCESS) mem = VK_NULL_HANDLE;

        pthread_mutex_lock(&g_tpark_lock);
        if (begin) {
            tpark_trace_add_locked(TP_TRACE_ALLOC_BEGIN, trace, begin, 0, 0, 0, 0);
            tpark_trace_add_locked(TP_TRACE_ALLOC_END, trace, end, begin, end, result, 0);
        }
        g_tpark.cap = tpark_cap();
        if (mem && g_state == 1 && !g_tpark_reclaims && !g_tpark.btail[slot]
            && g_tpark.n < NVMTL_TEX_PARK_N && g_tpark.bytes + bytes <= g_tpark.cap) {
            /* A zero key can never match a real texture. The exact size/type index can take it as raw memory. */
            const nvmtl_tex_park_key key = {0};
            const nvk_image spare = { .mem = mem, .alloc = bytes, .mtype1 = mtype1 };
            nvk_image unused[NVMTL_TEX_PARK_OUT];
            (void)nvmtl_tex_park_put_typed(&g_tpark, &key, spare, bytes, mtype1,
                                          clock_gettime_nsec_np(CLOCK_UPTIME_RAW), unused);
            g_alloc_bytes += bytes; ab_move(ab_img(&spare), bytes, 0);
            g_vram_bytes += bytes; g_img_align += (bytes + 65535ull) & ~65535ull;
            (void)kmem_bucket_class(bytes, mtype1);
            nvmtl_vk_budget_charge(bytes);
            atomic_store(&g_tpark_n, g_tpark.n);
            atomic_store_explicit(&g_ab[NVMTL_AB_TPARK], g_tpark.bytes, memory_order_relaxed);
            atomic_fetch_add_explicit(&g_tpark_spare_made, 1, memory_order_release);
            if (trace) {
                g_tpark_trace_mem = mem;
                g_tpark_trace_parked = trace;
                tpark_trace_step_locked(TP_TRACE_PARK, trace, 0);
            }
            mem = VK_NULL_HANDLE;
        } else if (trace) {
            tpark_trace_step_locked(TP_TRACE_CANCEL, trace, skipped | tpark_trace_cancel_locked(slot, bytes) |
                                   (warm && result != VK_SUCCESS ? TP_CANCEL_ALLOC : 0));
        }
        if (mem) {
            pthread_mutex_unlock(&g_tpark_lock);
            pvkFreeMemory(g_dev, mem, NULL);
            pthread_mutex_lock(&g_tpark_lock);
        }
        if (trace) g_tpark_trace_pending = 0;
        g_tpark_reserved = 0;
        pthread_mutex_unlock(&g_tpark_lock);
    });
}
/* A bucket can repeatedly grow without its live images ever returning a reuse hit.
   Only count successful, newly allocated bucket-backed images after bind and view creation.
   Learn cold demand across distinct bursts, so a one-off series of allocations does
   not allocate a reserve alongside its foreground requests. */
static void tpark_note_foreground(const nvk_image *image)
{
    if (!image->mtype1 || image->park_dirty || !g_mm.unified || tpark_age() != UINT64_MAX) return;
    pthread_mutex_lock(&g_tpark_lock);
    if (!g_tpark_reclaims) {
        const uint32_t slot = nvmtl_tex_park_bslot(image->alloc, image->mtype1);
        const uint64_t now = clock_gettime_nsec_np(CLOCK_UPTIME_RAW);
        const uint64_t last = g_tpark_last_cold[slot];
        g_tpark_last_cold[slot] = now;
        if (last && now - last >= NVMTL_TPARK_COLD_GAP_NS) {
            g_tpark_cold_learned[slot] = 1;
            tpark_warm_locked(image->alloc, image->mtype1, 0);
        }
    }
    pthread_mutex_unlock(&g_tpark_lock);
}
static void tpark_reclaim_begin(void)
{
    pthread_mutex_lock(&g_tpark_lock);
    g_tpark_reclaims++;
    memset(g_tpark_reuse_demand, 0, sizeof g_tpark_reuse_demand);
    memset(g_tpark_cold_learned, 0, sizeof g_tpark_cold_learned);
    memset(g_tpark_last_cold, 0, sizeof g_tpark_last_cold);
    pthread_mutex_unlock(&g_tpark_lock);
}
static void tpark_reclaim_end(void)
{
    pthread_mutex_lock(&g_tpark_lock);
    g_tpark_reclaims--;
    pthread_mutex_unlock(&g_tpark_lock);
}
void nvmtl_vk_tex_park_spares(uint64_t out[2])
{
    out[0] = atomic_load_explicit(&g_tpark_spare_made, memory_order_acquire);
    out[1] = atomic_load_explicit(&g_tpark_spare_taken, memory_order_relaxed);
}
/* The park no longer owns the removed images. Submit under its lock so a drain sees every earlier removal.
   Their memory remains charged until the worker destroys them. */
static void tpark_retire(const nvk_image *gone, unsigned n, unsigned reason, _Atomic uint64_t *count)
{
    if (!n) return;
    tpark_trace_removed_locked(gone, n, TP_TRACE_RETIRE, (int)reason);
    __block struct { nvk_image images[NVMTL_TEX_PARK_OUT]; } batch;
    memcpy(batch.images, gone, n * sizeof *gone);
    dispatch_async(tpark_retire_queue(), ^{ tpark_free(batch.images, n, reason); });
    atomic_fetch_add_explicit(count, n, memory_order_relaxed);
}
static void tpark_expire(void)
{
    if (!atomic_load_explicit(&g_tpark_n, memory_order_relaxed)) return;
    const uint64_t age = tpark_age();
    if (age == UINT64_MAX) return;   /* #978: the compositor */
    nvk_image gone[NVMTL_TEX_PARK_OUT]; unsigned n;
    do {   /* NVMTL_TEX_PARK_OUT at a time (#970) */
        pthread_mutex_lock(&g_tpark_lock);
        n = nvmtl_tex_park_expire_age(&g_tpark, clock_gettime_nsec_np(CLOCK_UPTIME_RAW), age, gone);
        atomic_store(&g_tpark_n, g_tpark.n); atomic_store_explicit(&g_ab[NVMTL_AB_TPARK], g_tpark.bytes, memory_order_relaxed);
        tpark_retire(gone, n, NVMTL_TP_FREE_EXPIRY, &g_tpark_expired);
        pthread_mutex_unlock(&g_tpark_lock);
    } while (n == NVMTL_TEX_PARK_OUT);
}
/* Empties the park and destroys its images on the calling thread; *bytes gets their allocation sizes. The caller
   brackets it with tpark_reclaim_begin/end so texture returns and warm spares cannot refill it between batches. */
static unsigned tpark_drain_inline(uint64_t *bytes)
{
    nvk_image gone[NVMTL_TEX_PARK_OUT]; unsigned n, all = 0;
    uint64_t sum = 0;
    do {   /* NVMTL_TEX_PARK_OUT at a time (#970) */
        pthread_mutex_lock(&g_tpark_lock);
        n = nvmtl_tex_park_drain(&g_tpark, gone);
        tpark_trace_removed_locked(gone, n, TP_TRACE_RETIRE, NVMTL_TP_FREE_DRAIN);
        atomic_store(&g_tpark_n, g_tpark.n); atomic_store_explicit(&g_ab[NVMTL_AB_TPARK], g_tpark.bytes, memory_order_relaxed);
        pthread_mutex_unlock(&g_tpark_lock);
        for (unsigned k = 0; k < n; k++) sum += gone[k].alloc;
        tpark_free(gone, n, NVMTL_TP_FREE_DRAIN); all += n;
    } while (n == NVMTL_TEX_PARK_OUT);
    atomic_fetch_add_explicit(&g_tpark_drained, all, memory_order_relaxed);
    if (bytes) *bytes = sum;
    return all;
}
/* The VRAM wall refused an allocation: free parked and retired images before the allocation path continues. */
static void tpark_drain(void)
{
    tpark_reclaim_begin();
    const unsigned all = tpark_drain_inline(NULL);
    tpark_wait_retired();
    tpark_reclaim_end();
    if (all) nvlog("texture park: VRAM wall refused - drained %u parked textures", all);
}
/* #978: the system is short of memory. A warning leaves the park half its byte cap, the oldest images go first; a
   critical one empties it. The images go as the expired and evicted ones do: taken out under g_tpark_lock,
   NVMTL_TEX_PARK_OUT at a time, destroyed outside it. It runs on the pressure source's queue (a host test calls it), so
   never inside a caller that is encoding. */
static _Atomic uint64_t g_tpark_pressured, g_tpark_pressures;
void nvmtl_vk_tex_park_pressure(int critical)
{
    if (g_state != 1) return;
    tpark_reclaim_begin();
    atomic_fetch_add(&g_tpark_pressures, 1);
    const uint64_t keep = critical ? 0 : tpark_cap() / 2, before = atomic_load_explicit(&g_ab[NVMTL_AB_TPARK], memory_order_relaxed);
    nvk_image gone[NVMTL_TEX_PARK_OUT]; unsigned n, all = 0;
    do {
        pthread_mutex_lock(&g_tpark_lock);
        n = nvmtl_tex_park_trim(&g_tpark, keep, gone);
        tpark_trace_removed_locked(gone, n, TP_TRACE_RETIRE, NVMTL_TP_FREE_PRESSURE);
        atomic_store(&g_tpark_n, g_tpark.n); atomic_store_explicit(&g_ab[NVMTL_AB_TPARK], g_tpark.bytes, memory_order_relaxed);
        pthread_mutex_unlock(&g_tpark_lock);
        tpark_free(gone, n, NVMTL_TP_FREE_PRESSURE); all += n;
    } while (n == NVMTL_TEX_PARK_OUT);
    tpark_wait_retired();
    tpark_reclaim_end();
    atomic_fetch_add_explicit(&g_tpark_pressured, all, memory_order_relaxed);
    const uint64_t after = atomic_load_explicit(&g_ab[NVMTL_AB_TPARK], memory_order_relaxed);
    nvlog("texture park: memory pressure (%s) - %u parked textures and %llu MB freed, %llu MB kept (%llu so far in %llu events)",
          critical ? "critical" : "warning", all, (unsigned long long)((before > after ? before - after : 0) >> 20),
          (unsigned long long)(after >> 20), (unsigned long long)atomic_load(&g_tpark_pressured), (unsigned long long)atomic_load(&g_tpark_pressures));
}
/* images a memory-pressure event took from the park so far [0], and the events [1] */
void nvmtl_vk_tex_park_pressure_counts(uint64_t out[2])
{
    out[0] = atomic_load(&g_tpark_pressured); out[1] = atomic_load(&g_tpark_pressures);
}
/* The source, made when the process parks its first image. */
static dispatch_source_t g_tpark_psrc;
static void tpark_pressure_watch(void)
{
    static dispatch_once_t once;
    dispatch_once(&once, ^{
        g_tpark_psrc = dispatch_source_create(DISPATCH_SOURCE_TYPE_MEMORYPRESSURE, 0, DISPATCH_MEMORYPRESSURE_WARN | DISPATCH_MEMORYPRESSURE_CRITICAL,
                                              dispatch_get_global_queue(QOS_CLASS_UTILITY, 0));
        if (!g_tpark_psrc) { nvlog("texture park: no memory-pressure source - parked images go by age and cap only"); return; }
        dispatch_source_set_event_handler(g_tpark_psrc, ^{
            nvmtl_vk_tex_park_pressure((dispatch_source_get_data(g_tpark_psrc) & DISPATCH_MEMORYPRESSURE_CRITICAL) != 0);
        });
        dispatch_resume(g_tpark_psrc);
    });
}
int nvmtl_vk_tex_park_take(const nvmtl_tex_park_key *key, nvk_image *out)
{
    if (g_state != 1 || !tpark_on()) return -1;
    tpark_expire();
    if (!atomic_load_explicit(&g_tpark_n, memory_order_relaxed)) return -1;
    pthread_mutex_lock(&g_tpark_lock);
    const int hit = nvmtl_tex_park_take(&g_tpark, key, out);
    if (hit) tpark_warm_locked(out->alloc, out->mtype1, 1);
    atomic_store(&g_tpark_n, g_tpark.n); atomic_store_explicit(&g_ab[NVMTL_AB_TPARK], g_tpark.bytes, memory_order_relaxed);
    pthread_mutex_unlock(&g_tpark_lock);
    if (!hit) return -1;
    /* Never used: no layout, and still the fresh pages it was made with (a new image reads zero) - unless its memory
       came from another image (#922 SM2), which leaves it marked until its first use. */
    out->park_dirty = out->park_dirty || out->layout != VK_IMAGE_LAYOUT_UNDEFINED;
    atomic_fetch_add(&g_tpark_reused, 1); tpark_census("reuse");
    return 0;
}
int nvmtl_vk_tex_park_put(const nvmtl_tex_park_key *key, nvk_image *i)
{
    if (g_state != 1 || !tpark_on() || !i || !i->img || i->placed || !i->mem || i->bw > 1) return -1;
    tpark_expire();
    nvmtl_vk_image_upload_barrier(i);   /* an async upload finishes before another texture owns the image (#96) */
    nvk_image gone[NVMTL_TEX_PARK_OUT]; int n;
    for (;;) {   /* -2: NVMTL_TEX_PARK_OUT evicted and more must go (#970) */
        pthread_mutex_lock(&g_tpark_lock);
        /* The caller destroys a refused image. Reclaim must be able to empty the park while textures return. */
        if (g_tpark_reclaims) {
            pthread_mutex_unlock(&g_tpark_lock);
            return -1;
        }
        g_tpark.cap = tpark_cap() - g_tpark_reserved;
        n = nvmtl_tex_park_put_typed(&g_tpark, key, *i, i->alloc, i->sysmem ? 0 : i->mtype1, clock_gettime_nsec_np(CLOCK_UPTIME_RAW), gone);
        atomic_store(&g_tpark_n, g_tpark.n); atomic_store_explicit(&g_ab[NVMTL_AB_TPARK], g_tpark.bytes, memory_order_relaxed);
        if (n == -2) tpark_retire(gone, NVMTL_TEX_PARK_OUT, NVMTL_TP_FREE_CAP, &g_tpark_evicted);
        else if (n > 0) tpark_retire(gone, (unsigned)n, NVMTL_TP_FREE_CAP, &g_tpark_evicted);
        pthread_mutex_unlock(&g_tpark_lock);
        if (n != -2) break;
    }
    if (n < 0) return -1;
    memset(i, 0, sizeof *i);
    tpark_pressure_watch();   /* #978 */
    atomic_fetch_add(&g_tpark_parked, 1); tpark_census("park");
    return 0;
}
/* #922 SM2: the memory of the oldest parked image of this bucket and memory type; the image and its views go.
   On unified WindowServer, an empty bucket can borrow from the next size. Keep the actual allocation size so a
   borrowed image returns its memory to that same larger bucket. */
static uint64_t tpark_take_bucket(uint64_t bucket, uint32_t mtype1, void **mem, nvmtl_kmem_slow *event)
{
    if (g_state != 1) return 0;
    tpark_expire();
    const int tracing = tpark_trace_active(bucket, mtype1);
    if (!atomic_load_explicit(&g_tpark_n, memory_order_relaxed) && !tracing) {
        event->lookup = NVMTL_KMEM_LOOKUP_EMPTY;
        return 0;
    }
    nvk_image e;
    pthread_mutex_lock(&g_tpark_lock);
    int hit = nvmtl_tex_park_take_bucket(&g_tpark, bucket, mtype1, &e);
    if (!hit) {
        const int borrow = g_mm.unified && tpark_age() == UINT64_MAX;
        if (borrow) hit = nvmtl_tex_park_take_bucket(&g_tpark, nvmtl_tex_park_bucket(bucket + 1), mtype1, &e);
        if (!hit) {
            const uint32_t slot = nvmtl_tex_park_bslot(bucket, mtype1);
            event->lookup = borrow ? NVMTL_KMEM_LOOKUP_MISSED_BORROW : NVMTL_KMEM_LOOKUP_NO_BORROW;
            if (tracing && g_tpark_trace_pending) {
                event->reservation = g_tpark_trace_pending;
                event->reservation_tick = mach_absolute_time();
            }
            if (!borrow) event->warm = NVMTL_KMEM_WARM_DISABLED;
            else if (g_tpark_reclaims) event->warm = NVMTL_KMEM_WARM_RECLAIM;
            else if (g_tpark_reserved)
                event->warm = g_tpark_reserved_slot == slot ? NVMTL_KMEM_WARM_THIS : NVMTL_KMEM_WARM_OTHER;
            else if (!tpark_learned_locked(slot)) event->warm = NVMTL_KMEM_WARM_COLD;
            else if (g_tpark.n == NVMTL_TEX_PARK_N || g_tpark.bytes + bucket > tpark_cap())
                event->warm = NVMTL_KMEM_WARM_CAP;
            else event->warm = NVMTL_KMEM_WARM_UNSCHEDULED;
        }
    }
    if (hit) {
        if (!e.img) {
            tpark_trace_removed_locked(&e, 1, TP_TRACE_CONSUME, e.alloc == bucket ? 0 : 1);
            atomic_fetch_add_explicit(&g_tpark_spare_taken, 1, memory_order_relaxed);
        }
        if (e.alloc == bucket) tpark_warm_locked(bucket, mtype1, 1);
    }
    atomic_store(&g_tpark_n, g_tpark.n); atomic_store_explicit(&g_ab[NVMTL_AB_TPARK], g_tpark.bytes, memory_order_relaxed);
    pthread_mutex_unlock(&g_tpark_lock);
    if (!hit) return 0;
    *mem = e.mem;
    const uint64_t bytes = e.alloc;
    nvmtl_image_destroy_body(&e, 1);
    { const uint64_t n = atomic_load(&g_mb_reused) + 1;
      if (!(n & (n - 1))) nvlog("texture memory by bucket (#922 SM2): %llu reused from parked images, %llu allocated in their bucket "
                                "(%llu MB, %llu MB of it bucket slack); this one %llu KB for %llu KB", (unsigned long long)n,
                                (unsigned long long)atomic_load(&g_mb_new), (unsigned long long)(atomic_load(&g_mb_new_bytes) >> 20),
                                (unsigned long long)(atomic_load(&g_mb_slack_bytes) >> 20), (unsigned long long)(bytes >> 10), (unsigned long long)(bucket >> 10)); }
    return bytes;
}
typedef struct { VkImage img; uint32_t layout; } nvmtl_tpark_clear;
/* Zero every level and layer of a colour image outside a render pass; it returns to the layout it had. */
static void nvmtl_tpark_clear_record(VkCommandBuffer cb, VkImage img, uint32_t layout)
{
    /* #922 SM2: an image made over reused memory has no layout yet; its clear leaves it GENERAL (nvmtl_vk_tex_park_use) */
    const uint32_t after = layout == VK_IMAGE_LAYOUT_UNDEFINED ? VK_IMAGE_LAYOUT_GENERAL : layout;
    const VkImageSubresourceRange r = { VK_IMAGE_ASPECT_COLOR_BIT, 0, VK_REMAINING_MIP_LEVELS, 0, VK_REMAINING_ARRAY_LAYERS };
    VkImageMemoryBarrier b0 = { VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER, NULL, VK_ACCESS_MEMORY_READ_BIT | VK_ACCESS_MEMORY_WRITE_BIT,
        VK_ACCESS_TRANSFER_WRITE_BIT, (VkImageLayout)layout, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_QUEUE_FAMILY_IGNORED,
        VK_QUEUE_FAMILY_IGNORED, img, r };
    pvkCmdPipelineBarrier(cb, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT, 0, 0, NULL, 0, NULL, 1, &b0);
    const VkClearColorValue zero = {{ 0, 0, 0, 0 }};
    pvkCmdClearColorImage(cb, img, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, &zero, 1, &r);
    VkImageMemoryBarrier b1 = { VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER, NULL, VK_ACCESS_TRANSFER_WRITE_BIT,
        VK_ACCESS_MEMORY_READ_BIT | VK_ACCESS_MEMORY_WRITE_BIT, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, (VkImageLayout)after,
        VK_QUEUE_FAMILY_IGNORED, VK_QUEUE_FAMILY_IGNORED, img, r };
    pvkCmdPipelineBarrier(cb, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, 0, 0, NULL, 0, NULL, 1, &b1);
}
void nvmtl_vk_tex_park_use(nvk_cmdbuf *c, nvk_image *i)
{
    if (!i || !i->park_dirty || g_state != 1) return;
    i->park_dirty = 0;
    const uint32_t was = i->layout;
    if (was == VK_IMAGE_LAYOUT_UNDEFINED) i->layout = VK_IMAGE_LAYOUT_GENERAL;   /* #922 SM2: where every clear below leaves it */
    if (c && c->cb && !c->in_rp) {   /* in order, before the use */
        nvmtl_tpark_clear_record((VkCommandBuffer)c->cb, (VkImage)i->img, was); atomic_fetch_add(&g_tpark_clears[0], 1); return; }
    if (c && c->cb) {   /* a render pass is open: the prologue runs before all of c */
        if (c->npclr == c->cappclr) {
            const unsigned cap = c->cappclr ? 2 * c->cappclr : 8;
            void *grown = realloc(c->pclr, cap * sizeof(nvmtl_tpark_clear));
            if (grown) { c->pclr = grown; c->cappclr = cap; }
        }
        if (c->npclr < c->cappclr) {
            ((nvmtl_tpark_clear *)c->pclr)[c->npclr++] = (nvmtl_tpark_clear){ (VkImage)i->img, was };
            atomic_fetch_add(&g_tpark_clears[1], 1); return; }
    }
    nvk_cmdbuf now;   /* no command buffer (a CPU read or write), or no room: cleared and waited for here */
    if (nvmtl_vk_cmd_begin(NULL, &now)) { nvlog("texture park: clear of a reused image FAILED (begin) - it keeps its old contents"); i->layout = was; return; }
    nvmtl_tpark_clear_record((VkCommandBuffer)now.cb, (VkImage)i->img, was);
    if (nvmtl_vk_submit_wait(&now)) nvlog("texture park: clear of a reused image FAILED (submit) - it keeps its old contents");
    atomic_fetch_add(&g_tpark_clears[2], 1);
}
/* #624: gen is the queue generation the submit went to (under nvmtl_submit_mutex), loss what a failed submit or
   finish was (NVMTL_LOSS_*, nvmtl_recover.h). */
struct nvmtl_inflight { nvk_cmdbuf *c; VkFence fence; nvmtl_prologue pre; uint64_t pt[8]; uint32_t gen; int loss;
                        uint64_t exec_tick, exec_cpu_ns; };
/* #416: the queue submit (ANV's vkQueueSubmit and its exec ioctl) inside nvmtl_vk_submit_begin: the mach tick it
   started at, after the end of recording, the submit mutex and the prologue, and the submitting thread's CPU time
   across it when nvmtl_vk_exec_split(1) is on (the present trace turns it on; 0 otherwise). A wall span much longer
   than its CPU time waited in the kernel (a lock or a sleep); an equal one computed there. */
static _Atomic int g_exec_split;
__attribute__((visibility("default"))) void nvmtl_vk_exec_split(int on) { g_exec_split = on != 0; }
void nvmtl_vk_inflight_exec(const nvmtl_inflight *f, uint64_t *tick, uint64_t *cpu_ns)
{ *tick = f ? f->exec_tick : 0; *cpu_ns = f ? f->exec_cpu_ns : 0; }
int nvmtl_vk_inflight_loss(const nvmtl_inflight *f) { return f ? f->loss : NVMTL_LOSS_NONE; }
static _Atomic unsigned g_inflight_live;   /* submitted and not yet waited on: the casualties of a replacement */
static unsigned long long g_recovered;   /* replacements that succeeded */
unsigned long long nvmtl_vk_recovered(void) { return g_recovered; }
uint32_t nvmtl_vk_queue_generation(void) { return atomic_load(&g_queue_gen); }
/* #624 stage 3: one recovery per loss (nvmtl_recover.h). The observer of a loss in generation fgen takes
   nvmtl_submit_mutex (recursive: the submit path already holds it) and, if no replacement happened since, bumps the
   generation and calls bigsurf_anv_replace_queues with the mutex held (ANV's queues are IMMEDIATE; the export's
   rwlock orders check_status after it). The bump comes first: a fence wait that returns after the replacement reads
   the new generation and counts as a victim. extra: the observer itself when it is no longer counted in flight.
   Returns NVMTL_LOSS_GUILTY when this call replaced the queue, VICTIM when another did, OFF when the backend is off
   (it was, the export is missing, or it failed: the backend goes off as before #624).
   Lock order: the plugin's submit gate (nvmtl_submit_gate: submit-ahead) -> the Objective-C class lock
   (@synchronized BigSurfMTLCommandBuffer: an early point's submit, the synchronous pump) -> nvmtl_submit_mutex ->
   ANV's bigsurf_queues_lock (written by the export; read by check_status at the end of a fence wait) -> ANV's device
   fault mutex. nvmtl_vk_submit_finish waits holding no backend lock (the synchronous pump holds the class lock,
   which comes first); the managed/zero flush and park-clear fallbacks wait inside nvmtl_submit_mutex, the same
   order. Nothing here takes the class lock or the submit gate. */
static int nvmtl_vk_queue_recover(uint32_t fgen, int cause, const char *what, unsigned extra)
{
    pthread_mutex_lock(&nvmtl_submit_mutex);
    if (g_state != 1) { pthread_mutex_unlock(&nvmtl_submit_mutex); return NVMTL_LOSS_OFF; }
    const uint32_t gen = atomic_load(&g_queue_gen);
    if (nvmtl_recover_claim(fgen, gen) == NVMTL_LOSS_VICTIM) { pthread_mutex_unlock(&nvmtl_submit_mutex); return NVMTL_LOSS_VICTIM; }
    const unsigned casualties = atomic_load(&g_inflight_live) + extra;
    VkResult r = VK_ERROR_EXTENSION_NOT_PRESENT;
    const uint64_t t0 = clock_gettime_nsec_np(CLOCK_MONOTONIC_RAW);
    if (pbs_replace_queues) { atomic_store(&g_queue_gen, gen + 1); r = pbs_replace_queues(g_dev); }
    const unsigned long long ms = (clock_gettime_nsec_np(CLOCK_MONOTONIC_RAW) - t0) / 1000000ull;
    const int loss = nvmtl_recover_outcome(pbs_replace_queues != NULL, r == VK_SUCCESS);
    if (loss == NVMTL_LOSS_OFF) g_state = -1;
    else g_recovered++;
    pthread_mutex_unlock(&nvmtl_submit_mutex);
    /* Off: the caller logs its line from before #624, so without the export the log is as it was. */
    if (loss == NVMTL_LOSS_OFF) {
        if (pbs_replace_queues) nvlog("vk: queue replacement after %s (%s) FAILED -> %d", nvmtl_recover_cause_name(cause), what ? what : "", r);
        return loss;
    }
    char line[192];
    snprintf(line, sizeof line, "vk: queue replaced gen=%u cause=%s(%s) casualties=%u quarantined=%u ms=%llu",
             gen + 1, nvmtl_recover_cause_name(cause), what ? what : "", casualties, nvmtl_quarantined_count(), ms);
    nvlog("%s", line);
    nvmtl_route_device_recovered();
    nvmtl_route_device_lost(line);
    return loss;
}
nvmtl_inflight *nvmtl_vk_inflight_new(void) { return calloc(1, sizeof(nvmtl_inflight)); }
void nvmtl_vk_inflight_free(nvmtl_inflight *f) { free(f); }
void nvmtl_vk_gsub_nvk_stats(uint64_t *out, unsigned n)
{
    static void (*fn)(uint64_t *, unsigned); static int looked;
    if (!looked) { fn = g_lib ? (void (*)(uint64_t *, unsigned))dlsym(g_lib, "nvkmd_nvrm_gsub_stats") : NULL; looked = 1; }
    for (unsigned i = 0; i < n; i++) out[i] = 0;
    if (fn) fn(out, n); else if (n) out[0] = ~0ull;
}
static struct { const char *who; uint64_t n; uint64_t ns; } g_subwho[24];
static unsigned g_subwho_n;
static void nvmtl_subwho_note(const char *who, uint64_t ns)
{
    if (!who) who = "?";
    unsigned i = 0;
    for (; i < g_subwho_n; i++) if (g_subwho[i].who == who) break;
    if (i == g_subwho_n) {
        if (g_subwho_n >= 24) return;
        g_subwho[g_subwho_n].who = who; g_subwho[g_subwho_n].n = 0; g_subwho[g_subwho_n].ns = 0;
        i = g_subwho_n++;
    }
    g_subwho[i].n++; g_subwho[i].ns += ns;
    uint64_t total = 0;
    for (unsigned k = 0; k < g_subwho_n; k++) total += g_subwho[k].n;
    if ((total & 0xfff) == 0) {
        char line[1200]; size_t off = 0;
        for (unsigned k = 0; k < g_subwho_n && off < sizeof line - 90; k++) {
            int w = snprintf(line + off, sizeof line - off, "%s%s=%llu", off ? ", " : "",
                             g_subwho[k].who, (unsigned long long)g_subwho[k].n);
            if (w > 0) off += (size_t)w;
        }
        nvlog("vk: submit census over %llu submissions - %s", (unsigned long long)total, line);
    }
}
/* xe_exec_ioctl rejects a validation ENOMEM before installing a job or fence. The opted-in ICD
   reports that refusal with its device mutex released. Under nvmtl_submit_mutex, release idle BOs
   and try the same command buffers and fence once. Each ioctl has Linux 6.14's 1 s validation
   window (xe_vm_validate_should_retry). first_tick includes both attempts in the stall reading. */
static _Atomic uint64_t g_xenomem[7];
void nvmtl_vk_exec_enomem_counts(uint64_t out[7])
{
    for (unsigned k = 0; k < 7; k++) out[k] = atomic_load_explicit(&g_xenomem[k], memory_order_relaxed);
}
static VkResult nvmtl_vk_exec_enomem(const VkSubmitInfo *si, VkFence fence, uint64_t first_tick)
{
    uint64_t bytes = 0;
    tpark_reclaim_begin();
    const unsigned images = tpark_drain_inline(&bytes);
    const int late = tpark_retire_late_for_exec(tpark_retire_queue());
    bpark_drain(1);
    if (pbs_trim_slab_spares) pbs_trim_slab_spares(g_dev);
    tpark_reclaim_end();
    const VkResult r = pvkQueueSubmit(g_queue, 1, si, fence);
    mach_timebase_info_data_t tb; mach_timebase_info(&tb);
    const uint64_t ns = (mach_absolute_time() - first_tick) * tb.numer / tb.denom;
    const uint64_t n = atomic_fetch_add(&g_xenomem[0], 1) + 1;
    atomic_fetch_add(&g_xenomem[1], images); atomic_fetch_add(&g_xenomem[2], bytes);
    atomic_fetch_add(&g_xenomem[r == VK_SUCCESS ? 3 : 4], 1);
    if (late) atomic_fetch_add(&g_xenomem[5], 1);
    for (uint64_t m = atomic_load(&g_xenomem[6]); ns > m && !atomic_compare_exchange_weak(&g_xenomem[6], &m, ns);) {}
    nvlog("vk: exec refused for memory (ENOMEM, #%llu) - drained %u parked textures (%llu MB), retire queue %s; "
          "resubmit -> %d after %llu ms", (unsigned long long)n, images, (unsigned long long)(bytes >> 20),
          late ? "still busy at 250 ms" : "idle", r, (unsigned long long)(ns / 1000000ull));
    return r;
}
int nvmtl_vk_submit_wait_at(nvk_cmdbuf *c, const char *who)
{
    nvmtl_inflight f;
    const int r = nvmtl_vk_submit_begin_at(c, &f, who);
    return r ? r : nvmtl_vk_submit_finish(&f);
}
int nvmtl_vk_submit_begin_at(nvk_cmdbuf *c, nvmtl_inflight *f, const char *who)
{
    nvmtl_subwho_note(who, 0);
    memset(f, 0, sizeof *f); f->c = c;
    uint64_t *const pt = f->pt;
    if (g_state != 1 || !c || !c->cb) return -2;
    if (c->counter_error || nvmtl_counter_flush(c)) { nvmtl_cmd_retire(c); return -1; }
    VkCommandBuffer counter_reset = VK_NULL_HANDLE;
    if (nvmtl_counter_reset_finish(c, &counter_reset)) { nvmtl_cmd_retire(c); return -1; }
    c->timing.clock = nvmtl_clock_snapshot();
    c->timing.host_before_ns = clock_gettime_nsec_np(CLOCK_UPTIME_RAW);
    if (!c->in_rp) {   /* #118: the host sees the buffer's writes after its fence; the render passes no longer say so */
        const VkMemoryBarrier hb = { VK_STRUCTURE_TYPE_MEMORY_BARRIER, NULL, NVMTL_END_SRC_ACCESS, NVMTL_END_DST_ACCESS };
        pvkCmdPipelineBarrier(c->cb, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, VK_PIPELINE_STAGE_HOST_BIT, 0, 1, &hb, 0, NULL, 0, NULL);
    }
    if (c->timing_pool && !c->in_rp)
        pvkCmdWriteTimestamp(c->cb, VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT, (VkQueryPool)c->timing_pool, 1);
    else c->timing.clock.valid = 0;
    pt[0] = nvmtl_perf_now();
    const int pro = nvmtl_prologue_on();
    if (!pro && nvmtl_pre_submit_hook) { const int k0 = g_perf_kind; g_perf_kind |= 1; nvmtl_pre_submit_hook(); g_perf_kind = k0; }
    const uint64_t sA = nvmtl_perf_now();
    const uint32_t wseq = nvmtl_keep_on() ? nvmtl_wit_record(c) : 0;
    VkResult result = pvkEndCommandBuffer(c->cb);
    const uint64_t sB = nvmtl_perf_now();
    if (result != VK_SUCCESS) { nvmtl_cmd_retire(c); return -1; }
    VkFence fence = (g_opt & NVMTL_OPT_FENCE_REUSE) ? (VkFence)nvmtl_fpool_take_locked(&g_fpool, &g_fpool_lock) : VK_NULL_HANDLE;
    if (!fence) {
        VkFenceCreateInfo fci = { VK_STRUCTURE_TYPE_FENCE_CREATE_INFO };
        result = pvkCreateFence(g_dev, &fci, NULL, &fence);
        nvmtl_vk_op_note(NVMTL_OC_FENCE_NEW);
    }
    const uint64_t sC = nvmtl_perf_now();
    if (result != VK_SUCCESS) { nvmtl_cmd_retire(c); return -1; }
    nvmtl_prologue *const pre = &f->pre;
    pthread_mutex_lock(&nvmtl_submit_mutex);
    if ((pro && nvmtl_pre_submit_hook) || c->npclr) {
        nvmtl_prologue *const up = g_pre_cur; g_pre_cur = pre;
        if (pro && nvmtl_pre_submit_hook) { const int k0 = g_perf_kind; g_perf_kind |= 1; nvmtl_pre_submit_hook(); g_perf_kind = k0; }
        if (c->npclr) {   /* R6: park images first used inside a render pass of c are cleared before all of c */
            const nvmtl_tpark_clear *pc = (const nvmtl_tpark_clear *)c->pclr;
            if (nvmtl_vk_pre_open()) { for (unsigned k = 0; k < c->npclr; k++) nvmtl_tpark_clear_record((VkCommandBuffer)pre->cb.cb, pc[k].img, pc[k].layout); pre->n += c->npclr; }
            else {
                nvk_cmdbuf now;
                if (!nvmtl_vk_cmd_begin(NULL, &now)) {
                    for (unsigned k = 0; k < c->npclr; k++) nvmtl_tpark_clear_record((VkCommandBuffer)now.cb, pc[k].img, pc[k].layout);
                    if (nvmtl_vk_submit_wait(&now)) nvlog("texture park: prologue clear FAILED (submit) - %u reused images keep their old contents", c->npclr);
                } else nvlog("texture park: prologue clear FAILED (begin) - %u reused images keep their old contents", c->npclr);
            }
            c->npclr = 0;
        }
        g_pre_cur = up;
    }
    const uint64_t sD = nvmtl_perf_now();
    VkCommandBuffer cbs[3]; uint32_t ncb = 0;
    if (counter_reset) cbs[ncb++] = counter_reset;
    if (pre->begun) {
        VkResult pr = VK_SUCCESS;
        if (pre->n) {
            VkMemoryBarrier mb = { VK_STRUCTURE_TYPE_MEMORY_BARRIER, NULL, VK_ACCESS_TRANSFER_WRITE_BIT, VK_ACCESS_MEMORY_READ_BIT | VK_ACCESS_MEMORY_WRITE_BIT };
            pvkCmdPipelineBarrier(pre->cb.cb, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, 0, 1, &mb, 0, NULL, 0, NULL);
            pr = pvkEndCommandBuffer(pre->cb.cb);
        }
        if (pre->n && pr == VK_SUCCESS) cbs[ncb++] = pre->cb.cb;
        else {
            if (pre->n) { g_pre_fail++; nvlog("vk: pre-submit prologue End -> %d - %u uploads/fills (%llu bytes) LOST, the GPU keeps the old bytes", pr, pre->n, pre->bytes); }
            nvmtl_cmd_retire(&pre->cb); nvmtl_pre_drop(pre); pre->begun = 0;
        }
    }
    cbs[ncb++] = c->cb;
    VkSubmitInfo si = { VK_STRUCTURE_TYPE_SUBMIT_INFO, NULL, 0, NULL, NULL, ncb, cbs, 0, NULL };
    if (g_crumb && c->crumb_seq) {   /* #731: this buffer's slot, before the GPU can start it */
        const nvmtl_crumb_bind cb = { c->crumb_kind, { c->crumb_var[0], c->crumb_var[1], c->crumb_var[2] }, c->crumb_pipe,
                                      c->crumb_fn };
        nvmtl_crumb_submit(g_crumb, c->crumb_seq, (uint64_t)(uintptr_t)c->cb, &cb);
    }
    c->wseq = wseq;
    nvmtl_wit_control(wseq);
    const uint64_t sE = nvmtl_perf_now();
    if (pt[0]) { pt[1] = pt[0] + (sA - pt[0]) + (sD - sC); pt[2] = pt[1] + (sB - sA) + (sE - sD); pt[3] = pt[2] + (sC - sB); }
    f->gen = atomic_load(&g_queue_gen);
    const int on = g_state == 1;
    const int split = g_exec_split;
    const uint64_t xcpu = split ? NVMTL_CPU_NS() : 0;
    f->exec_tick = mach_absolute_time();
    result = on ? pvkQueueSubmit(g_queue, 1, &si, fence) : VK_ERROR_DEVICE_LOST;
    f->exec_cpu_ns = split ? NVMTL_CPU_NS() - xcpu : 0;
    int loss = NVMTL_LOSS_NONE;
    if (result == VK_SUCCESS) atomic_fetch_add(&g_inflight_live, 1);
    else if (on) {
        if (result == VK_ERROR_OUT_OF_DEVICE_MEMORY && g_exec_enomem_once) result = nvmtl_vk_exec_enomem(&si, fence, f->exec_tick);
        if (result == VK_SUCCESS) atomic_fetch_add(&g_inflight_live, 1);
        else if (!(g_exec_enomem_once && result == VK_ERROR_OUT_OF_DEVICE_MEMORY)) {
            char what[32]; snprintf(what, sizeof what, "%d", result);
            loss = nvmtl_vk_queue_recover(f->gen, NVMTL_CAUSE_SUBMIT, what, 1); }
    }
    else loss = NVMTL_LOSS_OFF;
    pthread_mutex_unlock(&nvmtl_submit_mutex);
    pt[4] = nvmtl_perf_now();
    g_cmd_submitted++;
    if (result != VK_SUCCESS) {
        pvkDestroyFence(g_dev, fence, NULL);
        if (on && g_exec_enomem_once && result == VK_ERROR_OUT_OF_DEVICE_MEMORY) {
            /* Neither exec installed a job. The witness cannot arrive and every recorded
               resource, including the counter reset and upload prologue, can retire now. */
            c->wseq = NVMTL_WSEQ_BLIND;
            if (pre->begun) {
                pre->cb.wseq = NVMTL_WSEQ_BLIND;
                nvmtl_cmd_retire(&pre->cb);
                nvmtl_pre_drop(pre);
            }
            nvmtl_cmd_retire(c);
            return NVMTL_SUBMIT_OUT_OF_MEMORY;
        }
        f->loss = loss;
        if (loss == NVMTL_LOSS_OFF) {
            nvlog("vk: queue submit -> %d; disabling backend and retaining uncertain in-flight resources", result);
            { char what[96]; snprintf(what, sizeof what, "vk: queue submit -> %d; disabling backend", result); nvmtl_route_device_lost(what); }
        }
        return -2;
    }
    f->fence = fence;
    return 0;
}
// Records the submit's fence as the surface's write fence in BigSurfXe (Mesa patch 9004), which the display pipe
// waits on before it reads the surface. -1 when the ICD lacks the export or the kernel refuses.
int nvmtl_vk_surface_write_fence(const nvmtl_inflight *f, uint32_t surfaceID)
{
    if (!pbs_surface_write_fence || !f || !f->fence) {
        static _Atomic int once;
        if (!atomic_exchange(&once, 1)) nvlog("vk: surface write fence unavailable (export %s)", pbs_surface_write_fence ? "present" : "missing");
        return -1;
    }
    errno = 0;
    const VkResult r = pbs_surface_write_fence(g_dev, f->fence, surfaceID);
    if (r == VK_SUCCESS) return 0;
    const int e = errno;
    static _Atomic unsigned long long seen;   // one bit per errno below 64
    const unsigned long long bit = 1ull << (e > 0 && e < 64 ? e : 0);
    if (!(atomic_fetch_or(&seen, bit) & bit)) nvlog("vk: surface %u write fence refused -> %d errno %d (%s)", surfaceID, r, e, strerror(e));
    return -1;
}
static int nvmtl_fence_reset(void *ctx, void *h) { (void)ctx; VkFence f = (VkFence)h; return pvkResetFences(g_dev, 1, &f) != VK_SUCCESS; }
int nvmtl_vk_submit_finish(nvmtl_inflight *f)
{
    tpark_expire();   /* R6: parked images older than the process's age (tpark_age) go even when no texture is made or freed */
    nvk_cmdbuf *const c = f->c; const VkFence fence = f->fence; uint64_t *const pt = f->pt;
    nvmtl_prologue *const pre = &f->pre;
    const long budget_ms = nvmtl_gpu_wait_budget_ms();
    const uint64_t w0 = clock_gettime_nsec_np(CLOCK_MONOTONIC_RAW);
    VkResult wr; long waited_ms = 0;
    for (;;) {
        wr = pvkWaitForFences(g_dev, 1, &fence, VK_TRUE, 250ull * 1000 * 1000);
        waited_ms = (long)((clock_gettime_nsec_np(CLOCK_MONOTONIC_RAW) - w0) / 1000000ull);
        if (wr != VK_TIMEOUT) break;
        if (waited_ms >= budget_ms) break;
    }
    pt[5] = nvmtl_perf_now();
    atomic_fetch_add(&g_submit_wait_ns, clock_gettime_nsec_np(CLOCK_MONOTONIC_RAW) - w0);
    atomic_fetch_add(&g_submit_waits, 1);
    if (waited_ms > g_slow_submit_ms) {
        g_slow_submit_ms = waited_ms;
        if (waited_ms >= 1000)
            nvlog("vk: slowest submit so far %ld ms (budget %ld ms) - this is the wait the old 5 s watchdog called a dead device", waited_ms, budget_ms);
    }
    atomic_fetch_sub(&g_inflight_live, 1);
    /* #624 stage 3 (nvmtl_recover.h): a buffer of a replaced generation is a victim whatever its wait returned; a
       failed wait or a missing witness in the current one is a loss, replaced at once (destroying the old exec
       queue kills its jobs in the kernel). The in-flight resources stay retained (-2) in every case, as before. */
    const int wait_ok = wr == VK_SUCCESS, witnessed = c->wseq && c->wseq != NVMTL_WSEQ_BLIND;
    int verdict = 0;
    if (witnessed && nvmtl_recover_needs_witness(g_state == 1, wait_ok, f->gen, atomic_load(&g_queue_gen)))
        verdict = nvmtl_keep_verdict(c->wseq);
    const int decided = nvmtl_recover_decide(g_state == 1, wait_ok, verdict, f->gen, atomic_load(&g_queue_gen));
    if (decided != NVMTL_RECOVER_OK) {
        const int by_witness = decided == NVMTL_RECOVER_LOSS && wait_ok;
        int loss = decided == NVMTL_RECOVER_VICTIM ? NVMTL_LOSS_VICTIM : NVMTL_LOSS_OFF;
        if (decided == NVMTL_RECOVER_LOSS) {
            char what[64];
            if (by_witness) snprintf(what, sizeof what, "witness %u", c->wseq);
            else snprintf(what, sizeof what, "%d after %ld ms", wr, waited_ms);
            loss = nvmtl_vk_queue_recover(f->gen, by_witness ? NVMTL_CAUSE_WITNESS : NVMTL_CAUSE_WAIT, what, 1);
        }
        f->loss = loss;
        if (loss == NVMTL_LOSS_OFF && by_witness) {
            nvlog("vk: completion witness missing; disabling backend and retaining all in-flight resources");
            nvmtl_route_device_lost("vk: completion witness missing; disabling backend");
        } else if (loss == NVMTL_LOSS_OFF) {
            nvlog("vk: fence wait -> %d after %ld ms (budget %ld ms); disabling backend without retiring in-flight resources", wr, waited_ms, budget_ms);
            { char what[128]; snprintf(what, sizeof what, "vk: fence wait -> %d after %ld ms (budget %ld ms); disabling backend", wr, waited_ms, budget_ms);
              nvmtl_route_device_lost(what); }
        }
        return -2;
    }
    if (witnessed) c->wseq = verdict > 0 ? 0 : NVMTL_WSEQ_BLIND;
    c->timing.host_after_ns = clock_gettime_nsec_np(CLOCK_UPTIME_RAW);
    if (c->timing_pool && c->timing.clock.valid) {
        uint64_t pair[4] = {0};
        VkResult qr = pvkGetQueryPoolResults(g_dev, (VkQueryPool)c->timing_pool, 0, 2,
            sizeof pair, pair, 16, VK_QUERY_RESULT_64_BIT | VK_QUERY_RESULT_WITH_AVAILABILITY_BIT);
        if (qr == VK_SUCCESS && pair[1] && pair[3]) {
            c->timing.start_tick = pair[0]; c->timing.end_tick = pair[2]; c->timing.valid = 1;
            double a, b;
            if (nvmtl_vk_interval_seconds(&c->timing, &a, &b)) c->timing.valid = 0;
        }
    }
    if (c->pt_pool && c->pt_n) {
        uint64_t r[256] = {0}; const unsigned n = c->pt_n;
        const int got = pvkGetQueryPoolResults(g_dev, (VkQueryPool)c->pt_pool, 0, 2 * n, sizeof(uint64_t) * 2 * n, r, 8, VK_QUERY_RESULT_64_BIT) == VK_SUCCESS;
        nvmtl_pt_aggregate(c, got ? r : NULL, n);   /* unread: counted, no GPU time (the host's noop exec writes none) */
        if (got && c->pt_req) {   /* #920: lines only for a buffer a request armed; a sampled one only adds to the counters */
            /* R3 (D4b): every armed pass is a BigSurfPass line in the plugin log beside the trace records (the log the
               capture collects; before, a file in the process's TMPDIR). Host tick at retire for alignment. */
            const int pf = nvmtl_log_fd(nvmtl_log_path()); nvmtl_log_line pl; pl.n = 0;   /* one write per line */
            const double us = g_lim.timestampPeriod / 1000.0; const uint64_t mask = g_timestamp_bits >= 64 ? ~0ull : ((1ull << g_timestamp_bits) - 1);
            const uint64_t seq = ++g_pt_seq, tick = mach_absolute_time();
            for (unsigned i = 0; pf >= 0 && i < n; i++) {
                const double gpu = (double)((r[2 * i + 1] - r[2 * i]) & mask) * us;
                const double gap = i ? (double)((r[2 * i] - r[2 * i - 1]) & mask) * us : 0.0;
                const char *backing = c->pt_k[i] == 1 ? "mapped" : c->pt_k[i] == 2 ? "vram" : "tiled";
                const struct nvmtl_pt_use *u = c->pt_use;
                const int tracked = u && u->key[i];
                nvmtl_log_add(&pl, "BigSurfPass pid=%d cb=%llu tick=%llu pass=%u w=%u h=%u aw=%u ah=%u fmt=%u gpu_us=%.1f gap_us=%.1f fs=%08x,%08x,%08x,%08x backing=%s load=%u draws=%u command=%llu surface=%u encoder=%u plane=%u use_self=%u use_later=%u use_unknown=%u feedback_barriers=%u\n",
                        (int)getpid(), (unsigned long long)seq, (unsigned long long)tick, i, c->pt_w[i], c->pt_h[i], c->pt_aw[i], c->pt_ah[i], c->pt_f[i], gpu, gap,
                        c->pt_fs[i][0], c->pt_fs[i][1], c->pt_fs[i][2], c->pt_fs[i][3], backing, c->pt_load[i], c->pt_draws[i],
                        (unsigned long long)c->pt_command, c->pt_surface[i],
                        tracked ? u->encoders[i] : 0, tracked ? (uint32_t)u->key[i] : 0,
                        tracked ? u->same[i] : 0, tracked ? u->later[i] : 0, tracked ? u->unknown[i] : 3,
                        tracked ? u->feedback_barriers[i] : 0);
                nvmtl_log_put(pf, &pl);
                const nvmtl_pt_draw_map *m = tracked ? &u->draw_map[i] : NULL;
                if (m && m->image) {
                    const unsigned draws = c->pt_draws[i];
                    const uint64_t live = draws >= 64 ? UINT64_MAX : (UINT64_C(1) << draws) - 1;
                    nvmtl_log_add(&pl, "BigSurfDrawMap pid=%d cb=%llu command=%llu pass=%u surface=%u plane=%u draws=%u overflow=%u "
                                  "self_v=%016llx self_f=%016llx other=%016llx unknown=%016llx barrier=%016llx sampler_v=%016llx sampler_f=%016llx argument=%016llx "
                                  "slots_v=%016llx:%016llx slots_f=%016llx:%016llx shader=%016llx:%016llx:%016llx:%016llx hashes=",
                                  (int)getpid(), (unsigned long long)seq, (unsigned long long)c->pt_command, i, c->pt_surface[i],
                                  (uint32_t)u->key[i], c->pt_draws[i], m->overflow || draws > 64, m->self[0] & live, m->self[1] & live,
                                  m->other & live, (m->unknown | ~m->seen) & live, m->barrier & live,
                                  m->sampler[0] & live, m->sampler[1] & live, m->argument & live, m->self_slots[0][1], m->self_slots[0][0],
                                  m->self_slots[1][1], m->self_slots[1][0], m->fragmap[3], m->fragmap[2], m->fragmap[1], m->fragmap[0]);
                    for (unsigned code = 0; code < m->nhashes; code++)
                        nvmtl_log_add(&pl, "%s%08x", code ? "," : "", m->hashes[code]);
                    nvmtl_log_add(&pl, " owned_buf=%016llx unproven_buf=%016llx address=%016llx table_owned_v=%016llx table_owned_f=%016llx opaque=%016llx unproven_tex=%016llx",
                                  m->owned_buffer & live, m->unproven_buffer & live, m->address_table & live,
                                  m->owned_table[0] & live, m->owned_table[1] & live, m->opaque & live, m->unproven_texture & live);
                    nvmtl_log_add(&pl, " a32_available=%016llx a32_selected=%016llx a32_cold=%016llx a32_unsupported=%016llx",
                                  m->a32_available & live, m->a32_selected & live, m->a32_cold & live, m->a32_unsupported & live);
                    nvmtl_log_add(&pl, "\n");
                    nvmtl_log_put(pf, &pl);
                }
            }
            if (pf >= 0) close(pf);
        }
    }
    if (c->pt_pool) { nvmtl_pt_pool_push((VkQueryPool)c->pt_pool); c->pt_pool = NULL; c->pt_n = 0; }
    /* #123 fix 4 (bit 0x04): waited and signalled; reset, it goes back to the pool. Off: destroyed, as in kit 021. */
    if (!(g_opt & NVMTL_OPT_FENCE_REUSE) || !nvmtl_fpool_recycle(&g_fpool, &g_fpool_lock, (void *)fence, nvmtl_fence_reset, NULL))
        pvkDestroyFence(g_dev, fence, NULL);
    if (c->nsets > g_peak_sets) { g_peak_sets = c->nsets; nvlog("vk: commit high-water: %u descriptor sets = %u draws in one command buffer (%u pools open)", c->nsets, c->nsets / 2, g_ndescPools); }
    if (c->nfb > g_peak_fbs) g_peak_fbs = c->nfb;
    if (c->skipped) nvlog("vk: commit with %u draws/dispatches SKIPPED (no descriptor set could be allocated)", c->skipped);
    const unsigned perf_sets = c->nsets;
    pt[6] = nvmtl_perf_now();
    if (pre->begun) {
        pre->cb.wseq = c->wseq; nvmtl_cmd_retire(&pre->cb); nvmtl_pre_drop(pre);
        const unsigned long long k = g_pre_subs++; g_pre_copies += pre->copies; g_pre_fills += pre->fills; g_pre_bytes += pre->bytes;
        if (!k || ((k + 1) & 0xFFF) == 0)
            nvlog("vk: pre-submit prologue census: %llu submits carried %llu managed uploads + %llu zero fills (%llu KB) - each WAS its own submit; %llu prologues failed",
                  k + 1, (unsigned long long)g_pre_copies, (unsigned long long)g_pre_fills, (unsigned long long)(g_pre_bytes >> 10), (unsigned long long)g_pre_fail);
    }
    nvmtl_cmd_retire(c);
    pt[7] = nvmtl_perf_now();
    nvmtl_perf_submit(perf_sets, pt);
    return 0;
}

static void nvmtl_vk_buffer_destroy_body(nvk_buffer *b);
void nvmtl_vk_buffer_destroy(nvk_buffer *b)
{
    const uint64_t t0 = nvmtl_perf_now();
    const size_t n = b ? b->size : 0;
    nvmtl_vk_buffer_destroy_body(b);
    nvmtl_perf_note(NVP_BUFDEL, t0, n);
}
static void nvmtl_vk_buffer_destroy_body(nvk_buffer *b)
{
    if (g_state != 1 || !b || !b->buf) return;
    g_buf_gone++;
    pvkDestroyBuffer(g_dev, (VkBuffer)b->buf, NULL);
    if (b->pool) pool_buffer_release(b);
    if (!b->placed && !b->imported && b->mem && b->map && pvkUnmapMemory) { pvkUnmapMemory(g_dev, (VkDeviceMemory)b->mem); b->map = NULL; }
    if (b->bar1) g_bar1_bytes -= b->alloc;
    if (!b->placed && b->mem) { pvkFreeMemory(g_dev, (VkDeviceMemory)b->mem, NULL); g_alloc_bytes -= b->alloc; ab_move(ab_buf(b), 0, b->alloc); }
    memset(b, 0, sizeof *b);
}

void nvmtl_vk_buffer_retire(nvk_buffer *b)
{
    if (g_state != 1 || !b || !b->buf) return;
    if (!bpark_on() || b->pool || b->placed || b->imported || b->moff || !b->mem || !b->alloc || b->alloc > NVMTL_BUFPARK_MAX1) {
        nvmtl_vk_buffer_destroy(b); return; }
    const uint64_t t0 = nvmtl_perf_now();
    const size_t n = b->size;
    nvk_buffer ev[NVMTL_BUFPARK_N + 1]; unsigned nev = 0;
    pthread_mutex_lock(&g_bpark_lock);
    while (g_bpark_n && (g_bpark_n >= NVMTL_BUFPARK_N || g_bpark_bytes + b->alloc > NVMTL_BUFPARK_BYTES)) {
        ev[nev++] = g_bpark[0]; g_bpark_bytes -= g_bpark[0].alloc;
        memmove(&g_bpark[0], &g_bpark[1], (g_bpark_n - 1) * sizeof g_bpark[0]); g_bpark_n--; }
    g_bpark[g_bpark_n++] = *b; g_bpark_bytes += b->alloc;
    atomic_store_explicit(&g_ab[NVMTL_AB_BPARK], g_bpark_bytes, memory_order_relaxed); pthread_mutex_unlock(&g_bpark_lock);
    g_buf_gone++;
    memset(b, 0, sizeof *b);
    for (unsigned k = 0; k < nev; k++) bpark_free(&ev[k]);
    if (nev) atomic_fetch_add(&g_bpark_evicted, nev);
    atomic_fetch_add(&g_bpark_parked, 1); bpark_census("park");
    nvmtl_perf_note(NVP_BUFDEL, t0, n);
}

void nvmtl_vk_image_destroy(nvk_image *i)
{
    if (g_state != 1 || !i || !i->img) return;
    nvmtl_image_destroy_body(i, 0);
}
/* keep_mem (#922 SM2): the memory stays for another image and leaves this one's accounts as if freed */
static void nvmtl_image_destroy_body(nvk_image *i, int keep_mem)
{
    if (i->img) {
        nvmtl_vk_image_upload_barrier(i);   // an async upload must finish before we free this image's memory (#96)
        g_img_gone++;
        nvmtl_aview_release(i);
        if (i->view) pvkDestroyImageView(g_dev, (VkImageView)i->view, NULL);
        pvkDestroyImage(g_dev, (VkImage)i->img, NULL);
    }
    if (!i->placed && i->mem) { if (!keep_mem) { pvkFreeMemory(g_dev, (VkDeviceMemory)i->mem, NULL); kmem_bucket_freed(i); } g_alloc_bytes -= i->alloc; ab_move(ab_img(i), 0, i->alloc); if (i->sysmem) { g_sys_bytes -= i->alloc; g_sys_align -= (i->alloc + 65535ull) & ~65535ull; } else { g_vram_bytes -= i->alloc; g_img_align -= (i->alloc + 65535ull) & ~65535ull; }    }
    memset(i, 0, sizeof *i);
}

static uint64_t g_res1_off, g_res1_on, g_res1_refused, g_res1_off_b, g_res1_on_b;
void nvmtl_vk_res1_stats(uint64_t out[6]) { out[0] = g_res1_off; out[1] = g_res1_on; out[2] = g_res1_refused;
    out[3] = g_res1_off_b >> 20; out[4] = g_res1_on_b >> 20; out[5] = g_res1_calls; }
int nvmtl_vk_image_reback(nvk_image *i, int to_sysmem, int a8)
{
    if (g_state != 1 || !i || !i->img || i->placed || !i->usage || i->vpair || i->samples > 1 || i->mtl_type == 4 || i->mtl_type > 7
        || (i->usage & VK_IMAGE_USAGE_DEPTH_STENCIL_ATTACHMENT_BIT)) return -1;
    nvmtl_vk_image_upload_barrier(i);   // migrating the image recreates its memory: drain a pending upload first
    if (!to_sysmem == !i->sysmem) return 1;
    const uint32_t t = i->mtl_type;
    VkImageCreateInfo ici = { VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO, NULL, (VkImageCreateFlags)i->vkflags,
        t == 7 ? VK_IMAGE_TYPE_3D : t < 2 ? VK_IMAGE_TYPE_1D : VK_IMAGE_TYPE_2D, (VkFormat)i->fmt,
        { i->w, i->h, t == 7 ? i->layers : 1 }, i->mips ? i->mips : 1, t == 7 ? 1 : i->layers, VK_SAMPLE_COUNT_1_BIT,
        VK_IMAGE_TILING_OPTIMAL, (VkImageUsageFlags)i->usage, VK_SHARING_MODE_EXCLUSIVE, 0, NULL, VK_IMAGE_LAYOUT_UNDEFINED };
    VkImage img = VK_NULL_HANDLE; VkDeviceMemory mem = VK_NULL_HANDLE; VkImageView view = VK_NULL_HANDLE;
    if (nvmtl_typed_CreateImage(g_dev, &ici, NULL, &img) != VK_SUCCESS) return -1;
    VkMemoryRequirements mr; pvkGetImageMemoryRequirements(g_dev, img, &mr);
    int mt = -1;
    if (to_sysmem) {
        for (uint32_t k = 0; k < g_memp.memoryTypeCount; k++)
            if ((mr.memoryTypeBits & (1u << k)) && !(g_memp.memoryTypes[k].propertyFlags & VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT)) { mt = (int)k; break; }
    } else {
        if (nvmtl_vk_vram_wall(mr.size, NULL, NULL, NULL, NULL)) { pvkDestroyImage(g_dev, img, NULL); g_res1_refused++; return 1; }
        mt = memtype(mr.memoryTypeBits, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT);
    }
    if (mt < 0) { pvkDestroyImage(g_dev, img, NULL); return -1; }
    VkMemoryAllocateInfo mai = { VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO, NULL, mr.size, (uint32_t)mt };
    if (pvkAllocateMemory(g_dev, &mai, NULL, &mem) != VK_SUCCESS) { pvkDestroyImage(g_dev, img, NULL); if (!to_sysmem) g_res1_refused++; return to_sysmem ? -1 : 1; }
    if (pvkBindImageMemory(g_dev, img, mem, 0) != VK_SUCCESS) { pvkFreeMemory(g_dev, mem, NULL); pvkDestroyImage(g_dev, img, NULL); return -1; }
    VkComponentMapping swz = a8 ? (VkComponentMapping){ VK_COMPONENT_SWIZZLE_ZERO, VK_COMPONENT_SWIZZLE_ZERO, VK_COMPONENT_SWIZZLE_ZERO, VK_COMPONENT_SWIZZLE_R }
                                : (VkComponentMapping){ 0, 0, 0, 0 };
    VkImageViewType viewType = t == 0 ? VK_IMAGE_VIEW_TYPE_1D : t == 1 ? VK_IMAGE_VIEW_TYPE_1D_ARRAY : t == 3 ? VK_IMAGE_VIEW_TYPE_2D_ARRAY
                             : t == 5 ? VK_IMAGE_VIEW_TYPE_CUBE : t == 6 ? VK_IMAGE_VIEW_TYPE_CUBE_ARRAY : t == 7 ? VK_IMAGE_VIEW_TYPE_3D : VK_IMAGE_VIEW_TYPE_2D;
    VkImageViewCreateInfo vci = { VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO, NULL, 0, img, viewType,
        (VkFormat)i->fmt, swz, { VK_IMAGE_ASPECT_COLOR_BIT, 0, i->mips ? i->mips : 1, 0, t == 7 ? 1 : i->layers } };
    if (pvkCreateImageView(g_dev, &vci, NULL, &view) != VK_SUCCESS) { pvkFreeMemory(g_dev, mem, NULL); pvkDestroyImage(g_dev, img, NULL); return -1; }
    nvmtl_aview_release(i);   /* views of the image being replaced */
    if (i->view) pvkDestroyImageView(g_dev, (VkImageView)i->view, NULL);
    pvkDestroyImage(g_dev, (VkImage)i->img, NULL);
    if (i->mem) { pvkFreeMemory(g_dev, (VkDeviceMemory)i->mem, NULL); kmem_bucket_freed(i); i->mtype1 = 0; /* #970: the new memory is no bucket's */ g_alloc_bytes -= i->alloc; ab_move(ab_img(i), 0, i->alloc); if (i->sysmem) { g_sys_bytes -= i->alloc; g_sys_align -= (i->alloc + 65535ull) & ~65535ull; } else { g_vram_bytes -= i->alloc; g_img_align -= (i->alloc + 65535ull) & ~65535ull; }    }
    uint64_t aligned = (mr.size + 65535ull) & ~65535ull;
    g_alloc_bytes += mr.size; ab_move(ab_img(i), mr.size, 0);
    if (to_sysmem) { g_sys_bytes += mr.size; g_sys_align += aligned; g_res1_off++; g_res1_off_b += i->alloc; }
    else { g_vram_bytes += mr.size; g_img_align += aligned; nvmtl_vk_budget_charge(mr.size); g_res1_on++; g_res1_on_b += mr.size; }
    i->img = img; i->mem = mem; i->view = view; i->alloc = mr.size; i->sysmem = to_sysmem ? 1 : 0; i->layout = VK_IMAGE_LAYOUT_UNDEFINED;
    return 0;
}

static uint64_t g_res2_off, g_res2_on, g_res2_off_b, g_res2_on_b, g_res2_fail;
void nvmtl_vk_res2_stats(uint64_t out[5]) { out[0] = g_res2_off; out[1] = g_res2_on; out[2] = g_res2_off_b >> 20; out[3] = g_res2_on_b >> 20; out[4] = g_res2_fail; }
int nvmtl_vk_vram_room(uint64_t want) { g_budget_stale = 1; return !nvmtl_vk_vram_wall0(want, NULL, NULL, NULL, NULL); }
uint64_t nvmtl_vk_vram_free_now(void) { uint64_t f = 0; g_budget_stale = 1; (void)nvmtl_vk_vram_wall0(0, &f, NULL, NULL, NULL); return f; }
uint64_t nvmtl_vk_vram_headroom(void) { return NVMTL_VRAM_HEADROOM; }
void nvmtl_vk_bindless_rewrite(uint32_t slot, void *view)
{
    if (!g_heapSet || !slot || slot >= NVMTL_BINDLESS_SLOTS || !view) return;
    pthread_mutex_lock(&g_heap_lock); nvmtl_heap_write_locked(slot, view, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL); pthread_mutex_unlock(&g_heap_lock);
}
void nvmtl_vk_image_free_backing(nvk_image *o)
{
    if (g_state != 1 || !o || !o->img) return;
    nvmtl_aview_release(o);
    if (o->view) pvkDestroyImageView(g_dev, (VkImageView)o->view, NULL);
    pvkDestroyImage(g_dev, (VkImage)o->img, NULL);
    if (o->mem) { pvkFreeMemory(g_dev, (VkDeviceMemory)o->mem, NULL); kmem_bucket_freed(o); g_alloc_bytes -= o->alloc; ab_move(ab_img(o), 0, o->alloc); if (o->sysmem) { g_sys_bytes -= o->alloc; g_sys_align -= (o->alloc + 65535ull) & ~65535ull; } else { g_vram_bytes -= o->alloc; g_img_align -= (o->alloc + 65535ull) & ~65535ull; }    }
    memset(o, 0, sizeof *o);
}
static __thread nvk_cmdbuf t_mig_cb; static __thread nvk_cmdbuf *t_mig_batch; static __thread unsigned t_mig_n;
int nvmtl_vk_mig_batch_begin(void)
{
    if (t_mig_batch) return 0;
    if (nvmtl_vk_cmd_begin(NULL, &t_mig_cb)) return -1;
    t_mig_batch = &t_mig_cb; t_mig_n = 0; return 0;
}
int nvmtl_vk_mig_batch_end(void)
{
    nvk_cmdbuf *c = t_mig_batch; if (!c) return 0;
    t_mig_batch = NULL;
    if (!t_mig_n) { nvmtl_vk_cmd_abandon(c); return 0; }
    const unsigned n = t_mig_n; t_mig_n = 0;
    const int r = nvmtl_vk_submit_wait(c);
    if (r) nvlog("residency (res2): evict-batch of %u copies FAILED to complete (%d) - those textures now read undefined contents", n, r);
    return r;
}
int nvmtl_vk_image_migrate(nvk_image *i, int to_sysmem, int a8, nvk_image *old_out)
{
    if (g_state != 1 || !i || !i->img || i->placed || !i->usage || i->vpair || i->samples > 1 || i->mtl_type == 4 || i->mtl_type > 7
        || (i->usage & VK_IMAGE_USAGE_DEPTH_STENCIL_ATTACHMENT_BIT)) return -1;
    if (!to_sysmem == !i->sysmem) return 1;
    const uint32_t t = i->mtl_type, mips = i->mips ? i->mips : 1, nl = t == 7 ? 1 : (i->layers ? i->layers : 1);
    VkImageCreateInfo ici = { VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO, NULL, (VkImageCreateFlags)i->vkflags,
        t == 7 ? VK_IMAGE_TYPE_3D : t < 2 ? VK_IMAGE_TYPE_1D : VK_IMAGE_TYPE_2D, (VkFormat)i->fmt,
        { i->w, i->h, t == 7 ? i->layers : 1 }, mips, nl, VK_SAMPLE_COUNT_1_BIT,
        VK_IMAGE_TILING_OPTIMAL, (VkImageUsageFlags)i->usage, VK_SHARING_MODE_EXCLUSIVE, 0, NULL, VK_IMAGE_LAYOUT_UNDEFINED };
    VkImage img = VK_NULL_HANDLE; VkDeviceMemory mem = VK_NULL_HANDLE; VkImageView view = VK_NULL_HANDLE;
    if (nvmtl_typed_CreateImage(g_dev, &ici, NULL, &img) != VK_SUCCESS) return -1;
    VkMemoryRequirements mr; pvkGetImageMemoryRequirements(g_dev, img, &mr);
    int mt = -1;
    if (to_sysmem) {
        for (uint32_t k = 0; k < g_memp.memoryTypeCount; k++)
            if ((mr.memoryTypeBits & (1u << k)) && !(g_memp.memoryTypes[k].propertyFlags & VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT)) { mt = (int)k; break; }
    } else {
        if (nvmtl_vk_vram_wall0(mr.size, NULL, NULL, NULL, NULL)) { pvkDestroyImage(g_dev, img, NULL); return 1; }
        mt = memtype(mr.memoryTypeBits, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT);
    }
    if (mt < 0) { pvkDestroyImage(g_dev, img, NULL); return -1; }
    VkMemoryAllocateInfo mai = { VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO, NULL, mr.size, (uint32_t)mt };
    if (pvkAllocateMemory(g_dev, &mai, NULL, &mem) != VK_SUCCESS) { pvkDestroyImage(g_dev, img, NULL); return to_sysmem ? -1 : 1; }
    if (pvkBindImageMemory(g_dev, img, mem, 0) != VK_SUCCESS) goto fail;
    { VkComponentMapping swz = a8 ? (VkComponentMapping){ VK_COMPONENT_SWIZZLE_ZERO, VK_COMPONENT_SWIZZLE_ZERO, VK_COMPONENT_SWIZZLE_ZERO, VK_COMPONENT_SWIZZLE_R }
                                  : (VkComponentMapping){ 0, 0, 0, 0 };
      VkImageViewType vt = t == 0 ? VK_IMAGE_VIEW_TYPE_1D : t == 1 ? VK_IMAGE_VIEW_TYPE_1D_ARRAY : t == 3 ? VK_IMAGE_VIEW_TYPE_2D_ARRAY
                         : t == 5 ? VK_IMAGE_VIEW_TYPE_CUBE : t == 6 ? VK_IMAGE_VIEW_TYPE_CUBE_ARRAY : t == 7 ? VK_IMAGE_VIEW_TYPE_3D : VK_IMAGE_VIEW_TYPE_2D;
      VkImageViewCreateInfo vci = { VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO, NULL, 0, img, vt, (VkFormat)i->fmt, swz,
                                    { VK_IMAGE_ASPECT_COLOR_BIT, 0, mips, 0, nl } };
      if (pvkCreateImageView(g_dev, &vci, NULL, &view) != VK_SUCCESS) goto fail; }
    const VkImageLayout was = (VkImageLayout)i->layout;
    if (was != VK_IMAGE_LAYOUT_UNDEFINED) {
        nvk_cmdbuf c0, *cp = t_mig_batch; if (!cp) { if (nvmtl_vk_cmd_begin(NULL, &c0)) goto fail; cp = &c0; }
        const VkImageSubresourceRange rr = { VK_IMAGE_ASPECT_COLOR_BIT, 0, mips, 0, nl };
        VkImageMemoryBarrier b[2] = {
            { VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER, NULL, VK_ACCESS_MEMORY_WRITE_BIT, VK_ACCESS_TRANSFER_READ_BIT,
              was, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, VK_QUEUE_FAMILY_IGNORED, VK_QUEUE_FAMILY_IGNORED, (VkImage)i->img, rr },
            { VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER, NULL, 0, VK_ACCESS_TRANSFER_WRITE_BIT,
              VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_QUEUE_FAMILY_IGNORED, VK_QUEUE_FAMILY_IGNORED, img, rr } };
        pvkCmdPipelineBarrier(cp->cb, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT, 0, 0, NULL, 0, NULL, 2, b);
        VkImageCopy reg[16]; const uint32_t nm = mips > 16 ? 16 : mips;
        for (uint32_t m = 0; m < nm; m++) {
            const uint32_t w = i->w >> m ? i->w >> m : 1, h = i->h >> m ? i->h >> m : 1, d = t == 7 ? (i->layers >> m ? i->layers >> m : 1) : 1;
            reg[m] = (VkImageCopy){ { VK_IMAGE_ASPECT_COLOR_BIT, m, 0, nl }, { 0, 0, 0 }, { VK_IMAGE_ASPECT_COLOR_BIT, m, 0, nl }, { 0, 0, 0 }, { w, h, d } };
        }
        pvkCmdCopyImage(cp->cb, (VkImage)i->img, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, img, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, nm, reg);
        VkImageMemoryBarrier a = { VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER, NULL, VK_ACCESS_TRANSFER_WRITE_BIT,
            VK_ACCESS_MEMORY_READ_BIT | VK_ACCESS_MEMORY_WRITE_BIT, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, was,
            VK_QUEUE_FAMILY_IGNORED, VK_QUEUE_FAMILY_IGNORED, img, rr };
        pvkCmdPipelineBarrier(cp->cb, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, 0, 0, NULL, 0, NULL, 1, &a);
        if (cp == &c0) { if (nvmtl_vk_submit_wait(&c0)) goto fail; }
        else t_mig_n++;
    }
    *old_out = *i;
    memset(&i->aviews, 0, sizeof i->aviews);   /* the old image's kept views go with it to old_out */
    { uint64_t aligned = (mr.size + 65535ull) & ~65535ull;
      g_alloc_bytes += mr.size; ab_move(ab_img(i), mr.size, 0);
      if (to_sysmem) { g_sys_bytes += mr.size; g_sys_align += aligned; g_res2_off++; g_res2_off_b += i->alloc; }
      else { g_vram_bytes += mr.size; g_img_align += aligned; nvmtl_vk_budget_charge(mr.size); g_res2_on++; g_res2_on_b += mr.size; } }
    i->img = img; i->mem = mem; i->view = view; i->alloc = mr.size; i->sysmem = to_sysmem ? 1 : 0; i->layout = (uint32_t)was;
    return 0;
fail:
    if (view) pvkDestroyImageView(g_dev, view, NULL);
    pvkDestroyImage(g_dev, img, NULL);
    pvkFreeMemory(g_dev, mem, NULL);
    g_res2_fail++;
    return -1;
}

int nvmtl_vk_buffer_migrate(nvk_buffer *b, int to_sysmem)
{
    if (g_state != 1 || !b || !b->sparse || !b->buf || !b->mem) return -1;
    if (!to_sysmem == !b->sysmem) return 1;
    VkMemoryRequirements mr; pvkGetBufferMemoryRequirements(g_dev, (VkBuffer)b->buf, &mr);
    int mt;
    if (to_sysmem) mt = nvmtl_vk_sysmem_type(mr.memoryTypeBits);
    else { if (nvmtl_vk_vram_wall0(mr.size, NULL, NULL, NULL, NULL)) return 1; mt = memtype(mr.memoryTypeBits, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT); }
    if (mt < 0) return -1;
    VkMemoryAllocateFlagsInfo mafi = { VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_FLAGS_INFO, NULL, VK_MEMORY_ALLOCATE_DEVICE_ADDRESS_BIT, 0 };
    VkMemoryAllocateInfo mai = { VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO, &mafi, mr.size, (uint32_t)mt };
    VkDeviceMemory nm = VK_NULL_HANDLE;
    if (pvkAllocateMemory(g_dev, &mai, NULL, &nm) != VK_SUCCESS) return to_sysmem ? -1 : 1;
    VkBufferCreateInfo tci = { VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO, NULL, 0, mr.size, VK_BUFFER_USAGE_TRANSFER_DST_BIT,
                               VK_SHARING_MODE_EXCLUSIVE, 0, NULL };
    VkBuffer tmp = VK_NULL_HANDLE;
    if (pvkCreateBuffer(g_dev, &tci, NULL, &tmp) != VK_SUCCESS) { pvkFreeMemory(g_dev, nm, NULL); return -1; }
    if (pvkBindBufferMemory(g_dev, tmp, nm, 0) != VK_SUCCESS) { pvkDestroyBuffer(g_dev, tmp, NULL); pvkFreeMemory(g_dev, nm, NULL); return -1; }
    { nvk_cmdbuf c; if (nvmtl_vk_cmd_begin(NULL, &c)) { pvkDestroyBuffer(g_dev, tmp, NULL); pvkFreeMemory(g_dev, nm, NULL); return -1; }
      VkMemoryBarrier pre = { VK_STRUCTURE_TYPE_MEMORY_BARRIER, NULL, VK_ACCESS_MEMORY_WRITE_BIT, VK_ACCESS_TRANSFER_READ_BIT };
      pvkCmdPipelineBarrier(c.cb, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT, 0, 1, &pre, 0, NULL, 0, NULL);
      VkBufferCopy bc = { 0, 0, b->size < mr.size ? b->size : mr.size };
      pvkCmdCopyBuffer(c.cb, (VkBuffer)b->buf, tmp, 1, &bc);
      VkMemoryBarrier post = { VK_STRUCTURE_TYPE_MEMORY_BARRIER, NULL, VK_ACCESS_TRANSFER_WRITE_BIT, VK_ACCESS_MEMORY_READ_BIT | VK_ACCESS_MEMORY_WRITE_BIT };
      pvkCmdPipelineBarrier(c.cb, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, 0, 1, &post, 0, NULL, 0, NULL);
      if (nvmtl_vk_submit_wait(&c)) { pvkDestroyBuffer(g_dev, tmp, NULL); pvkFreeMemory(g_dev, nm, NULL); return -1; } }
    pvkDestroyBuffer(g_dev, tmp, NULL);
    if (nvmtl_vk_sparse_bind((VkBuffer)b->buf, 1, nm, mr.size)) {
        if (nvmtl_vk_sparse_bind((VkBuffer)b->buf, 0, (VkDeviceMemory)b->mem, mr.size))
            nvlog("residency (res3): a %llu MB buffer is LEFT WITHOUT BACKING (rebind and restore both refused) - its GPU address will fault",
                  (unsigned long long)(mr.size >> 20));
        pvkFreeMemory(g_dev, nm, NULL);
        return -1;
    }
    pvkFreeMemory(g_dev, (VkDeviceMemory)b->mem, NULL);
    g_alloc_bytes -= b->alloc; g_alloc_bytes += mr.size; ab_move(ab_buf(b), mr.size, b->alloc);
    if (to_sysmem) { g_res3_off++; g_res3_off_b += b->alloc; }
    else { nvmtl_vk_budget_charge(mr.size); g_res3_on++; g_res3_on_b += mr.size; }
    b->mem = nm; b->alloc = mr.size; b->sysmem = to_sysmem ? 1 : 0;
    return 0;
}

void nvmtl_vk_queue_destroy(nvk_queue *q)
{
    if (g_state != 1 || !q) return;
    nvmtl_vk_buffer_destroy(&q->stage);
    if (q->pool) pvkDestroyCommandPool(g_dev, (VkCommandPool)q->pool, NULL);
    memset(q, 0, sizeof *q);
}

size_t nvmtl_vk_allocated_bytes(void) { return g_alloc_bytes; }
void nvmtl_vk_alloc_split(uint64_t out[NVMTL_AB_N])
{
    for (unsigned k = 0; k < NVMTL_AB_SUM; k++) out[k] = atomic_load_explicit(&g_ab[k], memory_order_relaxed);
    out[NVMTL_AB_TPARK] = atomic_load_explicit(&g_ab[NVMTL_AB_TPARK], memory_order_relaxed);
    out[NVMTL_AB_BPARK] = atomic_load_explicit(&g_ab[NVMTL_AB_BPARK], memory_order_relaxed);
}
void nvmtl_vk_buffer_account(nvk_buffer *b, uint32_t storage_mode)
{
    const unsigned k = storage_mode == NVMTL_MM_SHARED ? NVMTL_AB_BUF_SHARED : storage_mode == NVMTL_MM_MANAGED ? NVMTL_AB_BUF_MANAGED : NVMTL_AB_BUF_PRIVATE;
    if (!b || !b->buf || b->imported || b->placed || ab_buf(b) == k) return;   /* placed: its pool block or heap holds the memory */
    if (b->mem) ab_move(ab_buf(b), 0, b->alloc), ab_move(k, b->alloc, 0);
    b->ab = k + 1;
}
void nvmtl_vk_image_account(nvk_image *i, uint32_t storage_mode)
{
    const unsigned k = storage_mode == NVMTL_MM_SHARED ? NVMTL_AB_TEX_SHARED : storage_mode == NVMTL_MM_MANAGED ? NVMTL_AB_TEX_MANAGED : NVMTL_AB_TEX_PRIVATE;
    if (!i || !i->img || ab_img(i) == k) return;
    if (!i->placed && i->mem) ab_move(ab_img(i), 0, i->alloc), ab_move(k, i->alloc, 0);
    i->ab = k + 1;
}
const nvmtl_mem_model *nvmtl_vk_mem_model(void) { static const nvmtl_mem_model down; return g_state == 1 ? &g_mm : &down; }

/* One reusable staging buffer per thread for surface uploads, instead of a new one per upload (community patch #96).
 * The upload itself stays synchronous: #96 also deferred the fence wait to overlap uploads, but
 * nvmtl_vk_image_destroy() frees an image and its memory at once, so an app that uploads a surface and frees it
 * (IOSurface-backed textures do) would leave the GPU copying into freed memory. A thread keeps at most
 * NVMTL_UPSTAGE_KEEP bytes between uploads (a 4K BGRA frame); a larger one-off upload frees its buffer afterwards. */
#define NVMTL_UPSTAGE_KEEP (32u << 20)
typedef struct { nvk_buffer buf; nvk_cmdbuf cb; } nvmtl_upstage;
static pthread_key_t g_upstage_key; static pthread_once_t g_upstage_once = PTHREAD_ONCE_INIT;
static void nvmtl_upstage_free(void *p)
{
    nvmtl_upstage *st = p;
    if (!st) return;
    if (st->buf.buf) nvmtl_vk_buffer_destroy(&st->buf);
    free(st);
}
static void nvmtl_upstage_key_make(void)
{
    if (pthread_key_create(&g_upstage_key, nvmtl_upstage_free)) nvlog("stage: pthread_key_create FAILED");
}
static nvmtl_upstage *nvmtl_upstage_get(size_t size)
{
    pthread_once(&g_upstage_once, nvmtl_upstage_key_make);
    nvmtl_upstage *st = pthread_getspecific(g_upstage_key);
    if (!st) {
        st = calloc(1, sizeof *st);
        if (!st) return NULL;
        if (pthread_setspecific(g_upstage_key, st)) { free(st); return NULL; }
    }
    if (!st->buf.buf || st->buf.size < size) {
        if (st->buf.buf) nvmtl_vk_buffer_destroy(&st->buf);
        memset(&st->buf, 0, sizeof st->buf);
        if (nvmtl_vk_buffer_create(size, 1, &st->buf)) { memset(&st->buf, 0, sizeof st->buf); return NULL; }
    }
    return st;
}

// Streaming loads avoid serial PCIe reads from write-combining IOSurface pages.
// Ordinary memory, unaligned sources, short rows, and other CPUs retain memcpy.
#if defined(__x86_64__)
#include <immintrin.h>
__attribute__((target("sse4.1")))
static void nvmtl_copy_surface_stream(void *dst, const void *src, size_t n)
{
    const __m128i *s = (const __m128i *)src;
    char *d = (char *)dst;
    const size_t blocks = n / 64;
    _mm_mfence();
    for (size_t i = 0; i < blocks; i++, s += 4, d += 64) {
        const __m128i a = _mm_stream_load_si128((__m128i *)s);
        const __m128i b = _mm_stream_load_si128((__m128i *)s + 1);
        const __m128i c = _mm_stream_load_si128((__m128i *)s + 2);
        const __m128i e = _mm_stream_load_si128((__m128i *)s + 3);
        _mm_storeu_si128((__m128i *)d, a);
        _mm_storeu_si128((__m128i *)(d + 16), b);
        _mm_storeu_si128((__m128i *)(d + 32), c);
        _mm_storeu_si128((__m128i *)(d + 48), e);
    }
    _mm_mfence();
    memcpy(d, s, n - blocks * 64);
}
#endif
static void nvmtl_copy_from_surface(void *dst, const void *src, size_t n)
{
#if defined(__x86_64__)
    if (n >= 4096 && !((uintptr_t)src & 15) && __builtin_cpu_supports("sse4.1")) {
        nvmtl_copy_surface_stream(dst, src, n); return;
    }
#endif
    memcpy(dst, src, n);
}

int nvmtl_vk_image_write(nvk_queue *q, nvk_image *img, const void *src, size_t row_bytes)
{
    nvmtl_vk_tex_park_use(NULL, img);   /* R6: a CPU write */
    const size_t bpp = img->bpp ? img->bpp : 4;
    const uint32_t cols = nvmtl_blocks(img->w, img->bw), rows = nvmtl_blocks(img->h, img->bh);
    if (row_bytes < (size_t)cols * bpp) { nvlog("image_write: bytesPerRow %zu < %u blocks * %zu B", row_bytes, cols, bpp); return -1; }
    const size_t tight = (size_t)cols * bpp;
    nvmtl_upstage *sl = nvmtl_upstage_get(tight * (size_t)rows);
    if (!sl) return -1;
    uint8_t *dst = (uint8_t *)sl->buf.map;
    if (row_bytes == tight) nvmtl_copy_from_surface(dst, src, tight * (size_t)rows);   /* a 4K surface is 2160 rows of 15 KB: one pass, not 2160 calls */
    else for (uint32_t y = 0; y < rows; y++)
        nvmtl_copy_from_surface(dst + (size_t)y * tight, (const uint8_t *)src + (size_t)y * row_bytes, tight);
    nvk_cmdbuf *const c = &sl->cb;
    if (nvmtl_vk_cmd_begin(q, c)) return -1;
    VkImageSubresourceRange range = { nvmtl_barrier_aspect(img), 0, 1, 0, 1 };
    VkImageMemoryBarrier toDst = { VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER, NULL, 0, VK_ACCESS_TRANSFER_WRITE_BIT,
        VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
        VK_QUEUE_FAMILY_IGNORED, VK_QUEUE_FAMILY_IGNORED, (VkImage)img->img, range };
    pvkCmdPipelineBarrier(c->cb, VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT, 0, 0, NULL, 0, NULL, 1, &toDst);
    VkBufferImageCopy bic = { 0, 0, 0, { nvmtl_copy_aspect(img), 0, 0, 1 }, { 0, 0, 0 }, { img->w, img->h, 1 } };
    pvkCmdCopyBufferToImage(c->cb, (VkBuffer)sl->buf.buf, (VkImage)img->img, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &bic);
    VkImageMemoryBarrier toRead = { VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER, NULL,
        VK_ACCESS_TRANSFER_WRITE_BIT, VK_ACCESS_SHADER_READ_BIT,
        VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL,
        VK_QUEUE_FAMILY_IGNORED, VK_QUEUE_FAMILY_IGNORED, (VkImage)img->img, range };
    pvkCmdPipelineBarrier(c->cb, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT, 0, 0, NULL, 0, NULL, 1, &toRead);
    img->layout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
    const int rc = nvmtl_vk_submit_wait_at(c, "surface upload");
    if (sl->buf.size > NVMTL_UPSTAGE_KEEP) { nvmtl_vk_buffer_destroy(&sl->buf); memset(&sl->buf, 0, sizeof sl->buf); }
    return rc;
}

int nvmtl_vk_copy_buffer(nvk_queue *q, nvk_buffer *src, size_t srcOff, nvk_buffer *dst, size_t dstOff, size_t size)
{
    const uint64_t t0 = nvmtl_perf_now();
    nvk_cmdbuf c; if (nvmtl_vk_cmd_begin(q, &c)) return -1;
    if (nvmtl_vk_cmd_copy_buffer(&c, src, srcOff, dst, dstOff, size)) { nvmtl_vk_cmd_abandon(&c); return -1; }
    const int k0 = g_perf_kind; g_perf_kind |= 2;
    const int r = nvmtl_vk_submit_wait(&c);
    g_perf_kind = k0;
    nvmtl_perf_note(NVP_COPY, t0, size);
    return r;
}

// Reads the w x h texels at (x, y) of level 0, layer 0 into dst, the image's level 0 at row_bytes per row; x, y, w and
// h are whole blocks.
static int nvmtl_vk_image_read_rect_impl(nvk_queue *q, nvk_image *img, void *dst, size_t row_bytes,
                                        uint32_t x, uint32_t y, uint32_t w, uint32_t h, int preserve_layout)
{
    nvmtl_vk_image_upload_barrier(img);   // a readback must observe a pending async upload: finish it first
    const size_t bpp = img->bpp ? img->bpp : 4;
    const uint32_t full = nvmtl_blocks(img->w, img->bw);
    if (row_bytes < (size_t)full * bpp) { nvlog("image_read: bytesPerRow %zu < %u blocks * %zu B", row_bytes, full, bpp); return -1; }
    const uint32_t cols = nvmtl_blocks(w, img->bw), rows = nvmtl_blocks(h, img->bh);
    const size_t x0 = (size_t)nvmtl_blocks(x, img->bw) * bpp, y0 = nvmtl_blocks(y, img->bh);
    nvk_buffer stage;
    if (nvmtl_vk_stage(q, (size_t)cols * rows * bpp, 1, &stage)) return -1;
    nvk_cmdbuf c; if (nvmtl_vk_cmd_begin(q, &c)) return -1;
    // SurfaceOut also reads images last used as sampled/storage images or blit
    // destinations. A completed fence does not change their image layout or
    // provide the transfer-read dependency. Transition the copied subresource.
    VkImageSubresourceRange range = { nvmtl_barrier_aspect(img), 0, 1, 0, 1 };
    const VkImageLayout original = (VkImageLayout)img->layout;
    if (preserve_layout && original == VK_IMAGE_LAYOUT_UNDEFINED) { nvmtl_vk_cmd_abandon(&c); return -1; }
    VkImageMemoryBarrier toSrc = { VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER, NULL,
        VK_ACCESS_MEMORY_WRITE_BIT | VK_ACCESS_MEMORY_READ_BIT, VK_ACCESS_TRANSFER_READ_BIT,
        original, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
        VK_QUEUE_FAMILY_IGNORED, VK_QUEUE_FAMILY_IGNORED, (VkImage)img->img, range };
    pvkCmdPipelineBarrier(c.cb, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT,
                         0, 0, NULL, 0, NULL, 1, &toSrc);
    VkBufferImageCopy bic = { 0, 0, 0, { nvmtl_copy_aspect(img), 0, 0, 1 }, { (int32_t)x, (int32_t)y, 0 }, { w, h, 1 } };
    pvkCmdCopyImageToBuffer(c.cb, img->img, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, stage.buf, 1, &bic);
    if (preserve_layout) {
        VkImageMemoryBarrier restore = toSrc;
        restore.srcAccessMask = VK_ACCESS_TRANSFER_READ_BIT;
        restore.dstAccessMask = VK_ACCESS_MEMORY_READ_BIT | VK_ACCESS_MEMORY_WRITE_BIT;
        restore.oldLayout = VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL;
        restore.newLayout = original;
        pvkCmdPipelineBarrier(c.cb, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT,
                             0, 0, NULL, 0, NULL, 1, &restore);
    } else {
        img->layout = VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL;
    }
    if (nvmtl_vk_submit_wait(&c)) return -1;
    const uint8_t *src = (const uint8_t *)stage.map;
    for (uint32_t r = 0; r < rows; r++) memcpy((uint8_t *)dst + (y0 + r) * row_bytes + x0, src + (size_t)r * cols * bpp, (size_t)cols * bpp);
    return 0;
}
int nvmtl_vk_image_read_rect(nvk_queue *q, nvk_image *img, void *dst, size_t row_bytes,
                             uint32_t x, uint32_t y, uint32_t w, uint32_t h)
{ nvmtl_vk_tex_park_use(NULL, img);   /* R6: a CPU read */
  return nvmtl_vk_image_read_rect_impl(q, img, dst, row_bytes, x, y, w, h, 0); }

int nvmtl_vk_image_read_preserving_layout(nvk_queue *q, nvk_image *img, void *dst, size_t row_bytes)
{ nvmtl_vk_tex_park_use(NULL, img);   /* R6: a CPU read */
  return nvmtl_vk_image_read_rect_impl(q, img, dst, row_bytes, 0, 0, img->w, img->h, 1); }

int nvmtl_vk_image_read(nvk_queue *q, nvk_image *img, void *dst, size_t row_bytes)
{ return nvmtl_vk_image_read_rect(q, img, dst, row_bytes, 0, 0, img->w, img->h); }

static void img_to(nvk_cmdbuf *c, nvk_image *img, VkImageLayout to,
                   VkAccessFlags srcA, VkAccessFlags dstA, VkPipelineStageFlags srcS, VkPipelineStageFlags dstS)
{
    if ((VkImageLayout)img->layout == to) return;
    VkImageSubresourceRange r = { nvmtl_barrier_aspect(img), 0, img->mips ? img->mips : 1, 0, nvmtl_vk_view_layers_of(img) };
    VkImageMemoryBarrier b = { VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER, NULL, srcA, dstA,
        (VkImageLayout)img->layout, to, VK_QUEUE_FAMILY_IGNORED, VK_QUEUE_FAMILY_IGNORED, (VkImage)img->img, r };
    nvmtl_sample_pattern pattern = c->sample_pattern;
    VkSampleLocationEXT positions[8]; VkSampleLocationsInfoEXT locations;
    if (g_sample_locations && img->samples > 1 && (r.aspectMask & VK_IMAGE_ASPECT_DEPTH_BIT)) {
        if (pattern.count != img->samples) nvmtl_sample_default(img->samples, &pattern);
        locations = nvmtl_sample_info(&pattern, positions);

        b.pNext = &locations;
    }
    pvkCmdPipelineBarrier(c->cb, srcS, dstS, 0, 0, NULL, 0, NULL, 1, &b);
    img->layout = to;
}

static void nvmtl_private_depth_layout(nvk_cmdbuf *c, nvk_image *img, VkImageLayout to)
{
    VkSampleLocationEXT positions[8]; nvmtl_sample_pattern pattern;
    if (nvmtl_sample_default(img->samples ? img->samples : 1, &pattern)) return;
    VkSampleLocationsInfoEXT locations = nvmtl_sample_info(&pattern, positions);
    VkImageMemoryBarrier b = { VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER, &locations,
        VK_ACCESS_MEMORY_READ_BIT | VK_ACCESS_MEMORY_WRITE_BIT,
        VK_ACCESS_MEMORY_READ_BIT | VK_ACCESS_MEMORY_WRITE_BIT,
        VK_IMAGE_LAYOUT_UNDEFINED, to, VK_QUEUE_FAMILY_IGNORED, VK_QUEUE_FAMILY_IGNORED,
        (VkImage)img->img, {nvmtl_barrier_aspect(img), 0, img->mips ? img->mips : 1, 0, img->layers ? img->layers : 1} };
    pvkCmdPipelineBarrier(c->cb, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, 0, 0, NULL, 0, NULL, 1, &b);
    img->layout = to;
}
int nvmtl_vk_cmd_prepare_sampled_image(nvk_cmdbuf *c, nvk_image *img, int storage)
{
    if (!c || !img || c->in_rp) return -1;
    const VkImageLayout to = storage ? VK_IMAGE_LAYOUT_GENERAL : VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
    if (g_sample_locations && img->samples > 1 && (nvmtl_barrier_aspect(img) & VK_IMAGE_ASPECT_DEPTH_BIT))
        nvmtl_private_depth_layout(c, img, to);
    else img_to(c, img, to, VK_ACCESS_MEMORY_READ_BIT | VK_ACCESS_MEMORY_WRITE_BIT,
                VK_ACCESS_SHADER_READ_BIT | (storage ? VK_ACCESS_SHADER_WRITE_BIT : 0),
                VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT);
    return 0;
}

// Asynchronous texture upload (default ON; NVMTL_ASYNC_TEX_UPLOAD=0 turns it off). replaceRegion otherwise submits a copy
// and drains the GPU before returning, so a GL app that uploads many textures per frame stalls once per
// upload. With the flag on, a region upload gets its OWN staging buffer and command buffer, is submitted
// without waiting, and its handle is kept on the image (nvk_image.up_token). The handle is finished (fence
// waited, staging freed) before anything overwrites, reads back or frees that image's memory -- see
// plugin/nvmtl_tex_upload.h for the invariants (unit-tested in tests/TexUploadTests.c). An earlier attempt
// (community PR #96) deferred the wait without this lifetime guard and corrupted IOSurface textures that are
// uploaded then destroyed; the guard below is what makes it safe, and it is a no-op on the synchronous path
// because up_token is only ever set here.
static int nvmtl_async_tex_upload(void)
{
    static int on = -1;
    if (on < 0) {
        on = nvmtl_up_async_flag(getenv("NVMTL_ASYNC_TEX_UPLOAD"));
        nvlog("vk: async texture upload %s", on ? "ON (default)" : "OFF (NVMTL_ASYNC_TEX_UPLOAD=0)");
    }
    return on;
}
typedef struct nvmtl_asyncup { nvmtl_inflight infl; nvk_buffer stage; nvk_cmdbuf cb;
                                nvk_image *img; struct nvmtl_asyncup *prev, *next; } nvmtl_asyncup;
static pthread_mutex_t g_asyncup_mutex = PTHREAD_MUTEX_INITIALIZER;
/* Pending uploads of all images, oldest first, under g_asyncup_mutex: an upload is on the list exactly while its
   image's up_token names it (images live at stable addresses and every path that frees or moves one takes the
   token first), so finishing the oldest past the cap (nvmtl_up_pending_over) clears that token. */
static nvmtl_asyncup *g_asyncup_old, *g_asyncup_new;
static nvmtl_up_pending g_asyncup_pending;
static void nvmtl_asyncup_unlink(nvmtl_asyncup *au)
{
    if (au->prev) au->prev->next = au->next; else g_asyncup_old = au->next;
    if (au->next) au->next->prev = au->prev; else g_asyncup_new = au->prev;
    au->prev = au->next = NULL;
    nvmtl_up_pending_remove(&g_asyncup_pending, au->stage.size);
}
// Atomically read and clear an image's pending async-upload handle (the consume/finish-first decision).
static uint64_t nvmtl_asyncup_take(nvk_image *img)
{
    if (!img) return 0;
    pthread_mutex_lock(&g_asyncup_mutex);
    nvmtl_up_state s = { img->up_token };
    const uint64_t token = nvmtl_up_before_consume(&s);
    img->up_token = 0;
    if (token) nvmtl_asyncup_unlink((nvmtl_asyncup *)(uintptr_t)token);
    pthread_mutex_unlock(&g_asyncup_mutex);
    return token;
}
static void nvmtl_asyncup_finish(uint64_t token);
static void nvmtl_asyncup_store(nvk_image *img, uint64_t token)
{
    nvmtl_asyncup *au = (nvmtl_asyncup *)(uintptr_t)token, *done[8]; unsigned nd = 0;
    pthread_mutex_lock(&g_asyncup_mutex);
    nvmtl_up_state s = { img->up_token };
    nvmtl_up_set(&s, token);
    img->up_token = s.infl;
    au->img = img; au->next = NULL; au->prev = g_asyncup_new;
    if (g_asyncup_new) g_asyncup_new->next = au; else g_asyncup_old = au;
    g_asyncup_new = au;
    nvmtl_up_pending_add(&g_asyncup_pending, au->stage.size);
    while (nd < 8 && nvmtl_up_pending_over(&g_asyncup_pending) && g_asyncup_old != au) {
        nvmtl_asyncup *old = g_asyncup_old;
        nvmtl_asyncup_unlink(old);
        old->img->up_token = 0;
        done[nd++] = old;
    }
    pthread_mutex_unlock(&g_asyncup_mutex);
    for (unsigned i = 0; i < nd; i++) nvmtl_asyncup_finish((uint64_t)(uintptr_t)done[i]);
}
// Finish (fence-wait) and free a handle taken from an image. Called OUTSIDE the lock so one image's wait
// never blocks uploads to another; a no-op on 0 (which is every call on the synchronous path).
static void nvmtl_asyncup_finish(uint64_t token)
{
    if (!token) return;
    nvmtl_asyncup *au = (nvmtl_asyncup *)(uintptr_t)token;
    nvmtl_vk_submit_finish(&au->infl);
    nvmtl_vk_buffer_destroy(&au->stage);
    free(au);
}
// Public guard for the consumers (readback, surface-out, migration, destroy): finish a pending upload first.
void nvmtl_vk_image_upload_barrier(nvk_image *img) { nvmtl_asyncup_finish(nvmtl_asyncup_take(img)); }

int nvmtl_vk_image_write_region_level(nvk_queue *q, nvk_image *img, const void *src, size_t row_bytes,
                                      uint32_t x, uint32_t y, uint32_t w, uint32_t h, uint32_t level)
{ return nvmtl_vk_image_write_region_level_layer(q, img, src, row_bytes, x, y, w, h, level, 0); }
int nvmtl_vk_image_write_region_level_layer(nvk_queue *q, nvk_image *img, const void *src, size_t row_bytes,
                                      uint32_t x, uint32_t y, uint32_t w, uint32_t h, uint32_t level, uint32_t layer)
{
    nvmtl_vk_tex_park_use(NULL, img);   /* R6: a CPU write */
    if (layer >= (img->layers ? img->layers : 1)) { nvlog("image_write_region: layer %u — this image has %u", layer, img->layers ? img->layers : 1); return -1; }
    { const uint32_t lw = img->w >> level ? img->w >> level : 1, lh = img->h >> level ? img->h >> level : 1;
      if (!w || !h || x + w > lw || y + h > lh) { nvlog("image_write_region: %ux%u at (%u,%u) is outside %ux%u (level %u)", w, h, x, y, lw, lh, level); return -1; } }
    const size_t bpp = img->bpp ? img->bpp : 4;
    const uint32_t cols = nvmtl_blocks(w, img->bw), rows = nvmtl_blocks(h, img->bh);
    if (img->bw > 1 && ((x % img->bw) || (y % img->bh))) { nvlog("image_write_region: origin (%u,%u) is not block-aligned (%ux%u blocks)", x, y, img->bw, img->bh); return -1; }
    if (row_bytes < (size_t)cols * bpp) { nvlog("image_write_region: bytesPerRow %zu < %u blocks * %zu B", row_bytes, cols, bpp); return -1; }
    const size_t bytes = (size_t)cols * rows * bpp;
    // Decide sync vs async. Async gives the upload its own staging buffer + command buffer so the submission
    // can be left in flight; sync keeps the shared per-thread staging buffer and waits (the default path).
    nvmtl_up_state upst = { img->up_token };
    uint64_t finish_first = 0;
    const nvmtl_up_submit mode = nvmtl_up_before_upload(&upst, nvmtl_async_tex_upload(), &finish_first);
    nvmtl_asyncup *au = NULL;
    nvk_buffer *stageb, stage_sync;
    nvk_cmdbuf local_cb, *c;
    if (mode == NVMTL_UP_SUBMIT_ASYNC) {
        // a prior async upload to THIS image must land before we overwrite the texture or its staging
        if (finish_first) nvmtl_asyncup_finish(nvmtl_asyncup_take(img));
        au = (nvmtl_asyncup *)calloc(1, sizeof *au);
        if (!au || nvmtl_vk_buffer_create(bytes, 1, &au->stage)) { free(au); au = NULL; }   // fall back to sync
    }
    if (au) { stageb = &au->stage; c = &au->cb; }
    else {
        if (nvmtl_vk_stage(q, bytes, 0, &stage_sync)) return -1;
        stageb = &stage_sync; c = &local_cb;
    }
    uint8_t *dst = (uint8_t *)stageb->map;
    for (uint32_t r = 0; r < rows; r++) memcpy(dst + (size_t)r * cols * bpp, (const uint8_t *)src + (size_t)r * row_bytes, (size_t)cols * bpp);
    if (nvmtl_vk_cmd_begin(q, c)) { if (au) { nvmtl_vk_buffer_destroy(&au->stage); free(au); } return -1; }
    img_to(c, img, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 0, VK_ACCESS_TRANSFER_WRITE_BIT,
           VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT);
    VkBufferImageCopy bic = { 0, 0, 0, { nvmtl_copy_aspect(img), level, img->mtl_type == 7 ? 0u : layer, 1 }, { (int32_t)x, (int32_t)y, img->mtl_type == 7 ? (int32_t)layer : 0 }, { w, h, 1 } };
    pvkCmdCopyBufferToImage(c->cb, (VkBuffer)stageb->buf, (VkImage)img->img, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &bic);
    /* Every later reader is ordered after the copy, not only fragment sampling: a vertex or compute stage
       sampling it, or a blit or copy reading it (an async upload is not waited, so this barrier is all there is). */
    img_to(c, img, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL, VK_ACCESS_TRANSFER_WRITE_BIT, VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_TRANSFER_READ_BIT,
           VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT);
    if (au) {
        // submit without waiting; queue order + the barrier above order the copy before any later
        // command that reads this image, and the handle is finished before a readback, destroy or re-upload.
        if (nvmtl_vk_submit_begin_at(c, &au->infl, "tex upload async")) { nvmtl_vk_buffer_destroy(&au->stage); free(au); return -1; }
        nvmtl_asyncup_store(img, (uint64_t)(uintptr_t)au);
        return 0;
    }
    return nvmtl_vk_submit_wait(c);
}

int nvmtl_vk_image_read_region_level(nvk_queue *q, nvk_image *img, void *dst, size_t row_bytes,
                                     uint32_t x, uint32_t y, uint32_t w, uint32_t h, uint32_t level)
{ return nvmtl_vk_image_read_region_level_layer(q, img, dst, row_bytes, x, y, w, h, level, 0); }
int nvmtl_vk_image_read_region_level_layer(nvk_queue *q, nvk_image *img, void *dst, size_t row_bytes,
                                     uint32_t x, uint32_t y, uint32_t w, uint32_t h, uint32_t level, uint32_t layer)
{
    nvmtl_vk_tex_park_use(NULL, img);   /* R6: a CPU read */
    nvmtl_vk_image_upload_barrier(img);   // a readback must observe a pending async upload: finish it first
    if (layer >= (img->layers ? img->layers : 1)) { nvlog("image_read_region: layer %u — this image has %u", layer, img->layers ? img->layers : 1); return -1; }
    { const uint32_t lw = img->w >> level ? img->w >> level : 1, lh = img->h >> level ? img->h >> level : 1;
      if (!w || !h || x + w > lw || y + h > lh) { nvlog("image_read_region: %ux%u at (%u,%u) is outside %ux%u (level %u)", w, h, x, y, lw, lh, level); return -1; } }
    const size_t bpp = img->bpp ? img->bpp : 4;
    const uint32_t cols = nvmtl_blocks(w, img->bw), rows = nvmtl_blocks(h, img->bh);
    if (img->bw > 1 && ((x % img->bw) || (y % img->bh))) { nvlog("image_read_region: origin (%u,%u) is not block-aligned", x, y); return -1; }
    if (row_bytes < (size_t)cols * bpp) { nvlog("image_read_region: bytesPerRow %zu < %u blocks * %zu B", row_bytes, cols, bpp); return -1; }
    nvk_buffer stage;
    if (nvmtl_vk_stage(q, (size_t)cols * rows * bpp, 1, &stage)) return -1;
    nvk_cmdbuf c; if (nvmtl_vk_cmd_begin(q, &c)) return -1;
    img_to(&c, img, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, VK_ACCESS_SHADER_READ_BIT, VK_ACCESS_TRANSFER_READ_BIT,
           VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT);
    VkBufferImageCopy bic = { 0, 0, 0, { nvmtl_copy_aspect(img), level, img->mtl_type == 7 ? 0u : layer, 1 }, { (int32_t)x, (int32_t)y, img->mtl_type == 7 ? (int32_t)layer : 0 }, { w, h, 1 } };
    pvkCmdCopyImageToBuffer(c.cb, (VkImage)img->img, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, (VkBuffer)stage.buf, 1, &bic);
    if (nvmtl_vk_submit_wait(&c)) return -1;
    const uint8_t *src = (const uint8_t *)stage.map;
    for (uint32_t r = 0; r < rows; r++) memcpy((uint8_t *)dst + (size_t)r * row_bytes, src + (size_t)r * cols * bpp, (size_t)cols * bpp);
    return 0;
}

int nvmtl_vk_copy_image(nvk_queue *q, nvk_image *src, uint32_t sx, uint32_t sy,
                        nvk_image *dst, uint32_t dx, uint32_t dy, uint32_t w, uint32_t h)
{
    nvk_cmdbuf c; if (nvmtl_vk_cmd_begin(q, &c)) return -1;
    if (nvmtl_vk_cmd_copy_image(&c, src, sx, sy, dst, dx, dy, w, h)) { nvmtl_vk_cmd_abandon(&c); return -1; }
    return nvmtl_vk_submit_wait(&c);
}

int nvmtl_vk_copy_buffer_to_image(nvk_queue *q, nvk_buffer *b, size_t off, uint32_t row_bytes,
                                  nvk_image *img, uint32_t x, uint32_t y, uint32_t w, uint32_t h)
{
    return nvmtl_vk_copy_buffer_to_image_layer(q, b, off, row_bytes, img, x, y, w, h, 0);
}
int nvmtl_vk_copy_buffer_to_image_layer(nvk_queue *q, nvk_buffer *b, size_t off, uint32_t row_bytes,
                                  nvk_image *img, uint32_t x, uint32_t y, uint32_t w, uint32_t h, uint32_t layer)
{
    nvk_cmdbuf c; if (nvmtl_vk_cmd_begin(q, &c)) return -1;
    if (nvmtl_vk_cmd_copy_buffer_to_image_layer(&c, b, off, row_bytes, img, x, y, w, h, layer)) { nvmtl_vk_cmd_abandon(&c); return -1; }
    return nvmtl_vk_submit_wait(&c);
}

int nvmtl_vk_copy_image_to_buffer(nvk_queue *q, nvk_image *img, uint32_t x, uint32_t y, uint32_t w, uint32_t h,
                                  nvk_buffer *b, size_t off, uint32_t row_bytes)
{
    return nvmtl_vk_copy_image_to_buffer_layer(q, img, x, y, w, h, b, off, row_bytes, 0);
}
int nvmtl_vk_copy_image_to_buffer_layer(nvk_queue *q, nvk_image *img, uint32_t x, uint32_t y, uint32_t w, uint32_t h,
                                  nvk_buffer *b, size_t off, uint32_t row_bytes, uint32_t layer)
{
    nvk_cmdbuf c; if (nvmtl_vk_cmd_begin(q, &c)) return -1;
    if (nvmtl_vk_cmd_copy_image_to_buffer_layer(&c, img, x, y, w, h, b, off, row_bytes, layer)) { nvmtl_vk_cmd_abandon(&c); return -1; }
    return nvmtl_vk_submit_wait(&c);
}

void nvmtl_vk_cmd_draw_indirect(nvk_cmdbuf *c, nvk_buffer *b, size_t off)
{
    if (c->nobind) return;
    nvmtl_pt_draw(c);
    pvkCmdDrawIndirect(c->cb, (VkBuffer)b->buf, off, 1, 0);
}
int nvmtl_vk_cmd_draw_patches(nvk_cmdbuf *c, const nvk_pipeline *p, uint64_t fac, uint32_t istride, float scale, uint64_t cpx, uint64_t pix,
                              uint32_t start, uint32_t count, uint32_t instances, uint32_t baseInstance, nvk_buffer *ind, size_t indoff)
{
    if (c->nobind) return 0;
    if (!p || !p->tess || !fac) return -1;
    struct { uint64_t fac, cpx, pix; uint32_t istride; float scale; uint64_t vb[NVMTL_TESS_NVB]; } pc;
    _Static_assert(sizeof pc == NVMTL_TESS_PC_BYTES, "the TESC's push-constant block is 96 bytes, offsets 0/8/16/24/28/32");
    memset(&pc, 0, sizeof pc); pc.fac = fac; pc.cpx = cpx; pc.pix = pix; pc.istride = istride; pc.scale = scale;
    nvmtl_bindtable *t = (nvmtl_bindtable *)c->table;
    for (uint32_t k = 0; k < p->tess_nvb && k < NVMTL_TESS_NVB; k++) {
        uint32_t i = p->tess_vb[k]; nvmtl_slot *sl = t && i < NVMTL_NVIN ? &t->s[0][i] : NULL;
        if (!sl || sl->kind != NVMTL_SLOT_BUF || !sl->h || !sl->address) { static int said; if (said++ < 8) nvlog("tess draw: the pipeline pulls "
            "control points from vertex buffer index %u and nothing is bound there — NOT drawn", i); return -1; }
        pc.vb[k] = sl->address + sl->off;
        if (pc.vb[k] & 3) { static int said2; if (said2++ < 8) nvlog("tess draw: vertex buffer index %u is bound at an offset that is not "
            "4-byte aligned — NOT drawn (the TESC loads whole words)", i); return -1; }
    }
    pvkCmdPushConstants(c->cb, (VkPipelineLayout)p->layout, VK_SHADER_STAGE_TESSELLATION_CONTROL_BIT, 0, sizeof pc, &pc);
    pvkCmdSetPrimitiveTopology(c->cb, VK_PRIMITIVE_TOPOLOGY_PATCH_LIST);
    pvkCmdSetPrimitiveRestartEnable(c->cb, VK_FALSE);
    c->dyn.topo1 = 0;   /* D4b DP7: the next draw sets its topology again */
    nvmtl_pt_draw(c);
    if (ind) pvkCmdDrawIndirect(c->cb, (VkBuffer)ind->buf, indoff, 1, 0);
    else pvkCmdDraw(c->cb, count, instances ? instances : 1, start, baseInstance);
    { static int told; if (!told++) nvlog("tess: first patch draw in this process (%s)", ind ? "indirect" : "direct"); }
    return 0;
}
void nvmtl_vk_cmd_draw_indexed_indirect(nvk_cmdbuf *c, nvk_buffer *idx, size_t idxOff, int is32, nvk_buffer *b, size_t off)
{
    if (!nvmtl_index_range_ok(idx, idxOff)) return;
    if (nvmtl_dyn_index_buffer(&c->dyn, idx->buf, idxOff, is32))   /* #971 */
        pvkCmdBindIndexBuffer(c->cb, (VkBuffer)idx->buf, idxOff, is32 ? VK_INDEX_TYPE_UINT32 : VK_INDEX_TYPE_UINT16);
    if (c->nobind) return;
    nvmtl_pt_draw(c);
    pvkCmdDrawIndexedIndirect(c->cb, (VkBuffer)b->buf, off, 1, 0);
}
void nvmtl_vk_cmd_dispatch_indirect(nvk_cmdbuf *c, nvk_pipeline *p, nvk_buffer *b, size_t off)
{
    pvkCmdBindPipeline(c->cb, VK_PIPELINE_BIND_POINT_COMPUTE, (VkPipeline)p->pipe);
    nvmtl_crumb_bound(c, p, (VkPipeline)p->pipe, BSXE_TDR_CRUMB_KIND_COMPUTE, NULL, NULL);
    if (c->nobind) return;
    pvkCmdDispatchIndirect(c->cb, (VkBuffer)b->buf, off);
}

void nvmtl_vk_cmd_barrier(nvk_cmdbuf *c)
{
    if (c->in_rp && c->coverage_pass) {
        nvmtl_coverage_feedback_barrier(c);
        return;
    }
    VkMemoryBarrier mb = { VK_STRUCTURE_TYPE_MEMORY_BARRIER, NULL,
        VK_ACCESS_MEMORY_WRITE_BIT, VK_ACCESS_MEMORY_READ_BIT | VK_ACCESS_MEMORY_WRITE_BIT };
    pvkCmdPipelineBarrier(c->cb, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT,
                          0, 1, &mb, 0, NULL, 0, NULL);
}
void nvmtl_vk_cmd_barrier_c2c(nvk_cmdbuf *c)
{
    VkMemoryBarrier mb = { VK_STRUCTURE_TYPE_MEMORY_BARRIER, NULL,
        VK_ACCESS_SHADER_WRITE_BIT, VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_SHADER_WRITE_BIT | VK_ACCESS_UNIFORM_READ_BIT };
    pvkCmdPipelineBarrier(c->cb, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT,
                          0, 1, &mb, 0, NULL, 0, NULL);
}

int nvmtl_vk_rt_available(void) { return nvmtl_vk_init() ? 0 : g_rt; }

static uint32_t nvmtl_fill_geometries(const nvmtl_geom *g, uint32_t n, uint64_t instances_addr, uint32_t instance_count, int instance,
                                      VkAccelerationStructureGeometryKHR *out, uint32_t *counts)
{
    if (instance) {
        out[0] = (VkAccelerationStructureGeometryKHR){ VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_GEOMETRY_KHR, NULL, VK_GEOMETRY_TYPE_INSTANCES_KHR };
        out[0].geometry.instances = (VkAccelerationStructureGeometryInstancesDataKHR){
            VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_GEOMETRY_INSTANCES_DATA_KHR, NULL, VK_FALSE, { .deviceAddress = instances_addr } };
        counts[0] = instance_count;
        return 1;
    }
    for (uint32_t i = 0; i < n; i++) {
        out[i] = (VkAccelerationStructureGeometryKHR){ VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_GEOMETRY_KHR, NULL,
                                                        g[i].is_boxes ? VK_GEOMETRY_TYPE_AABBS_KHR : VK_GEOMETRY_TYPE_TRIANGLES_KHR };
        if (g[i].is_boxes)
            out[i].geometry.aabbs = (VkAccelerationStructureGeometryAabbsDataKHR){
                VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_GEOMETRY_AABBS_DATA_KHR, NULL, { .deviceAddress = g[i].boxes }, g[i].box_stride };
        else
            out[i].geometry.triangles = (VkAccelerationStructureGeometryTrianglesDataKHR){
                VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_GEOMETRY_TRIANGLES_DATA_KHR, NULL, (VkFormat)g[i].vertex_format,
                { .deviceAddress = g[i].vertices }, g[i].stride, g[i].max_vertex, (VkIndexType)g[i].index_type,
                { .deviceAddress = g[i].indices }, { .deviceAddress = 0 } };
        out[i].flags = g[i].opaque ? VK_GEOMETRY_OPAQUE_BIT_KHR : 0;
        counts[i] = g[i].count;
    }
    return n;
}

int nvmtl_vk_accel_sizes(const nvmtl_geom *g, uint32_t n, int instance, uint32_t instance_count, size_t *as_size, size_t *scratch_size)
{
    if (nvmtl_vk_init() || !g_rt) return -1;
    if (n > NVMTL_MAX_GEOMS) { nvlog("vk: %u geometries in one acceleration structure — more than %d carried", n, NVMTL_MAX_GEOMS); return -1; }
    static VkAccelerationStructureGeometryKHR geoms[NVMTL_MAX_GEOMS]; static uint32_t counts[NVMTL_MAX_GEOMS];
    uint32_t ng = nvmtl_fill_geometries(g, n, 0, instance_count, instance, geoms, counts);
    VkAccelerationStructureBuildGeometryInfoKHR bi = { VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_BUILD_GEOMETRY_INFO_KHR, NULL,
        instance ? VK_ACCELERATION_STRUCTURE_TYPE_TOP_LEVEL_KHR : VK_ACCELERATION_STRUCTURE_TYPE_BOTTOM_LEVEL_KHR,
        VK_BUILD_ACCELERATION_STRUCTURE_PREFER_FAST_TRACE_BIT_KHR, VK_BUILD_ACCELERATION_STRUCTURE_MODE_BUILD_KHR,
        VK_NULL_HANDLE, VK_NULL_HANDLE, ng, geoms, NULL, { .deviceAddress = 0 } };
    VkAccelerationStructureBuildSizesInfoKHR sz = { VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_BUILD_SIZES_INFO_KHR };
    pvkGetAccelerationStructureBuildSizesKHR(g_dev, VK_ACCELERATION_STRUCTURE_BUILD_TYPE_DEVICE_KHR, &bi, counts, &sz);
    *as_size = sz.accelerationStructureSize; *scratch_size = sz.buildScratchSize;
    return 0;
}

int nvmtl_vk_accel_create(nvk_buffer *backing, size_t size, int instance, nvk_accel *out)
{
    if (nvmtl_vk_init() || !g_rt) return -1;
    memset(out, 0, sizeof *out);
    VkAccelerationStructureCreateInfoKHR ci = { VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_CREATE_INFO_KHR, NULL, 0, (VkBuffer)backing->buf, 0, size,
        instance ? VK_ACCELERATION_STRUCTURE_TYPE_TOP_LEVEL_KHR : VK_ACCELERATION_STRUCTURE_TYPE_BOTTOM_LEVEL_KHR, 0 };
    VkAccelerationStructureKHR as;
    VKCK(pvkCreateAccelerationStructureKHR(g_dev, &ci, NULL, &as), "vkCreateAccelerationStructureKHR");
    VkAccelerationStructureDeviceAddressInfoKHR ai = { VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_DEVICE_ADDRESS_INFO_KHR, NULL, as };
    out->as = as; out->addr = pvkGetAccelerationStructureDeviceAddressKHR(g_dev, &ai); out->size = size; out->instance = instance;
    return 0;
}

void nvmtl_vk_accel_destroy(nvk_accel *a)
{
    if (a->as && pvkDestroyAccelerationStructureKHR) pvkDestroyAccelerationStructureKHR(g_dev, (VkAccelerationStructureKHR)a->as, NULL);
    a->as = NULL;
}

int nvmtl_vk_cmd_build_accel(nvk_cmdbuf *c, nvk_accel *dst, const nvmtl_geom *g, uint32_t n, uint64_t instances_addr, uint32_t instance_count, uint64_t scratch_addr)
{
    if (!g_rt || !dst->as) return -1;
    if (n > NVMTL_MAX_GEOMS) return -1;
    static VkAccelerationStructureGeometryKHR geoms[NVMTL_MAX_GEOMS]; static uint32_t counts[NVMTL_MAX_GEOMS];
    static VkAccelerationStructureBuildRangeInfoKHR ranges[NVMTL_MAX_GEOMS];
    uint32_t ng = nvmtl_fill_geometries(g, n, instances_addr, instance_count, dst->instance, geoms, counts);
    for (uint32_t i = 0; i < ng; i++) ranges[i] = (VkAccelerationStructureBuildRangeInfoKHR){ counts[i], 0, 0, 0 };
    VkAccelerationStructureBuildGeometryInfoKHR bi = { VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_BUILD_GEOMETRY_INFO_KHR, NULL,
        dst->instance ? VK_ACCELERATION_STRUCTURE_TYPE_TOP_LEVEL_KHR : VK_ACCELERATION_STRUCTURE_TYPE_BOTTOM_LEVEL_KHR,
        VK_BUILD_ACCELERATION_STRUCTURE_PREFER_FAST_TRACE_BIT_KHR, VK_BUILD_ACCELERATION_STRUCTURE_MODE_BUILD_KHR,
        VK_NULL_HANDLE, (VkAccelerationStructureKHR)dst->as, ng, geoms, NULL, { .deviceAddress = scratch_addr } };
    const VkAccelerationStructureBuildRangeInfoKHR *rp = ranges;
    pvkCmdBuildAccelerationStructuresKHR((VkCommandBuffer)c->cb, 1, &bi, &rp);
    nvmtl_vk_cmd_barrier(c);
    return 0;
}

int nvmtl_vk_cmd_copy_accel(nvk_cmdbuf *c, nvk_accel *src, nvk_accel *dst)
{
    if (!g_rt || !src->as || !dst->as || !pvkCmdCopyAccelerationStructureKHR) return -1;
    VkCopyAccelerationStructureInfoKHR ci = { VK_STRUCTURE_TYPE_COPY_ACCELERATION_STRUCTURE_INFO_KHR, NULL,
        (VkAccelerationStructureKHR)src->as, (VkAccelerationStructureKHR)dst->as, VK_COPY_ACCELERATION_STRUCTURE_MODE_CLONE_KHR };
    pvkCmdCopyAccelerationStructureKHR((VkCommandBuffer)c->cb, &ci);
    nvmtl_vk_cmd_barrier(c);
    return 0;
}

int nvmtl_vk_convert_instances(const void *mtl, uint32_t stride, uint32_t count, const uint64_t *as_addrs, uint32_t n_as, void *out,
                               uint32_t mtl_type, uint32_t *uid_out, const uint32_t *as_ift)
{
    for (uint32_t i = 0; i < count; i++) {
        const uint8_t *src = (const uint8_t *)mtl + (size_t)i * stride;
        const float *m = (const float *)src; const uint32_t *w = (const uint32_t *)(src + 48);
        VkAccelerationStructureInstanceKHR *d = (VkAccelerationStructureInstanceKHR *)out + i;
        memset(d, 0, sizeof *d);
        for (int r = 0; r < 3; r++) for (int col = 0; col < 4; col++) d->transform.matrix[r][col] = m[col * 3 + r];
        uint32_t options = w[0], mask = w[1], ift = w[2], as_index = w[3];
        uint32_t user = mtl_type == 1 ? w[4] : mtl_type == 3 ? w[3] : 0;
        if (uid_out) uid_out[i] = user;
        d->instanceCustomIndex = user & 0xFFFFFF;
        d->mask = mask & 0xFF;
        const uint32_t add = (mtl_type != 3 && as_ift && as_index < n_as) ? as_ift[as_index] : 0;
        uint64_t slot = (uint64_t)ift + (add & 0x7FFFFFu);
        if (slot > 0x7FFFFFu) { static unsigned said; if (said++ < 4)
            nvlog("vk: instance %u intersection function table slot %llu is past 0x7FFFFF - the table reads slot %u", i, (unsigned long long)slot, ift & 0x7FFFFFu);
            slot = ift & 0x7FFFFFu; }
        d->instanceShaderBindingTableRecordOffset = (uint32_t)slot | (add & 0x800000u);
        d->flags = options & 0xF;
        if (mtl_type == 3) {
            uint64_t ref; memcpy(&ref, src + 64, 8);
            d->accelerationStructureReference = ref;
            if (!ref) nvlog("vk: indirect instance %u names a nil structure - it is inactive", i);
        } else if (as_index < n_as) d->accelerationStructureReference = as_addrs[as_index];
        else { d->accelerationStructureReference = 0; nvlog("vk: instance %u names structure %u of %u — dropped", i, as_index, n_as); }
    }
    return 0;
}

int nvmtl_vk_image_write_region(nvk_queue *q, nvk_image *img, const void *src, size_t row_bytes,
                                uint32_t x, uint32_t y, uint32_t w, uint32_t h)
{ return nvmtl_vk_image_write_region_level(q, img, src, row_bytes, x, y, w, h, 0); }
int nvmtl_vk_image_read_region(nvk_queue *q, nvk_image *img, void *dst, size_t row_bytes,
                               uint32_t x, uint32_t y, uint32_t w, uint32_t h)
{ return nvmtl_vk_image_read_region_level(q, img, dst, row_bytes, x, y, w, h, 0); }

int nvmtl_vk_image_gen_mipmaps(nvk_queue *q, nvk_image *img)
{
    nvk_cmdbuf c; if (nvmtl_vk_cmd_begin(q, &c)) return -1;
    if (nvmtl_vk_cmd_image_gen_mipmaps(&c, img)) { nvmtl_vk_cmd_abandon(&c); return -1; }
    return nvmtl_vk_submit_wait(&c);
}

int nvmtl_vk_image_view_create(nvk_image *img, int bgra, uint32_t baseLevel, uint32_t levelCount, void **out_view)
{
    return nvmtl_vk_image_view_create_ex(img, bgra ? VK_FORMAT_B8G8R8A8_UNORM : VK_FORMAT_R8G8B8A8_UNORM, 0, baseLevel, levelCount, out_view);
}
/* #691: a 2DMultisampleArray (8) is a 2D-array view, as at image creation; a 2D view cannot carry its layers. */
static VkImageViewType nvmtl_vk_view_type_of(const nvk_image *img) {
    switch (img->mtl_type) { case 0: return VK_IMAGE_VIEW_TYPE_1D; case 1: return VK_IMAGE_VIEW_TYPE_1D_ARRAY; case 3: case 8: return VK_IMAGE_VIEW_TYPE_2D_ARRAY;
        case 5: return VK_IMAGE_VIEW_TYPE_CUBE; case 6: return VK_IMAGE_VIEW_TYPE_CUBE_ARRAY; case 7: return VK_IMAGE_VIEW_TYPE_3D; default: return VK_IMAGE_VIEW_TYPE_2D; }
}
int nvmtl_vk_image_view_create_ex(nvk_image *img, uint32_t vkfmt, int a8, uint32_t baseLevel, uint32_t levelCount, void **out_view)
{
    if (nvmtl_vk_init()) return -1;
    if (!levelCount) levelCount = (img->mips ? img->mips : 1) - baseLevel;
    if (baseLevel + levelCount > (img->mips ? img->mips : 1)) {
        nvlog("image_view_create: levels [%u,%u) is outside the %u level(s) this texture has", baseLevel, baseLevel + levelCount, img->mips);
        return -1;
    }
    VkFormat fmt = (VkFormat)vkfmt;
    VkComponentMapping swz = a8 ? (VkComponentMapping){ VK_COMPONENT_SWIZZLE_ZERO, VK_COMPONENT_SWIZZLE_ZERO, VK_COMPONENT_SWIZZLE_ZERO, VK_COMPONENT_SWIZZLE_R }
                                : (VkComponentMapping){ 0, 0, 0, 0 };
    VkImageViewCreateInfo vci = { VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO, NULL, 0, (VkImage)img->img,
        nvmtl_vk_view_type_of(img), fmt, swz, { VK_IMAGE_ASPECT_COLOR_BIT, baseLevel, levelCount, 0, nvmtl_vk_view_layers_of(img) } };
    VkImageViewUsageCreateInfo uci;
    int vg = nvmtl_vk_view_guard(img, vkfmt, a8, vci.viewType, vci.subresourceRange.levelCount, &uci, "image_view_create");
    if (vg < 0) return -1;
    if (vg > 0) vci.pNext = &uci;
    VkImageView v = VK_NULL_HANDLE;
    VKCK(pvkCreateImageView(g_dev, &vci, NULL, &v), "vkCreateImageView(view)");
    *out_view = v;
    return 0;
}
int nvmtl_vk_image_view_create_aspect(nvk_image *img, uint32_t vkfmt, uint32_t aspect, uint32_t baseLevel, uint32_t levelCount, void **out_view)
{
    if (nvmtl_vk_init()) return -1;
    if (!levelCount) levelCount = (img->mips ? img->mips : 1) - baseLevel;
    if (baseLevel + levelCount > (img->mips ? img->mips : 1)) { nvlog("image_view_create(aspect): levels [%u,%u) is outside the %u level(s)", baseLevel, baseLevel + levelCount, img->mips); return -1; }
    if (img->fmt != vkfmt) { nvlog("image_view_create(aspect): view format %u is not the image's format %u", vkfmt, img->fmt); return -1; }
    VkImageViewCreateInfo vci = { VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO, NULL, 0, (VkImage)img->img,
        nvmtl_vk_view_type_of(img), (VkFormat)vkfmt, { 0 }, { (VkImageAspectFlags)aspect, baseLevel, levelCount, 0, nvmtl_vk_view_layers_of(img) } };
    VkImageView v = VK_NULL_HANDLE;
    VKCK(pvkCreateImageView(g_dev, &vci, NULL, &v), "vkCreateImageView(aspect view)");
    *out_view = v;
    return 0;
}
void nvmtl_vk_image_view_destroy(void *view) { if (view) pvkDestroyImageView(g_dev, (VkImageView)view, NULL); }
int nvmtl_vk_texel_on(void) { return g_mutable && pvkCreateBufferView != NULL; }
int nvmtl_vk_texel_view_create(nvk_buffer *b, size_t offset, size_t range, uint32_t vkfmt, int storage, void **alias, void **view, int *storage_ok)
{
    *alias = *view = NULL; if (storage_ok) *storage_ok = 0;
    if (!nvmtl_vk_texel_on()) { nvlog("texel buffer: not carried on this device (mutable descriptors %d, vkCreateBufferView %s)", g_mutable, pvkCreateBufferView ? "yes" : "NO"); return -1; }
    if (!b || !b->buf || !b->mem) { nvlog("texel buffer: the buffer has no memory of its own (pooled/imported) — not carried"); return -1; }
    if (!range || offset + range > b->size) { nvlog("texel buffer: [%zu,+%zu) is outside the %zu-byte buffer", offset, range, b->size); return -1; }
    static PFN_vkGetPhysicalDeviceFormatProperties gfp; if (!gfp) gfp = (PFN_vkGetPhysicalDeviceFormatProperties)pvkGetInstanceProcAddr(g_inst, "vkGetPhysicalDeviceFormatProperties");
    VkFormatProperties fp = { 0 }; if (gfp) gfp(g_pdev, (VkFormat)vkfmt, &fp);
    if (!(fp.bufferFeatures & VK_FORMAT_FEATURE_UNIFORM_TEXEL_BUFFER_BIT)) { nvlog("texel buffer: VkFormat %u is not a uniform texel format on this device", vkfmt); return -1; }
    const int st = storage && (fp.bufferFeatures & VK_FORMAT_FEATURE_STORAGE_TEXEL_BUFFER_BIT);
    if (storage && !st) { static int said; if (said++ < 4) nvlog("texel buffer: VkFormat %u is not a STORAGE texel format — the texture reads, its writes are refused", vkfmt); }
    VkBufferCreateInfo bci = { VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO, NULL, 0, range,
        VK_BUFFER_USAGE_UNIFORM_TEXEL_BUFFER_BIT | (st ? VK_BUFFER_USAGE_STORAGE_TEXEL_BUFFER_BIT : 0), VK_SHARING_MODE_EXCLUSIVE, 0, NULL };
    VkBuffer ab = VK_NULL_HANDLE;
    VKCK(pvkCreateBuffer(g_dev, &bci, NULL, &ab), "vkCreateBuffer(texel alias)");
    VkMemoryRequirements mr; pvkGetBufferMemoryRequirements(g_dev, ab, &mr);
    const VkDeviceSize at = (VkDeviceSize)b->moff + offset;
    if (mr.alignment && at % mr.alignment) {
        nvlog("texel buffer: offset %llu is not a multiple of the texel alignment %llu — refused", (unsigned long long)at, (unsigned long long)mr.alignment);
        pvkDestroyBuffer(g_dev, ab, NULL); return -1; }
    VkResult r = pvkBindBufferMemory(g_dev, ab, (VkDeviceMemory)b->mem, at);
    if (r != VK_SUCCESS) { nvlog("texel buffer: vkBindBufferMemory(alias) -> %d", r); pvkDestroyBuffer(g_dev, ab, NULL); return -1; }
    VkBufferViewCreateInfo vci = { VK_STRUCTURE_TYPE_BUFFER_VIEW_CREATE_INFO, NULL, 0, ab, (VkFormat)vkfmt, 0, range };
    VkBufferView v = VK_NULL_HANDLE;
    r = pvkCreateBufferView(g_dev, &vci, NULL, &v);
    if (r != VK_SUCCESS) { nvlog("texel buffer: vkCreateBufferView -> %d", r); pvkDestroyBuffer(g_dev, ab, NULL); return -1; }
    *alias = ab; *view = v; if (storage_ok) *storage_ok = st;
    return 0;
}
void nvmtl_vk_texel_view_destroy(void *alias, void *view)
{
    if (view && pvkDestroyBufferView) pvkDestroyBufferView(g_dev, (VkBufferView)view, NULL);
    if (alias) pvkDestroyBuffer(g_dev, (VkBuffer)alias, NULL);
}
int nvmtl_vk_bind_texel_view(nvk_cmdbuf *c, uint32_t set, uint32_t index, void *view, int storage)
{
    if (index >= NVMTL_NTEX) { nvlog("bind texel view: index %u is outside [0,%d)", index, NVMTL_NTEX); return -1; }
    int rc = nvmtl_bind_slot(c, set, NVMTL_NBUF + index, NVMTL_SLOT_TEXBUF, view, 0);
    if (index < NVMTL_NSTEX) nvmtl_bind_slot(c, set, NVMTL_STEX_BASE + index, storage && view ? NVMTL_SLOT_TEXBUF : NVMTL_SLOT_NONE, storage ? view : NULL, 0);
    return rc;
}
static void nvmtl_spirv_texel_mask(const void *p, size_t n, uint64_t out[4])
{
    memset(out, 0, 4 * sizeof *out);
    const uint32_t *w = (const uint32_t *)p; size_t nw = n / 4;
    if (!p || nw < 5 || w[0] != 0x07230203u || !w[3] || w[3] > (1u << 22)) return;
    const uint32_t bound = w[3];
    uint8_t *kind = (uint8_t *)calloc(bound, 1);
    if (!kind) return;
    for (int pass = 0; pass < 2; pass++)
        for (size_t i = 5; i < nw; ) {
            uint32_t wc = w[i] >> 16, op = w[i] & 0xffffu;
            if (!wc || i + wc > nw) break;
            if (pass == 0 && op == 25 && wc >= 4 && w[i + 1] < bound && w[i + 3] == 5) kind[w[i + 1]] = 1;
            if (pass == 0 && op == 32 && wc == 4 && w[i + 1] < bound && w[i + 3] < bound && kind[w[i + 3]] == 1) kind[w[i + 1]] = 2;
            if (pass == 0 && op == 59 && wc >= 4 && w[i + 2] < bound && w[i + 1] < bound && kind[w[i + 1]] == 2) kind[w[i + 2]] = 3;
            if (pass == 1 && op == 71 && wc == 4 && w[i + 2] == 33 && w[i + 1] < bound && kind[w[i + 1]] == 3) {
                uint32_t b = w[i + 3];
                if (b >= NVMTL_NBUF && b < NVMTL_NBUF + NVMTL_NTEX) { uint32_t k = b - NVMTL_NBUF; out[k >> 6] |= 1ull << (k & 63); }
                else if (b >= NVMTL_STEX_BINDING_NUMBER && b < NVMTL_STEX_BINDING_NUMBER + NVMTL_NSTEX) { uint32_t k = b - NVMTL_STEX_BINDING_NUMBER; out[2 + (k >> 6)] |= 1ull << (k & 63); }
            }
            i += wc;
        }
    free(kind);
}

static int nvmtl_bind_texture_layout(nvk_cmdbuf *c, uint32_t set, uint32_t index, void *view, int feedback)
{
    if (index >= NVMTL_NTEX) return -1;
    // #711: a nil bind marks the slot in the fragment null mask the shader's is_null_texture query reads; a real bind
    // clears it. The slot is also bound as NONE below, so the draw samples the dummy rather than a stale texture.
    if (set == NVMTL_SET_FRAGMENT)
        c->null_tex = nvmtl_null_mask_bind(c->null_tex, index, view != NULL);
    const uint32_t binding = NVMTL_NBUF + index;
    const nvmtl_slot *was = (c->table && set < 2) ? &((nvmtl_bindtable *)c->table)->s[set][binding] : NULL;
    const int same = was && was->kind == NVMTL_SLOT_TEX && was->h == view && was->off == (size_t)feedback;
    if (same) return 0;
    uint32_t slot = nvmtl_bl_slot(view, feedback);
    if (view && !slot && g_heapSet && (g_opt & NVMTL_OPT_HEAP_TEX)) {   /* #405 B2: a heap reader would sample the dummy */
        c->heap_miss++; nvmtl_vk_op_note(NVMTL_OC_HEAP_MISS);
    }
    if (feedback && g_heapSet && !slot) return -1;
    int result = nvmtl_bind_slot(c, set, binding, view ? NVMTL_SLOT_TEX : NVMTL_SLOT_NONE, view, feedback);
    if (!result) { nvmtl_bindtable *t = (nvmtl_bindtable *)c->table;
                   if (t->s[set][binding].size != slot) { t->addr_dirty[set] = 1; t->igen[set]++; }   /* the heap slot is in the address table */
                   t->s[set][binding].size = slot; }
    return result;
}
int nvmtl_vk_bind_texture_view(nvk_cmdbuf *c, uint32_t set, uint32_t index, void *view)
{ return nvmtl_bind_texture_layout(c, set, index, view, 0); }

int nvmtl_vk_bind_fragment_texture(nvk_cmdbuf *c, uint32_t index, void *view,
                                   const nvk_image *image, const nvk_pass *pass)
{
    int feedback = 0;
    if (image)
        for (uint32_t i = 0; i < NVMTL_NCOL; i++)
            if (pass->col[i] == image && nvmtl_feedback_bind(g_coverage_feedback, (VkFormat)pass->colfmt[i], image->samples, image->usage)) { feedback = 1; break; }
    return nvmtl_bind_texture_layout(c, NVMTL_SET_FRAGMENT, index, view, feedback);
}
int nvmtl_vk_bind_storage_view(nvk_cmdbuf *c, uint32_t set, uint32_t index, void *view)
{
    if (index >= NVMTL_NSTEX) return -1;
    return nvmtl_bind_slot(c, set, NVMTL_STEX_BASE + index, view ? NVMTL_SLOT_TEX : NVMTL_SLOT_NONE, view, 0);
}

int nvmtl_vk_have_polygon_mode(void) { return g_dyn3; }
/* #971 */
int nvmtl_vk_have_provoking_last(void) { return g_provoke; }
int nvmtl_vk_gl_native(void) { return g_gl_native; }
int nvmtl_vk_cmd_set_provoking(nvk_cmdbuf *c, int last)
{
    if (!g_provoke) return last ? -1 : 0;
    if (!nvmtl_dyn_provoking(&c->dyn, last)) return 0;
    pvkCmdSetProvokingVertexModeEXT(c->cb, last ? VK_PROVOKING_VERTEX_MODE_LAST_VERTEX_EXT : VK_PROVOKING_VERTEX_MODE_FIRST_VERTEX_EXT);
    nvmtl_vk_op_note(last ? NVMTL_OC_PROVOKE_LAST : NVMTL_OC_PROVOKE_FIRST);
    return 0;
}
int nvmtl_vk_cmd_set_polygon_mode(nvk_cmdbuf *c, int line)
{
    if (!g_dyn3 || !pvkCmdSetPolygonModeEXT) return -1;
    pvkCmdSetPolygonModeEXT(c->cb, line ? VK_POLYGON_MODE_LINE : VK_POLYGON_MODE_FILL);
    return 0;
}

#include "nvmtl_visibility_sum_spv.h"
static pthread_mutex_t g_visibility_sum_lock = PTHREAD_MUTEX_INITIALIZER;
static VkPipeline g_visibility_sum_pipeline;
static VkPipelineLayout g_visibility_sum_layout;

static int nvmtl_visibility_sum_init(void)
{
    int rc = -1;
    pthread_mutex_lock(&g_visibility_sum_lock);
    if (g_visibility_sum_pipeline) { rc = 0; goto done; }
    VkShaderModule mod = VK_NULL_HANDLE;
    VkShaderModuleCreateInfo sm = { VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO, NULL, 0,
                                   sizeof nvmtl_visibility_sum_spv, nvmtl_visibility_sum_spv };
    if (pvkCreateShaderModule(g_dev, &sm, NULL, &mod) != VK_SUCCESS) goto done;
    VkPushConstantRange push = { VK_SHADER_STAGE_COMPUTE_BIT, 0, 24 };
    VkPipelineLayoutCreateInfo li = { VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO, NULL, 0, 0, NULL, 1, &push };
    VkPipelineLayout layout = VK_NULL_HANDLE;
    if (pvkCreatePipelineLayout(g_dev, &li, NULL, &layout) == VK_SUCCESS) {
        VkPipelineShaderStageCreateInfo stage = { VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO, NULL, 0,
                                                 VK_SHADER_STAGE_COMPUTE_BIT, mod, "main", NULL };
        VkComputePipelineCreateInfo pi = { VK_STRUCTURE_TYPE_COMPUTE_PIPELINE_CREATE_INFO, NULL, 0,
                                          stage, layout, VK_NULL_HANDLE, -1 };
        VkPipeline pipeline = VK_NULL_HANDLE;
        if (pvkCreateComputePipelines(g_dev, VK_NULL_HANDLE, 1, &pi, NULL, &pipeline) == VK_SUCCESS) {
            g_visibility_sum_layout = layout; g_visibility_sum_pipeline = pipeline; rc = 0;
        } else {
            if (pipeline) pvkDestroyPipeline(g_dev, pipeline, NULL);
            pvkDestroyPipelineLayout(g_dev, layout, NULL);
        }
    }
    pvkDestroyShaderModule(g_dev, mod, NULL);
done:
    pthread_mutex_unlock(&g_visibility_sum_lock);
    return rc;
}

int nvmtl_vk_cmd_sum_occlusion(nvk_cmdbuf *c, nvk_buffer *src, size_t first, uint32_t count, nvk_buffer *dst, size_t offset)
{
    if (!c || c->in_rp || !src || !dst || !count || first > src->size / 8 ||
        count > src->size / 8 - first || (offset & 7) || offset > dst->size || dst->size - offset < 8 ||
        nvmtl_visibility_sum_init()) return -1;
    struct { uint64_t src, dst; uint32_t count, pad; } args = {
        nvmtl_vk_buffer_address(src) + first * 8,
        nvmtl_vk_buffer_address(dst) + offset, count, 0
    };
    if (!args.src || !args.dst) return -1;
    nvmtl_vk_cmd_barrier(c);
    pvkCmdBindPipeline(c->cb, VK_PIPELINE_BIND_POINT_COMPUTE, g_visibility_sum_pipeline);
    nvmtl_crumb_bound(c, NULL, g_visibility_sum_pipeline, BSXE_TDR_CRUMB_KIND_COMPUTE, NULL, "bigsurf-visibility-sum");
    pvkCmdPushConstants(c->cb, g_visibility_sum_layout, VK_SHADER_STAGE_COMPUTE_BIT, 0, sizeof args, &args);
    pvkCmdDispatch(c->cb, 1, 1, 1);
    nvmtl_vk_cmd_barrier(c);
    return 0;
}

enum { NVMTL_OCCLUSION_PAGE = 128 };
typedef struct nvmtl_occlusion_page {
    struct nvmtl_occlusion_page *next;
    VkQueryPool pool;
    uint32_t base;
} nvmtl_occlusion_page;

static nvmtl_occlusion_page *nvmtl_occlusion_find(nvk_cmdbuf *c, uint32_t query)
{
    for (nvmtl_occlusion_page *p = c->occlusion_pages; p; p = p->next)
        if (query >= p->base && query - p->base < NVMTL_OCCLUSION_PAGE) return p;
    return NULL;
}

int nvmtl_vk_cmd_alloc_occlusion(nvk_cmdbuf *c, uint32_t *query)
{
    if (!c || !c->cb || !query || !g_host_query_reset || !g_occlusion_precise ||
        !pvkResetQueryPool || c->occlusion_count == UINT32_MAX) {
        nvlog("visibility: precise host-reset queries unavailable"); return -1;
    }
    const uint32_t idx = c->occlusion_count;
    nvmtl_occlusion_page *p = nvmtl_occlusion_find(c, idx);
    if (!p) {
        p = calloc(1, sizeof *p);
        if (!p) return -1;
        VkQueryPoolCreateInfo qi = { VK_STRUCTURE_TYPE_QUERY_POOL_CREATE_INFO, NULL, 0,
                                    VK_QUERY_TYPE_OCCLUSION, NVMTL_OCCLUSION_PAGE, 0 };
        if (pvkCreateQueryPool(g_dev, &qi, NULL, &p->pool) != VK_SUCCESS) { free(p); return -1; }
        pvkResetQueryPool(g_dev, p->pool, 0, NVMTL_OCCLUSION_PAGE);
        p->base = idx; p->next = c->occlusion_pages; c->occlusion_pages = p;
    }
    *query = idx; c->occlusion_count++;
    return 0;
}

void nvmtl_vk_cmd_retire_occlusion(nvk_cmdbuf *c)
{
    nvmtl_occlusion_page *p = c->occlusion_pages;
    while (p) {
        nvmtl_occlusion_page *next = p->next;
        pvkDestroyQueryPool(g_dev, p->pool, NULL); free(p); p = next;
    }
    c->occlusion_pages = NULL; c->occlusion_count = 0;
}

int nvmtl_vk_cmd_begin_occlusion(nvk_cmdbuf *c, uint32_t idx)
{
    nvmtl_occlusion_page *p = nvmtl_occlusion_find(c, idx);
    if (!p || !c->in_rp) return -1;
    pvkCmdBeginQuery(c->cb, p->pool, idx - p->base, VK_QUERY_CONTROL_PRECISE_BIT);
    return 0;
}

void nvmtl_vk_cmd_end_occlusion(nvk_cmdbuf *c, uint32_t idx)
{
    nvmtl_occlusion_page *p = nvmtl_occlusion_find(c, idx);
    if (p && c->in_rp) pvkCmdEndQuery(c->cb, p->pool, idx - p->base);
}

int nvmtl_vk_cmd_copy_occlusion(nvk_cmdbuf *c, uint32_t first, uint32_t count, nvk_buffer *dst, size_t off)
{
    nvmtl_occlusion_page *p = nvmtl_occlusion_find(c, first);
    if (!p || !count || c->in_rp || first - p->base + count > NVMTL_OCCLUSION_PAGE ||
        !dst || !dst->buf || off > dst->size || (size_t)count * 8 > dst->size - off) return -1;
    pvkCmdCopyQueryPoolResults(c->cb, p->pool, first - p->base, count, (VkBuffer)dst->buf, off, 8,
                              VK_QUERY_RESULT_64_BIT | VK_QUERY_RESULT_WAIT_BIT);
    return 0;
}

int nvmtl_vk_cmd_set_depth_clip(nvk_cmdbuf *c, int clip)
{
    if (!g_clip || !pvkCmdSetDepthClipEnableEXT) return -1;
    pvkCmdSetDepthClipEnableEXT(c->cb, clip ? VK_TRUE : VK_FALSE);
    return 0;
}

#define NVMTL_COUNTER_PAGE 64u
typedef struct nvmtl_counter_state { uint32_t count; nvk_buffer values; } nvmtl_counter_state;
typedef struct nvmtl_counter_page { struct nvmtl_counter_page *next; VkQueryPool pool; uint32_t used; } nvmtl_counter_page;
typedef struct { nvmtl_counter_state *state; VkQueryPool pool; uint32_t query, index; } nvmtl_counter_write;
typedef struct {
    nvk_cmdbuf reset;
    nvmtl_counter_page *pages;
    nvmtl_counter_write *pending;
    size_t count, capacity;
    unsigned reset_ended;
} nvmtl_counter_recording;

static int nvmtl_counter_fail(nvk_cmdbuf *c) { if (c) c->counter_error = 1; return -1; }
static void nvmtl_counter_memory_barrier(nvk_cmdbuf *c)
{
    VkMemoryBarrier mb = { VK_STRUCTURE_TYPE_MEMORY_BARRIER, NULL,
        VK_ACCESS_TRANSFER_WRITE_BIT | VK_ACCESS_HOST_WRITE_BIT,
        VK_ACCESS_TRANSFER_READ_BIT | VK_ACCESS_TRANSFER_WRITE_BIT | VK_ACCESS_HOST_READ_BIT };
    pvkCmdPipelineBarrier(c->cb, VK_PIPELINE_STAGE_TRANSFER_BIT | VK_PIPELINE_STAGE_HOST_BIT,
        VK_PIPELINE_STAGE_TRANSFER_BIT | VK_PIPELINE_STAGE_HOST_BIT, 0, 1, &mb, 0, NULL, 0, NULL);
}
static int nvmtl_counter_flush(nvk_cmdbuf *c)
{
    if (!c || c->counter_error) return -1;
    nvmtl_counter_recording *r = c->counter_recording;
    if (!r || !r->count) return 0;
    if (c->in_rp) return nvmtl_counter_fail(c);
    for (size_t i = 0; i < r->count; ++i) {
        nvmtl_counter_write *w = &r->pending[i];
        nvmtl_counter_memory_barrier(c);
        pvkCmdCopyQueryPoolResults(c->cb, w->pool, w->query, 1,
            (VkBuffer)w->state->values.buf, (VkDeviceSize)w->index * 8, 8,
            VK_QUERY_RESULT_64_BIT | VK_QUERY_RESULT_WAIT_BIT);
    }
    r->count = 0;
    nvmtl_counter_memory_barrier(c);
    return 0;
}
static int nvmtl_counter_reset_finish(nvk_cmdbuf *c, VkCommandBuffer *reset)
{
    *reset = VK_NULL_HANDLE;
    nvmtl_counter_recording *r = c->counter_recording;
    if (!r) return 0;
    if (r->reset_ended || !r->reset.cb || r->reset.in_rp) return nvmtl_counter_fail(c);
    if (pvkEndCommandBuffer(r->reset.cb) != VK_SUCCESS) return nvmtl_counter_fail(c);
    r->reset_ended = 1; *reset = (VkCommandBuffer)r->reset.cb;
    return 0;
}
static void nvmtl_counter_retire(nvk_cmdbuf *c)
{
    nvmtl_counter_recording *r = c->counter_recording;
    if (!r) return;
    r->reset.wseq = c->wseq;
    nvmtl_cmd_retire(&r->reset);
    for (nvmtl_counter_page *p = r->pages; p;) {
        nvmtl_counter_page *next = p->next;
        pvkDestroyQueryPool(g_dev, p->pool, NULL); free(p); p = next;
    }
    free(r->pending); free(r); c->counter_recording = NULL;
}
void *nvmtl_vk_ts_pool_create(uint32_t count)
{
    if (!count || (size_t)count > SIZE_MAX / 8 || nvmtl_vk_init() || !g_timestamp_bits || !pvkCreateQueryPool || !pvkCmdWriteTimestamp || !pvkCmdResetQueryPool || !pvkCmdCopyQueryPoolResults) return NULL;
    nvmtl_counter_state *s = calloc(1, sizeof *s);
    if (!s) return NULL;
    s->count = count;
    if (nvmtl_vk_buffer_create((size_t)count * 8, 1, &s->values) || !s->values.map) {
        nvmtl_vk_buffer_destroy(&s->values); free(s); return NULL;
    }
    memset(s->values.map, 0, (size_t)count * 8);
    return s;
}
void nvmtl_vk_ts_pool_destroy(void *pool)
{
    nvmtl_counter_state *s = pool;
    if (!s) return;
    if (g_dev && g_state == 1) nvmtl_vk_buffer_destroy(&s->values);
    free(s);
}
int nvmtl_vk_cmd_ts_write(nvk_cmdbuf *c, void *pool, uint32_t idx, int barrier)
{
    nvmtl_counter_state *s = pool;
    if (!c || !c->cb || !s || idx >= s->count || c->counter_error) return nvmtl_counter_fail(c);
    nvmtl_counter_recording *r = c->counter_recording;
    if (!r) {
        r = calloc(1, sizeof *r);
        if (!r) return nvmtl_counter_fail(c);
        c->counter_recording = r;
        if (nvmtl_vk_cmd_begin(NULL, &r->reset)) return nvmtl_counter_fail(c);
    }
    if (r->reset_ended) return nvmtl_counter_fail(c);
    if (r->count == r->capacity) {
        size_t cap = r->capacity ? r->capacity * 2 : 16;
        if (cap < r->capacity || cap > SIZE_MAX / sizeof *r->pending) return nvmtl_counter_fail(c);
        void *q = realloc(r->pending, cap * sizeof *r->pending);
        if (!q) return nvmtl_counter_fail(c);
        r->pending = q; r->capacity = cap;
    }
    nvmtl_counter_page *p = r->pages;
    if (!p || p->used == NVMTL_COUNTER_PAGE) {
        p = calloc(1, sizeof *p);
        if (!p) return nvmtl_counter_fail(c);
        VkQueryPoolCreateInfo qi = { VK_STRUCTURE_TYPE_QUERY_POOL_CREATE_INFO, NULL, 0,
            VK_QUERY_TYPE_TIMESTAMP, NVMTL_COUNTER_PAGE, 0 };
        if (pvkCreateQueryPool(g_dev, &qi, NULL, &p->pool) != VK_SUCCESS) { free(p); return nvmtl_counter_fail(c); }
        p->next = r->pages; r->pages = p;
        pvkCmdResetQueryPool(r->reset.cb, p->pool, 0, NVMTL_COUNTER_PAGE);
    }
    uint32_t query = p->used++;
    pvkCmdWriteTimestamp(c->cb, barrier ? VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT : VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT,
        p->pool, query);
    r->pending[r->count++] = (nvmtl_counter_write){s, p->pool, query, idx};
    return c->in_rp ? 0 : nvmtl_counter_flush(c);
}
int nvmtl_vk_cmd_ts_resolve(nvk_cmdbuf *c, void *pool, uint32_t first, uint32_t count, nvk_buffer *dst, size_t off)
{
    nvmtl_counter_state *s = pool;
    if (!c || !c->cb || !s || !count || first > s->count || count > s->count-first ||
        !dst || !dst->buf || (off & 7) || off > dst->size || (size_t)count*8 > dst->size-off || c->in_rp)
        return nvmtl_counter_fail(c);
    if (nvmtl_counter_flush(c)) return -1;
    nvmtl_counter_memory_barrier(c);
    if (nvmtl_vk_cmd_copy_buffer(c, &s->values, (size_t)first*8, dst, off, (size_t)count*8)) return nvmtl_counter_fail(c);
    nvmtl_vk_cmd_barrier(c);
    return 0;
}
int nvmtl_vk_ts_read(void *pool, uint32_t first, uint32_t count, uint64_t *out)
{
    nvmtl_counter_state *s = pool;
    if (!s || !out || !count || first > s->count || count > s->count-first || !s->values.map || g_state != 1) return -1;
    memcpy(out, (const char *)s->values.map + (size_t)first*8, (size_t)count*8);
    return 0;
}
static pthread_mutex_t g_cal_lock = PTHREAD_MUTEX_INITIALIZER;
static VkQueryPool g_cal_pool;
static int64_t g_cal_off;
static uint64_t g_cal_at;
int nvmtl_vk_gpu_timestamp(uint64_t *cpu_ns, uint64_t *gpu)
{
    pthread_mutex_lock(&g_cal_lock);
    uint64_t now = clock_gettime_nsec_np(CLOCK_UPTIME_RAW);
    if (!g_cal_at || now - g_cal_at > 1000000000ull) {
        if (!g_cal_pool && !nvmtl_vk_init() && g_timestamp_bits && pvkCreateQueryPool) {
            VkQueryPoolCreateInfo qi = { VK_STRUCTURE_TYPE_QUERY_POOL_CREATE_INFO, NULL, 0,
                VK_QUERY_TYPE_TIMESTAMP, 1, 0 };
            VkQueryPool pool = VK_NULL_HANDLE;
            if (pvkCreateQueryPool(g_dev, &qi, NULL, &pool) == VK_SUCCESS) g_cal_pool = pool;
        }
        uint64_t best = UINT64_MAX; int64_t off = 0;
        for (int k = 0; g_cal_pool && k < 3; k++) {
            nvk_cmdbuf cb; if (nvmtl_vk_cmd_begin(NULL, &cb)) break;
            pvkCmdResetQueryPool(cb.cb, g_cal_pool, 0, 1);
            pvkCmdWriteTimestamp(cb.cb, VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT, g_cal_pool, 0);
            const uint64_t t0 = clock_gettime_nsec_np(CLOCK_UPTIME_RAW);
            const int rc = nvmtl_vk_submit_wait(&cb);
            const uint64_t t1 = clock_gettime_nsec_np(CLOCK_UPTIME_RAW);
            if (rc) break;
            uint64_t result[2] = {0};
            VkResult qr = pvkGetQueryPoolResults(g_dev, g_cal_pool, 0, 1,
                sizeof result, result, 16, VK_QUERY_RESULT_64_BIT | VK_QUERY_RESULT_WITH_AVAILABILITY_BIT);
            const uint64_t g = result[0];
            if (qr != VK_SUCCESS || !result[1] || !g) break;
            if (t1 - t0 < best) { best = t1 - t0; off = (int64_t)(g - (t0 + (t1 - t0) / 2)); }
        }
        if (best != UINT64_MAX) {
            if (!g_cal_at || llabs(off - g_cal_off) > 1000000)
                nvlog("counters: GPU clock %s - gpu - cpu = %lld ns, bracket %llu ns (tightest of 3)",
                      g_cal_at ? "RE-CALIBRATED, offset moved" : "calibrated", (long long)off, (unsigned long long)best);
            g_cal_off = off; g_cal_at = now;
        }
    }
    const int ok = g_cal_at != 0;
    now = clock_gettime_nsec_np(CLOCK_UPTIME_RAW);
    if (cpu_ns) *cpu_ns = now;
    if (gpu) *gpu = ok ? (uint64_t)((int64_t)now + g_cal_off) : 0;
    pthread_mutex_unlock(&g_cal_lock);
    return ok ? 0 : -1;
}

/* #971: a buffer's device address is fixed once its memory is bound (sparse buffers: at creation), so it is read from
   Vulkan once per VkBuffer and kept in the struct beside the handle it belongs to. Every path that makes a buffer starts
   from a zeroed struct and every path that destroys or parks one zeroes it, so a kept address never outlives its handle;
   a copied struct carries handle and address together. An address of 0 (memory not bound yet) is not kept. */
uint64_t nvmtl_vk_buffer_address(nvk_buffer *b)
{
    if (!b || !b->buf || !pvkGetBufferDeviceAddress) return 0;
    if (b->va && b->va_buf == b->buf) return b->va;
    VkBufferDeviceAddressInfo i = { VK_STRUCTURE_TYPE_BUFFER_DEVICE_ADDRESS_INFO, NULL, (VkBuffer)b->buf };
    nvmtl_vk_op_note(NVMTL_OC_VA_QUERY);
    const uint64_t a = pvkGetBufferDeviceAddress(g_dev, &i);
    if (a) { b->va = a; b->va_buf = b->buf; }
    return a;
}

int nvmtl_vk_cmd_fill_buffer(nvk_cmdbuf *c, nvk_buffer *b, size_t offset, size_t size, uint8_t value)
{
    if (!size) return 0;
    if ((offset | size) & 3 || offset > b->size || size > b->size - offset) return -1;
    nvmtl_vk_cmd_barrier(c);
    uint32_t word = value; word |= word << 8; word |= word << 16;
    pvkCmdFillBuffer(c->cb, (VkBuffer)b->buf, offset, size, word);
    nvmtl_vk_cmd_barrier(c);
    return 0;
}

int nvmtl_vk_cmd_write_word(nvk_cmdbuf *c, nvk_buffer *b, size_t offset, uint32_t word)
{
    if ((offset & 3) || offset > b->size || b->size - offset < 4) return -1;
    nvmtl_vk_cmd_barrier(c);
    pvkCmdFillBuffer(c->cb, (VkBuffer)b->buf, offset, 4, word);
    nvmtl_vk_cmd_barrier(c);
    return 0;
}

int nvmtl_vk_cmd_copy_buffer(nvk_cmdbuf *c, nvk_buffer *src, size_t srcOff, nvk_buffer *dst, size_t dstOff, size_t size)
{
    if (!size) return 0;
    if (srcOff > src->size || size > src->size-srcOff || dstOff > dst->size || size > dst->size-dstOff) return -1;
    nvmtl_vk_cmd_barrier(c);
    VkBufferCopy bc = { srcOff, dstOff, size };
    pvkCmdCopyBuffer(c->cb, (VkBuffer)src->buf, (VkBuffer)dst->buf, 1, &bc);
    nvmtl_vk_cmd_barrier(c);
    return 0;
}

int nvmtl_vk_cmd_copy_image(nvk_cmdbuf *c, nvk_image *src, uint32_t sx, uint32_t sy,
                        nvk_image *dst, uint32_t dx, uint32_t dy, uint32_t w, uint32_t h)
{
    return nvmtl_vk_cmd_copy_image_sub(c, src, 0, 0, sx, sy, dst, 0, 0, dx, dy, w, h);
}

static inline uint32_t nvmtl_lvl(uint32_t d, uint32_t l) { d >>= l; return d ? d : 1; }
int nvmtl_vk_cmd_copy_buffer_to_image_layer(nvk_cmdbuf *c, nvk_buffer *b, size_t off, uint32_t row_bytes,
                                  nvk_image *img, uint32_t x, uint32_t y, uint32_t w, uint32_t h, uint32_t layer)
{ return nvmtl_vk_cmd_copy_buffer_to_image_level_layer(c, b, off, row_bytes, img, x, y, w, h, 0, layer); }
int nvmtl_vk_cmd_copy_buffer_to_image_level_layer(nvk_cmdbuf *c, nvk_buffer *b, size_t off, uint32_t row_bytes,
                                  nvk_image *img, uint32_t x, uint32_t y, uint32_t w, uint32_t h, uint32_t level, uint32_t layer)
{
    nvmtl_vk_tex_park_use(c, img);   /* R6 */
    if (level >= (img->mips ? img->mips : 1)) { nvlog("copy_buffer_to_image: level %u — this image has %u", level, img->mips ? img->mips : 1); return -1; }
    const uint32_t lw = nvmtl_lvl(img->w, level), lh = nvmtl_lvl(img->h, level);
    const uint32_t bpp = g_copy_bpp_override ? g_copy_bpp_override : (img->bpp ? img->bpp : 4);
    const uint32_t bw = img->bw ? img->bw : 1, bh = img->bh ? img->bh : 1;
    const uint32_t cols = nvmtl_blocks(w, bw), rows = nvmtl_blocks(h, bh);
    const uint64_t tight = (uint64_t)cols * bpp;
    if (!row_bytes) { if (tight > UINT32_MAX) return -1; row_bytes = (uint32_t)tight; }
    if (bw > 1 && ((x % bw) || (y % bh))) { nvlog("copy: origin (%u,%u) is not block-aligned", x, y); return -1; }
    if (layer >= (img->layers ? img->layers : 1) || !w || !h || x > lw || w > lw-x || y > lh || h > lh-y
        || row_bytes < tight || row_bytes % bpp || off > b->size || (uint64_t)(rows-1)*row_bytes+tight > b->size-off) return -1;
    if (!w || !h || x + w > lw || y + h > lh) { nvlog("copy_buffer_to_image: out of bounds (level %u is %ux%u)", level, lw, lh); return -1; }
    nvmtl_vk_cmd_barrier(c);
    img_to(c, img, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_ACCESS_MEMORY_WRITE_BIT | VK_ACCESS_MEMORY_READ_BIT, VK_ACCESS_TRANSFER_WRITE_BIT,
           VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT);
    VkBufferImageCopy bic = { off, row_bytes / bpp * bw, 0, { nvmtl_copy_aspect(img), level, img->mtl_type == 7 ? 0u : layer, 1 },
                              { (int32_t)x, (int32_t)y, img->mtl_type == 7 ? (int32_t)layer : 0 }, { w, h, 1 } };
    pvkCmdCopyBufferToImage(c->cb, (VkBuffer)b->buf, (VkImage)img->img, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &bic);
    img_to(c, img, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL, VK_ACCESS_TRANSFER_WRITE_BIT, VK_ACCESS_SHADER_READ_BIT,
           VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT);
    nvmtl_vk_cmd_barrier(c);
    return 0;
}

int nvmtl_vk_cmd_copy_image_to_buffer_layer(nvk_cmdbuf *c, nvk_image *img, uint32_t x, uint32_t y, uint32_t w, uint32_t h,
                                  nvk_buffer *b, size_t off, uint32_t row_bytes, uint32_t layer)
{ return nvmtl_vk_cmd_copy_image_to_buffer_level_layer(c, img, x, y, w, h, b, off, row_bytes, 0, layer); }
int nvmtl_vk_cmd_copy_image_to_buffer_level_layer(nvk_cmdbuf *c, nvk_image *img, uint32_t x, uint32_t y, uint32_t w, uint32_t h,
                                  nvk_buffer *b, size_t off, uint32_t row_bytes, uint32_t level, uint32_t layer)
{
    nvmtl_vk_tex_park_use(c, img);   /* R6 */
    if (level >= (img->mips ? img->mips : 1)) { nvlog("copy_image_to_buffer: level %u — this image has %u", level, img->mips ? img->mips : 1); return -1; }
    const uint32_t lw = nvmtl_lvl(img->w, level), lh = nvmtl_lvl(img->h, level);
    const uint32_t bpp = g_copy_bpp_override ? g_copy_bpp_override : (img->bpp ? img->bpp : 4);
    const uint32_t bw = img->bw ? img->bw : 1, bh = img->bh ? img->bh : 1;
    const uint32_t cols = nvmtl_blocks(w, bw), rows = nvmtl_blocks(h, bh);
    const uint64_t tight = (uint64_t)cols * bpp;
    if (!row_bytes) { if (tight > UINT32_MAX) return -1; row_bytes = (uint32_t)tight; }
    if (bw > 1 && ((x % bw) || (y % bh))) { nvlog("copy: origin (%u,%u) is not block-aligned", x, y); return -1; }
    if (layer >= (img->layers ? img->layers : 1) || !w || !h || x > lw || w > lw-x || y > lh || h > lh-y
        || row_bytes < tight || row_bytes % bpp || off > b->size || (uint64_t)(rows-1)*row_bytes+tight > b->size-off) return -1;
    if (!w || !h || x + w > lw || y + h > lh) { nvlog("copy_image_to_buffer: out of bounds (level %u is %ux%u)", level, lw, lh); return -1; }
    nvmtl_vk_cmd_barrier(c);
    img_to(c, img, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, VK_ACCESS_MEMORY_WRITE_BIT | VK_ACCESS_MEMORY_READ_BIT, VK_ACCESS_TRANSFER_READ_BIT,
           VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT);
    VkBufferImageCopy bic = { off, row_bytes / bpp * bw, 0, { nvmtl_copy_aspect(img), level, img->mtl_type == 7 ? 0u : layer, 1 },
                              { (int32_t)x, (int32_t)y, img->mtl_type == 7 ? (int32_t)layer : 0 }, { w, h, 1 } };
    pvkCmdCopyImageToBuffer(c->cb, (VkImage)img->img, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, (VkBuffer)b->buf, 1, &bic);
    nvmtl_vk_cmd_barrier(c);
    return 0;
}

int nvmtl_vk_cmd_image_gen_mipmaps(nvk_cmdbuf *c, nvk_image *img)
{
    nvmtl_vk_tex_park_use(c, img);   /* R6 */
    if (!img->mips || img->mips < 2) { nvlog("generateMipmaps: texture has %u level(s); nothing to generate", img->mips); return 0; }
    nvmtl_vk_cmd_barrier(c);
    img_to(c, img, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_ACCESS_MEMORY_WRITE_BIT | VK_ACCESS_MEMORY_READ_BIT, VK_ACCESS_TRANSFER_WRITE_BIT,
           VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT);
    /* Every array layer (a cube's six faces, an array's slices) gets its chain; img->layers of a 3D image is its depth. */
    const uint32_t nl = img->mtl_type == 7 || !img->layers ? 1u : img->layers;
    int32_t mw = (int32_t)img->w, mh = (int32_t)img->h;
    for (uint32_t i = 1; i < img->mips; i++) {
        VkImageSubresourceRange src = { VK_IMAGE_ASPECT_COLOR_BIT, i - 1, 1, 0, nl };
        VkImageMemoryBarrier toSrc = { VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER, NULL,
            VK_ACCESS_TRANSFER_WRITE_BIT, VK_ACCESS_TRANSFER_READ_BIT,
            VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
            VK_QUEUE_FAMILY_IGNORED, VK_QUEUE_FAMILY_IGNORED, (VkImage)img->img, src };
        pvkCmdPipelineBarrier(c->cb, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT, 0, 0, NULL, 0, NULL, 1, &toSrc);
        int32_t nw = mw > 1 ? mw / 2 : 1, nh = mh > 1 ? mh / 2 : 1;
        VkImageBlit b = { { VK_IMAGE_ASPECT_COLOR_BIT, i - 1, 0, nl }, { { 0, 0, 0 }, { mw, mh, 1 } },
                          { VK_IMAGE_ASPECT_COLOR_BIT, i,     0, nl }, { { 0, 0, 0 }, { nw, nh, 1 } } };
        pvkCmdBlitImage(c->cb, (VkImage)img->img, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
                        (VkImage)img->img, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &b, VK_FILTER_LINEAR);
        mw = nw; mh = nh;
    }
    VkImageMemoryBarrier fin[2] = {
        { VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER, NULL, VK_ACCESS_TRANSFER_READ_BIT, VK_ACCESS_SHADER_READ_BIT,
          VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL,
          VK_QUEUE_FAMILY_IGNORED, VK_QUEUE_FAMILY_IGNORED, (VkImage)img->img,
          { VK_IMAGE_ASPECT_COLOR_BIT, 0, img->mips - 1, 0, nl } },
        { VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER, NULL, VK_ACCESS_TRANSFER_WRITE_BIT, VK_ACCESS_SHADER_READ_BIT,
          VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL,
          VK_QUEUE_FAMILY_IGNORED, VK_QUEUE_FAMILY_IGNORED, (VkImage)img->img,
          { VK_IMAGE_ASPECT_COLOR_BIT, img->mips - 1, 1, 0, nl } },
    };
    pvkCmdPipelineBarrier(c->cb, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT, 0, 0, NULL, 0, NULL, 2, fin);
    img->layout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
    nvmtl_vk_cmd_barrier(c);
    return 0;
}

#define NVMTL_BUFFER_USAGE (VK_BUFFER_USAGE_STORAGE_BUFFER_BIT | VK_BUFFER_USAGE_UNIFORM_BUFFER_BIT | VK_BUFFER_USAGE_VERTEX_BUFFER_BIT | \
        VK_BUFFER_USAGE_INDEX_BUFFER_BIT | VK_BUFFER_USAGE_TRANSFER_SRC_BIT | VK_BUFFER_USAGE_TRANSFER_DST_BIT | \
        VK_BUFFER_USAGE_INDIRECT_BUFFER_BIT | VK_BUFFER_USAGE_SHADER_DEVICE_ADDRESS_BIT | NVMTL_RT_BUFFER_USAGE)
static uint32_t heap_memtype_bits(void)
{
    static uint32_t bits; static int done;
    if (done) return bits;
    bits = ~0u;
    VkBufferCreateInfo bci = { VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO, NULL, 0, 4096, NVMTL_BUFFER_USAGE, VK_SHARING_MODE_EXCLUSIVE, 0, NULL };
    VkBuffer b = VK_NULL_HANDLE;
    if (pvkCreateBuffer(g_dev, &bci, NULL, &b) == VK_SUCCESS) { VkMemoryRequirements mr; pvkGetBufferMemoryRequirements(g_dev, b, &mr); bits &= mr.memoryTypeBits; pvkDestroyBuffer(g_dev, b, NULL); }
    VkImageCreateInfo ici = { VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO, NULL, 0, VK_IMAGE_TYPE_2D, VK_FORMAT_R8G8B8A8_UNORM, { 64, 64, 1 }, 1, 1,
        VK_SAMPLE_COUNT_1_BIT, VK_IMAGE_TILING_OPTIMAL,
        VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT | VK_IMAGE_USAGE_SAMPLED_BIT,
        VK_SHARING_MODE_EXCLUSIVE, 0, NULL, VK_IMAGE_LAYOUT_UNDEFINED };
    VkImage im = VK_NULL_HANDLE;
    if (nvmtl_typed_CreateImage(g_dev, &ici, NULL, &im) == VK_SUCCESS) { VkMemoryRequirements mr; pvkGetImageMemoryRequirements(g_dev, im, &mr); bits &= mr.memoryTypeBits; pvkDestroyImage(g_dev, im, NULL); }
    ici.format = VK_FORMAT_D32_SFLOAT_S8_UINT; ici.usage = NVMTL_DEPTH_USAGE; im = VK_NULL_HANDLE;
    if (nvmtl_typed_CreateImage(g_dev, &ici, NULL, &im) == VK_SUCCESS) { VkMemoryRequirements mr; pvkGetImageMemoryRequirements(g_dev, im, &mr); bits &= mr.memoryTypeBits; pvkDestroyImage(g_dev, im, NULL); }
    done = 1;
    nvlog("vk: placement-heap memory types: 0x%x", bits);
    return bits;
}
static int nvmtl_vk_heap_create_body(size_t size, int host_visible, nvk_heap *out);
int nvmtl_vk_heap_create(size_t size, int host_visible, nvk_heap *out)
{
    const uint64_t t0 = nvmtl_perf_now();
    nvk_heap pending = {0};
    const int r = nvmtl_vk_heap_create_body(size, host_visible, &pending);
    if (r) memset(out, 0, sizeof *out);
    else *out = pending;
    nvmtl_perf_note(NVP_HEAP, t0, size);
    return r;
}
static int nvmtl_vk_heap_create_body(size_t size, int host_visible, nvk_heap *out)
{
    if (nvmtl_vk_init()) return -1;
    memset(out, 0, sizeof *out); out->size = size; out->host_visible = host_visible;
    uint32_t bits = heap_memtype_bits();
    int mt = memtype(bits, host_visible ? (VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT) : VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT);
    if (mt < 0) { nvlog("vk: no memory type serves a %s placement heap (bits 0x%x)", host_visible ? "shared" : "private", bits); return -1; }
    VkMemoryAllocateFlagsInfo mafi = { VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_FLAGS_INFO, NULL, VK_MEMORY_ALLOCATE_DEVICE_ADDRESS_BIT, 0 };
    VkMemoryAllocateInfo mai = { VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO, &mafi, size, (uint32_t)mt };
    VkDeviceMemory mem = VK_NULL_HANDLE;
    { uint64_t hbud = 0, hused = 0, hfree = 0; int hmeas = 0;
      int hgate = host_visible ? 0 : nvmtl_vk_vram_wall(size, &hfree, &hbud, &hused, &hmeas);
      VkResult r_ = hgate ? VK_ERROR_OUT_OF_DEVICE_MEMORY : pvkAllocateMemory(g_dev, &mai, NULL, &mem);
      if (r_ == VK_SUCCESS && !host_visible) nvmtl_vk_budget_charge(size);
      if (r_ == VK_ERROR_OUT_OF_DEVICE_MEMORY && !host_visible) {
          int mt2 = -1; for (uint32_t i = 0; i < g_memp.memoryTypeCount; i++) if ((bits & (1u << i)) && !(g_memp.memoryTypes[i].propertyFlags & VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT)) { mt2 = (int)i; break; }
          if (mt2 >= 0) { mai.memoryTypeIndex = (uint32_t)mt2; r_ = pvkAllocateMemory(g_dev, &mai, NULL, &mem); mt = mt2;
              if (r_ == VK_SUCCESS) { g_heap_vram_refused++;
                  nvlog("vk: private placement heap of %zu bytes REFUSED VRAM (%s) -> SYSTEM MEMORY: %llu MB free, "
                        "%llu MB headroom, heapUsage %llu of budget %llu MB (%s), %llu heaps refused so far",
                        size, hgate ? "our soft gate" : "RM refused it", (unsigned long long)(hfree >> 20),
                        (unsigned long long)(NVMTL_VRAM_HEADROOM >> 20), (unsigned long long)(hused >> 20),
                        (unsigned long long)(hbud >> 20), hmeas ? "measured" : "estimated",
                        (unsigned long long)g_heap_vram_refused); } }
      }
      if (r_ != VK_SUCCESS) { nvlog("vk: vkAllocateMemory(placement heap) -> %d", r_); return -1; } }
    out->mem = mem; out->memtype = (uint32_t)mt;
    if (host_visible) {
        VkResult mapped = pvkMapMemory(g_dev, mem, 0, VK_WHOLE_SIZE, 0, &out->map);
        if (mapped != VK_SUCCESS) { pvkFreeMemory(g_dev, mem, NULL); memset(out, 0, sizeof *out); return -1; }
    }
    g_alloc_bytes += size; ab_move(ab_heap(out), size, 0);
    return 0;
}
void nvmtl_vk_heap_destroy(nvk_heap *h)
{
    if (g_state != 1 || !h || !h->mem) return;
    if (h->map && pvkUnmapMemory) { pvkUnmapMemory(g_dev, (VkDeviceMemory)h->mem); h->map = NULL; }
    pvkFreeMemory(g_dev, (VkDeviceMemory)h->mem, NULL); g_alloc_bytes -= h->size; ab_move(ab_heap(h), 0, h->size);
    memset(h, 0, sizeof *h);
}
static int placed_ok(const VkMemoryRequirements *mr, const nvk_heap *heap, size_t offset, const char *what)
{
    if (!(mr->memoryTypeBits & (1u << heap->memtype))) { nvlog("vk: %s cannot live in memory type %u", what, heap->memtype); return -1; }
    if (mr->alignment && (offset % mr->alignment)) { nvlog("vk: %s offset %zu breaks alignment %llu", what, offset, (unsigned long long)mr->alignment); return -1; }
    if (offset + mr->size > heap->size) { nvlog("vk: %s at %zu + %llu overruns the heap (%zu)", what, offset, (unsigned long long)mr->size, heap->size); return -1; }
    return 0;
}
int nvmtl_vk_buffer_create_placed(size_t size, nvk_heap *heap, size_t offset, nvk_buffer *out)
{
    if (nvmtl_vk_init() || !heap || !heap->mem) return -1;
    memset(out, 0, sizeof *out); out->size = size;
    VkBufferCreateInfo bci = { VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO, NULL, 0, size, NVMTL_BUFFER_USAGE, VK_SHARING_MODE_EXCLUSIVE, 0, NULL };
    VKCK(nvmtl_opaque_CreateBuffer(g_dev, &bci, NULL, &out->buf), "vkCreateBuffer(placed)");
    VkMemoryRequirements mr; pvkGetBufferMemoryRequirements(g_dev, out->buf, &mr);
    if (placed_ok(&mr, heap, offset, "placed buffer")) { pvkDestroyBuffer(g_dev, (VkBuffer)out->buf, NULL); memset(out, 0, sizeof *out); return -1; }
    if (pvkBindBufferMemory(g_dev, out->buf, (VkDeviceMemory)heap->mem, offset) != VK_SUCCESS) {
        pvkDestroyBuffer(g_dev, (VkBuffer)out->buf, NULL); memset(out, 0, sizeof *out); return -1;
    }
    out->mem = heap->mem; out->placed = 1; out->alloc = 0; out->mtype1 = (int)heap->memtype + 1;
    out->moff = offset;
    out->map = heap->map ? (char *)heap->map + offset : NULL;
    g_buf_made++;
    return 0;
}

static int nvmtl_vk_image_create_buffer_alias_lifetime_body(uint32_t w, uint32_t h, uint32_t vkfmt, uint32_t bpp, int a8, int storage, int render,
                                       const nvk_buffer *b, size_t offset, size_t row_pitch, nvk_image *out);
int nvmtl_vk_image_create_buffer_alias(uint32_t w, uint32_t h, uint32_t vkfmt, uint32_t bpp, int a8, int storage, int render,
                                       const nvk_buffer *b, size_t offset, size_t row_pitch, nvk_image *out)
{
    nvk_image pending = {0};
    int result = nvmtl_vk_image_create_buffer_alias_lifetime_body(w, h, vkfmt, bpp, a8, storage, render, b, offset, row_pitch, &pending);
    if (result) { nvmtl_failed_image(&pending); memset(out, 0, sizeof *out); }
    else { nvmtl_commit_image(&pending); *out = pending; }
    return result;
}
static int nvmtl_vk_image_create_buffer_alias_lifetime_body(uint32_t w, uint32_t h, uint32_t vkfmt, uint32_t bpp, int a8, int storage, int render,
                                       const nvk_buffer *b, size_t offset, size_t row_pitch, nvk_image *out)
{
    if (nvmtl_vk_init() || !b || !b->buf || !b->mem || !w || !h) { nvlog("buffer texture: no buffer memory to alias (%ux%u)", w, h); return -1; }
    { uint32_t bw = 0, bh = 0, bb = 0;
      if (nvmtl_vk_format_block(vkfmt, &bw, &bh, &bb)) { nvlog("buffer texture: VkFormat %u is block-compressed; a linear alias of it is not built", vkfmt); return -1; } }
    if (!bpp) bpp = 4;
    if (row_pitch < (size_t)w * bpp || row_pitch > UINT32_MAX || row_pitch % bpp) {
        nvlog("buffer texture: bytesPerRow %zu cannot hold %u texels of %u B", row_pitch, w, bpp); return -1; }
    if (g_linmod && row_pitch % 32) {
        nvlog("buffer texture: bytesPerRow %zu is not a multiple of 32 B (the texture header's linear pitch unit)", row_pitch); return -1; }
    if (offset > b->size || (size_t)row_pitch * (h - 1) + (size_t)w * bpp > b->size - offset) {
        nvlog("buffer texture: %ux%u at offset %zu pitch %zu overruns the %zu-byte buffer", w, h, offset, row_pitch, b->size); return -1; }
    PFN_vkGetPhysicalDeviceFormatProperties gfp = (PFN_vkGetPhysicalDeviceFormatProperties)pvkGetInstanceProcAddr(g_inst, "vkGetPhysicalDeviceFormatProperties");
    VkFormatProperties fp; memset(&fp, 0, sizeof fp);
    if (gfp) gfp(g_pdev, (VkFormat)vkfmt, &fp);
    VkFormatFeatureFlags lf = fp.linearTilingFeatures;
    if (!(lf & VK_FORMAT_FEATURE_SAMPLED_IMAGE_BIT)) { nvlog("buffer texture: VkFormat %u cannot be sampled LINEAR (features 0x%x)", vkfmt, (unsigned)lf); return -1; }
    int wantS = storage, wantR = render;
    storage = storage && !a8 && (lf & VK_FORMAT_FEATURE_STORAGE_IMAGE_BIT);
    render = render && (lf & VK_FORMAT_FEATURE_COLOR_ATTACHMENT_BIT);
    if (wantS != storage || wantR != render)
        nvlog("buffer texture: VkFormat %u linear features 0x%x drop%s%s", vkfmt, (unsigned)lf, wantS != storage ? " ShaderWrite" : "", wantR != render ? " RenderTarget" : "");
    memset(out, 0, sizeof *out); out->w = w; out->h = h; out->mips = 1; out->fmt = vkfmt; out->bpp = bpp;
    if (b->readonly) storage = render = 0;   // #676: the GPU binding is read-only; nothing may write it
    out->storage = storage ? 1 : 0; out->mtl_type = 2; out->layers = 1;
    VkSubresourceLayout pl = { 0, 0, (VkDeviceSize)row_pitch, 0, 0 };
    VkImageDrmFormatModifierExplicitCreateInfoEXT eci = { VK_STRUCTURE_TYPE_IMAGE_DRM_FORMAT_MODIFIER_EXPLICIT_CREATE_INFO_EXT, NULL,
        0 , 1, &pl };
    VkImageCreateInfo ici = { VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO, g_linmod ? (void *)&eci : NULL, 0, VK_IMAGE_TYPE_2D, (VkFormat)vkfmt,
        { w, h, 1 }, 1, 1, VK_SAMPLE_COUNT_1_BIT, g_linmod ? VK_IMAGE_TILING_DRM_FORMAT_MODIFIER_EXT : VK_IMAGE_TILING_LINEAR,
        VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT | (b->readonly ? 0 : VK_IMAGE_USAGE_TRANSFER_DST_BIT)
            | (storage ? VK_IMAGE_USAGE_STORAGE_BIT : 0) | (render ? VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT : 0),
        VK_SHARING_MODE_EXCLUSIVE, 0, NULL, VK_IMAGE_LAYOUT_PREINITIALIZED };
    uint32_t vp = a8 ? 0 : nvmtl_vk_srgb_pair(vkfmt);
    VkFormat vfl[2] = { (VkFormat)vkfmt, (VkFormat)vp };
    VkImageFormatListCreateInfo fl = { VK_STRUCTURE_TYPE_IMAGE_FORMAT_LIST_CREATE_INFO, ici.pNext, 2, vfl };
    if (vp) {
        VkFormatProperties pp; memset(&pp, 0, sizeof pp); if (gfp) gfp(g_pdev, (VkFormat)vp, &pp);
        PFN_vkGetPhysicalDeviceImageFormatProperties2 gif = (PFN_vkGetPhysicalDeviceImageFormatProperties2)
            pvkGetInstanceProcAddr(g_inst, "vkGetPhysicalDeviceImageFormatProperties2");
        VkImageFormatListCreateInfo qfl = { VK_STRUCTURE_TYPE_IMAGE_FORMAT_LIST_CREATE_INFO, NULL, 2, vfl };
        VkPhysicalDeviceImageDrmFormatModifierInfoEXT qmi = { VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_IMAGE_DRM_FORMAT_MODIFIER_INFO_EXT, &qfl,
            0 , VK_SHARING_MODE_EXCLUSIVE, 0, NULL };
        VkPhysicalDeviceImageFormatInfo2 qi = { VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_IMAGE_FORMAT_INFO_2, g_linmod ? (void *)&qmi : (void *)&qfl,
            ici.format, ici.imageType, ici.tiling, ici.usage, VK_IMAGE_CREATE_MUTABLE_FORMAT_BIT };
        VkImageFormatProperties2 qo; memset(&qo, 0, sizeof qo); qo.sType = VK_STRUCTURE_TYPE_IMAGE_FORMAT_PROPERTIES_2;
        VkResult qr = !(pp.linearTilingFeatures & VK_FORMAT_FEATURE_SAMPLED_IMAGE_BIT) ? VK_ERROR_FORMAT_NOT_SUPPORTED
                    : gif ? gif(g_pdev, &qi, &qo) : VK_ERROR_EXTENSION_NOT_PRESENT;
        if (qr == VK_SUCCESS) { ici.flags |= VK_IMAGE_CREATE_MUTABLE_FORMAT_BIT; ici.pNext = &fl; }
        else { nvlog("buffer texture: VkFormat %u stays single-format - its sRGB/linear view format %u is refused (linear features 0x%x, VkResult %d%s)",
                     vkfmt, vp, (unsigned)pp.linearTilingFeatures, (int)qr, gif ? "" : ", no vkGetPhysicalDeviceImageFormatProperties2"); vp = 0; }
    }
    VKCK(nvmtl_opaque_CreateImage(g_dev, &ici, NULL, &out->img), "vkCreateImage(buffer texture)");
    out->layout = VK_IMAGE_LAYOUT_PREINITIALIZED;
    out->vkflags = (uint32_t)ici.flags; out->usage = nvmtl_coverage_feedback_usage(&ici); out->vpair = vp;
    if (!g_linmod) {
        PFN_vkGetImageSubresourceLayout gsl = (PFN_vkGetImageSubresourceLayout)pvkGetInstanceProcAddr(g_inst, "vkGetImageSubresourceLayout");
        VkImageSubresource sr = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 0 }; VkSubresourceLayout got; memset(&got, 0, sizeof got);
        if (gsl) gsl(g_dev, (VkImage)out->img, &sr, &got);
        if (!gsl || got.rowPitch != row_pitch || got.offset) {
            nvlog("buffer texture: LINEAR tiling picked pitch %llu offset %llu, the app's bytesPerRow is %zu - refused",
                  (unsigned long long)got.rowPitch, (unsigned long long)got.offset, row_pitch);
            pvkDestroyImage(g_dev, (VkImage)out->img, NULL); memset(out, 0, sizeof *out); return -1; }
    }
    VkMemoryRequirements mr; pvkGetImageMemoryRequirements(g_dev, (VkImage)out->img, &mr);
    uint32_t all = g_memp.memoryTypeCount >= 32 ? 0xffffffffu : ((1u << g_memp.memoryTypeCount) - 1u);
    size_t at = b->moff + offset;
    // The image need only accept the buffer memory's own type (ANV images take fewer types than buffers on LNL).
    // A sparse buffer has no single allocation, so it keeps the old all-types rule.
    // /Library/GPUBundles/nvmtl-alias-all-types restores the old rule for every buffer except host imports.
    static int old_rule = -1; if (old_rule < 0) old_rule = access("/Library/GPUBundles/nvmtl-alias-all-types", F_OK) == 0;
    const uint32_t need = b->mtype1 && (b->imported || !old_rule) ? (1u << (b->mtype1 - 1)) : all;
    const char *why = (mr.memoryTypeBits & need) != need ? "memory types" : (mr.alignment && at % mr.alignment) ? "alignment" : NULL;
    if (why) {
        nvlog("buffer texture: refused on %s - image types 0x%x of 0x%x, bind at %zu (buffer %zu + %zu) vs alignment %llu",
              why, mr.memoryTypeBits, all, at, b->moff, offset, (unsigned long long)mr.alignment);
        pvkDestroyImage(g_dev, (VkImage)out->img, NULL); memset(out, 0, sizeof *out); return -1; }
    if (mr.size > b->size - offset) {
        // Binding past the buffer can reach past its VkDeviceMemory, which Vulkan forbids and the GPU may fault on.
        // Refuse (the caller copies instead) unless /Library/GPUBundles/nvmtl-alias-overrun exists.
        static int allow = -1; if (allow < 0) allow = access("/Library/GPUBundles/nvmtl-alias-overrun", F_OK) == 0;
        nvlog("buffer texture: image size %llu runs %llu B past the buffer's %zu at offset %zu%s",
              (unsigned long long)mr.size, (unsigned long long)(mr.size - (b->size - offset)), b->size, offset, allow ? "" : " - refused");
        if (!allow) { pvkDestroyImage(g_dev, (VkImage)out->img, NULL); memset(out, 0, sizeof *out); return -1; }
    }
    VKCK(pvkBindImageMemory(g_dev, (VkImage)out->img, (VkDeviceMemory)b->mem, at), "vkBindImageMemory(buffer texture)");
    out->mem = b->mem; out->placed = 1; out->alloc = 0;
    VkComponentMapping swz = a8 ? (VkComponentMapping){ VK_COMPONENT_SWIZZLE_ZERO, VK_COMPONENT_SWIZZLE_ZERO, VK_COMPONENT_SWIZZLE_ZERO, VK_COMPONENT_SWIZZLE_R }
                                : (VkComponentMapping){ 0, 0, 0, 0 };
    VkImageViewCreateInfo vci = { VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO, NULL, 0, out->img, VK_IMAGE_VIEW_TYPE_2D,
        (VkFormat)vkfmt, swz, { VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1 } };
    VKCK(nvmtl_opaque_CreateImageView(g_dev, &vci, NULL, &out->view), "vkCreateImageView(buffer texture)");

    nvlog("buffer texture: %ux%u VkFormat %u pitch %zu bound at %zu (%s, align %llu, size %llu, storage %d, render %d, view pair %u)", w, h, vkfmt, row_pitch, at,
          g_linmod ? "DRM linear" : "LINEAR", (unsigned long long)mr.alignment, (unsigned long long)mr.size, storage, render, out->vpair);
    return 0;
}

typedef struct { size_t off, len; } pool_range;
typedef struct pool_block {
    struct pool_block *next; nvk_heap heap; size_t used; uint32_t nlive;
    int vram;
    pool_range *fr; uint32_t nfr, cfr;
} pool_block;
static pool_block *g_pool;
#define NVMTL_VPOOL_BLOCK (8u << 20)
static pool_block *g_vpool;
static uint64_t g_vpool_blocks;
static pthread_mutex_t g_pool_lock = PTHREAD_MUTEX_INITIALIZER;
static size_t g_pool_align;

static size_t pool_align(void)
{
    if (g_pool_align) return g_pool_align;
    size_t a = 256;
    VkBufferCreateInfo bci = { VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO, NULL, 0, 4096, NVMTL_BUFFER_USAGE, VK_SHARING_MODE_EXCLUSIVE, 0, NULL };
    VkBuffer b = VK_NULL_HANDLE;
    if (pvkCreateBuffer(g_dev, &bci, NULL, &b) == VK_SUCCESS) {
        VkMemoryRequirements mr; pvkGetBufferMemoryRequirements(g_dev, b, &mr);
        if (mr.alignment > a) a = (size_t)mr.alignment;
        pvkDestroyBuffer(g_dev, b, NULL);
    }
    g_pool_align = a; return a;
}
static int pool_block_take(pool_block *blk, size_t len, size_t *off)
{
    for (uint32_t i = 0; i < blk->nfr; i++) {
        if (blk->fr[i].len >= len) {
            *off = blk->fr[i].off; blk->fr[i].off += len; blk->fr[i].len -= len;
            if (!blk->fr[i].len) blk->fr[i] = blk->fr[--blk->nfr];
            return 1;
        }
    }
    if (blk->used + len <= blk->heap.size) { *off = blk->used; blk->used += len; return 1; }
    return 0;
}
static void pool_block_give(pool_block *blk, size_t off, size_t len)
{
    if (off + len == blk->used) { blk->used = off; }
    else {
        for (uint32_t i = 0; i < blk->nfr; i++) {
            if (blk->fr[i].off + blk->fr[i].len == off) { blk->fr[i].len += len; return; }
            if (off + len == blk->fr[i].off) { blk->fr[i].off = off; blk->fr[i].len += len; return; }
        }
        if (blk->nfr == blk->cfr) { uint32_t c = blk->cfr ? blk->cfr * 2 : 64; pool_range *n = realloc(blk->fr, c * sizeof *n); if (!n) return; blk->fr = n; blk->cfr = c; }
        blk->fr[blk->nfr].off = off; blk->fr[blk->nfr].len = len; blk->nfr++;
    }
    if (!blk->nlive) { blk->used = 0; blk->nfr = 0; }
}
static int vpool_on(void)
{
    static int on = -1;
    if (on < 0) { const char *e = getenv("NVMTL_SHARED_POOL_VRAM"); on = !(e && e[0] == '0');
        if (!on) nvlog("vk: small Shared buffers stay in the system-RAM pool (NVMTL_SHARED_POOL_VRAM=0)"); }
    return on && bar1_on() && !g_bar1_off;
}
static const char *pool_place_why(int vram)
{
    if (vram) return "VRAM through BAR1";
    if (!bar1_on()) return "system RAM BY DESIGN - Shared is system RAM on a discrete GPU (batch 56; NVMTL_SHARED_VRAM=1 opts in)";
    if (g_bar1_off) return "system RAM - BAR1 REFUSED a VRAM block for this process (see the REFUSED line above)";
    return "system RAM - this request never asked for VRAM (host_visible != 2)";
}
static int vpool_heap_create(size_t size, nvk_heap *out)
{
    static uint32_t bits;
    memset(out, 0, sizeof *out);
    if (!bits) {
        VkBufferCreateInfo bci = { VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO, NULL, 0, 4096, NVMTL_BUFFER_USAGE, VK_SHARING_MODE_EXCLUSIVE, 0, NULL };
        VkBuffer pb = VK_NULL_HANDLE;
        if (pvkCreateBuffer(g_dev, &bci, NULL, &pb) != VK_SUCCESS) return -1;
        VkMemoryRequirements mr; pvkGetBufferMemoryRequirements(g_dev, pb, &mr); pvkDestroyBuffer(g_dev, pb, NULL);
        bits = mr.memoryTypeBits; if (!bits) return -1;
    }
    int bt = bar1_memtype(bits, size); if (bt < 0) return -1;
    VkMemoryAllocateFlagsInfo bf = { VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_FLAGS_INFO, NULL, VK_MEMORY_ALLOCATE_DEVICE_ADDRESS_BIT, 0 };
    VkMemoryAllocateInfo bi = { VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO, &bf, size, (uint32_t)bt };
    VkDeviceMemory bm = VK_NULL_HANDLE; void *bp = NULL;
    VkResult r1 = pvkAllocateMemory(g_dev, &bi, NULL, &bm);
    VkResult r2 = r1 == VK_SUCCESS ? pvkMapMemory(g_dev, bm, 0, VK_WHOLE_SIZE, 0, &bp) : r1;
    if (r2 != VK_SUCCESS || !bp) {
        if (r1 == VK_SUCCESS && r2 == VK_SUCCESS) pvkUnmapMemory(g_dev, bm);
        if (bm) pvkFreeMemory(g_dev, bm, NULL);
        g_bar1_off = 1;
        nvlog("buffer pool: VRAM block REFUSED (alloc %d, map %d) at %zu BAR bytes - small Shared buffers take system RAM for this process", r1, r2, g_bar1_bytes);
        return -1; }
    out->mem = bm; out->map = bp; out->size = size; out->memtype = (uint32_t)bt; out->host_visible = 1; out->ab = NVMTL_AB_POOL + 1;
    g_alloc_bytes += size; ab_move(NVMTL_AB_POOL, size, 0); g_bar1_bytes += size;
    return 0;
}
static int pool_buffer_create_in(int vram, size_t size, nvk_buffer *out)
{
    size_t al = pool_align(), len = (size + al - 1) / al * al; if (!len) len = al;
    pthread_mutex_lock(&g_pool_lock);
    pool_block **head = vram ? &g_vpool : &g_pool;
    pool_block *blk = *head; size_t off = 0; int got = 0;
    for (; blk; blk = blk->next) if (pool_block_take(blk, len, &off)) { got = 1; break; }
    if (!got) {
        pool_block *nb = calloc(1, sizeof *nb);
        if (!nb || (vram ? vpool_heap_create(NVMTL_VPOOL_BLOCK, &nb->heap) : nvmtl_vk_heap_create(NVMTL_POOL_BLOCK, 1, &nb->heap))) { free(nb); pthread_mutex_unlock(&g_pool_lock); return -1; }
        if (!vram) { ab_move(NVMTL_AB_HEAP, 0, nb->heap.size); ab_move(NVMTL_AB_POOL, nb->heap.size, 0); nb->heap.ab = NVMTL_AB_POOL + 1; }
        nb->vram = vram; nb->next = *head; *head = nb; g_pool_blocks++; if (vram) g_vpool_blocks++;
        nvlog("buffer pool: block #%llu mapped (%zu MiB, %s; %llu VRAM blocks, memory type %u); %llu pooled buffers live in %llu bytes of ranges",
              (unsigned long long)g_pool_blocks, nb->heap.size >> 20, pool_place_why(vram), (unsigned long long)g_vpool_blocks,
              nb->heap.memtype, (unsigned long long)g_pool_live, (unsigned long long)g_pool_bytes);
        blk = nb; if (!pool_block_take(blk, len, &off)) { pthread_mutex_unlock(&g_pool_lock); return -1; }
    }
    blk->nlive++; g_pool_live++; g_pool_bytes += len;
    pthread_mutex_unlock(&g_pool_lock);
    nvk_buffer pb; memset(&pb, 0, sizeof pb);
    if (nvmtl_vk_buffer_create_placed(size, &blk->heap, off, &pb)) {
        pthread_mutex_lock(&g_pool_lock); blk->nlive--; g_pool_live--; g_pool_bytes -= len; pool_block_give(blk, off, len); pthread_mutex_unlock(&g_pool_lock);
        return -1;
    }
    *out = pb; out->pool = blk; out->poff = off; out->alloc = len; out->size = size;
    if (!out->map && blk->heap.map) out->map = (uint8_t *)blk->heap.map + off;
    if ((g_buf_made & 0xFFF) == 0) nvlog("buffer census: %llu made, %llu gone, %llu live, %zu bytes allocated; pool %llu blocks, %llu pooled live, %llu bytes in ranges",
        (unsigned long long)g_buf_made, (unsigned long long)g_buf_gone, (unsigned long long)(g_buf_made - g_buf_gone), g_alloc_bytes,
        (unsigned long long)g_pool_blocks, (unsigned long long)g_pool_live, (unsigned long long)g_pool_bytes);
    return 0;
}
static int pool_buffer_create(size_t size, nvk_buffer *out) { return pool_buffer_create_in(0, size, out); }
static void pool_buffer_release(nvk_buffer *b)
{
    pool_block *blk = (pool_block *)b->pool; if (!blk) return;
    pthread_mutex_lock(&g_pool_lock);
    blk->nlive--; g_pool_live--; g_pool_bytes -= b->alloc;
    pool_block_give(blk, b->poff, b->alloc);
    if (!blk->nlive) {
        pool_block **head = blk->vram ? &g_vpool : &g_pool;
        uint32_t empties = 0; for (pool_block *p = *head; p; p = p->next) if (!p->nlive) empties++;
        if (empties > NVMTL_POOL_KEEP) {
            pool_block **pp = head; while (*pp && *pp != blk) pp = &(*pp)->next;
            if (*pp) { *pp = blk->next; const size_t hs = blk->heap.size; const int v = blk->vram;
                nvmtl_vk_heap_destroy(&blk->heap); free(blk->fr); free(blk); g_pool_blocks--;
                if (v) { g_vpool_blocks--; g_bar1_bytes -= hs; } }
        }
    }
    pthread_mutex_unlock(&g_pool_lock);
    b->pool = NULL;
}

int nvmtl_vk_image_placed_fits(const nvk_image *img, size_t len)
{
    if (g_state != 1 || !img || !img->img) return 0;
    VkMemoryRequirements mr; pvkGetImageMemoryRequirements(g_dev, (VkImage)img->img, &mr);
    if ((size_t)mr.size <= len) return 1;
    nvlog("vk: placed image %ux%u fmt %u needs %llu B but its range is %zu B - REFUSED (the size query answered for a different image)",
          img->w, img->h, img->fmt, (unsigned long long)mr.size, len);
    return 0;
}
static int nvmtl_vk_image_create_typed_placed_lifetime_body(uint32_t w, uint32_t h, uint32_t vkfmt, uint32_t bpp, int a8, uint32_t mips, int storage, uint32_t mtl_type, uint32_t layers, nvk_heap *heap, size_t offset, nvk_image *out);
int nvmtl_vk_image_create_typed_placed(uint32_t w, uint32_t h, uint32_t vkfmt, uint32_t bpp, int a8, uint32_t mips, int storage, uint32_t mtl_type, uint32_t layers, nvk_heap *heap, size_t offset, nvk_image *out)
{
    nvk_image pending = {0};
    int result = nvmtl_vk_image_create_typed_placed_lifetime_body(w, h, vkfmt, bpp, a8, mips, storage, mtl_type, layers, heap, offset, &pending);
    if (result) { nvmtl_failed_image(&pending); memset(out, 0, sizeof *out); }
    else { nvmtl_commit_image(&pending); *out = pending; }
    return result;
}
static int nvmtl_vk_image_create_typed_placed_lifetime_body(uint32_t w, uint32_t h, uint32_t vkfmt, uint32_t bpp, int a8, uint32_t mips, int storage, uint32_t mtl_type, uint32_t layers, nvk_heap *heap, size_t offset, nvk_image *out)
{
    if (!layers || (mtl_type < 2 && h != 1) || mtl_type == 4 || mtl_type > 7
        || ((mtl_type == 0 || mtl_type == 2) && layers != 1) || (mtl_type == 5 && layers != 6) || (mtl_type == 6 && layers % 6)) {
        nvlog("image_create: textureType %u with %u layer(s) is not carried", mtl_type, layers); return -1; }
    if (nvmtl_vk_init() || !heap || !heap->mem) return -1;
    if (!mips) mips = 1;
    VkFormat fmt = (VkFormat)vkfmt;
    storage = storage && !a8 && nvmtl_vk_format_is_storage(vkfmt);
    memset(out, 0, sizeof *out); out->w = w; out->h = h; out->mips = mips; out->fmt = vkfmt; out->bpp = bpp ? bpp : 4;
    out->storage = storage ? 1 : 0; out->mtl_type = mtl_type; out->layers = layers;
    { uint32_t bb = 0; if (nvmtl_vk_format_block(vkfmt, &out->bw, &out->bh, &bb)) { out->bpp = bb; out->storage = 0; storage = 0; } }
    VkImageCreateInfo ici = { VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO, NULL, (mtl_type == 5 || mtl_type == 6) ? VK_IMAGE_CREATE_CUBE_COMPATIBLE_BIT : 0, mtl_type == 7 ? VK_IMAGE_TYPE_3D : mtl_type < 2 ? VK_IMAGE_TYPE_1D : VK_IMAGE_TYPE_2D,
        fmt, { w, h, mtl_type == 7 ? layers : 1 }, mips, mtl_type == 7 ? 1 : layers, VK_SAMPLE_COUNT_1_BIT, VK_IMAGE_TILING_OPTIMAL,
        (out->bw > 1 ? 0 : VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT) | VK_IMAGE_USAGE_TRANSFER_SRC_BIT |
        VK_IMAGE_USAGE_TRANSFER_DST_BIT | VK_IMAGE_USAGE_SAMPLED_BIT | (storage ? VK_IMAGE_USAGE_STORAGE_BIT : 0),
        VK_SHARING_MODE_EXCLUSIVE, 0, NULL, VK_IMAGE_LAYOUT_UNDEFINED };
    nvmtl_vk_image_mutable(&ici, out);
    VKCK(nvmtl_opaque_CreateImage(g_dev, &ici, NULL, &out->img), "vkCreateImage(placed)");
    VkMemoryRequirements mr; pvkGetImageMemoryRequirements(g_dev, out->img, &mr);
    if (placed_ok(&mr, heap, offset, "placed image")) { pvkDestroyImage(g_dev, (VkImage)out->img, NULL); memset(out, 0, sizeof *out); return -1; }
    VKCK(pvkBindImageMemory(g_dev, out->img, (VkDeviceMemory)heap->mem, offset), "vkBindImageMemory(placed)");
    out->mem = heap->mem; out->placed = 1; out->alloc = 0;
    VkComponentMapping swz = a8 ? (VkComponentMapping){ VK_COMPONENT_SWIZZLE_ZERO, VK_COMPONENT_SWIZZLE_ZERO, VK_COMPONENT_SWIZZLE_ZERO, VK_COMPONENT_SWIZZLE_R }
                                : (VkComponentMapping){ 0, 0, 0, 0 };
    VkImageViewType viewType = mtl_type == 0 ? VK_IMAGE_VIEW_TYPE_1D : mtl_type == 1 ? VK_IMAGE_VIEW_TYPE_1D_ARRAY : mtl_type == 3 ? VK_IMAGE_VIEW_TYPE_2D_ARRAY
                             : mtl_type == 5 ? VK_IMAGE_VIEW_TYPE_CUBE : mtl_type == 6 ? VK_IMAGE_VIEW_TYPE_CUBE_ARRAY : mtl_type == 7 ? VK_IMAGE_VIEW_TYPE_3D : VK_IMAGE_VIEW_TYPE_2D;
    VkImageViewCreateInfo vci = { VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO, NULL, 0, out->img, viewType,
        fmt, swz, { VK_IMAGE_ASPECT_COLOR_BIT, 0, mips, 0, mtl_type == 7 ? 1 : layers } };
    VKCK(nvmtl_opaque_CreateImageView(g_dev, &vci, NULL, &out->view), "vkCreateImageView(placed)");

    return 0;
}
static int nvmtl_vk_depth_create_ex_placed_lifetime_body(uint32_t w, uint32_t h, uint32_t vkfmt, uint32_t aspect, nvk_heap *heap, size_t offset, nvk_image *out);
int nvmtl_vk_depth_create_ex_placed(uint32_t w, uint32_t h, uint32_t vkfmt, uint32_t aspect, nvk_heap *heap, size_t offset, nvk_image *out)
{ return nvmtl_vk_depth_create_placed_usage(w, h, vkfmt, aspect, heap, offset, 1, out); }
int nvmtl_vk_depth_create_placed_usage(uint32_t w, uint32_t h, uint32_t vkfmt, uint32_t aspect, nvk_heap *heap, size_t offset, int sampled,
                                       nvk_image *out)
{
    nvk_image pending = {0};
    pending.ds_sampled = sampled != 0;
    int result = nvmtl_vk_depth_create_ex_placed_lifetime_body(w, h, vkfmt, aspect, heap, offset, &pending);
    if (result) { nvmtl_failed_image(&pending); memset(out, 0, sizeof *out); }
    else { nvmtl_commit_image(&pending); *out = pending; }
    return result;
}
static int nvmtl_vk_depth_create_ex_placed_lifetime_body(uint32_t w, uint32_t h, uint32_t vkfmt, uint32_t aspect, nvk_heap *heap, size_t offset, nvk_image *out)
{
    if (nvmtl_vk_init() || !heap || !heap->mem) return -1;
    const uint32_t sampled = out->ds_sampled;
    memset(out, 0, sizeof *out); out->w = w; out->h = h; out->fmt = vkfmt; out->bpp = 4; out->mtl_type = 2; out->layers = 1;
    out->ds_sampled = sampled;
    VkImageCreateInfo ici = { VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO, NULL, 0, VK_IMAGE_TYPE_2D,
        (VkFormat)vkfmt, { w, h, 1 }, 1, 1, VK_SAMPLE_COUNT_1_BIT, VK_IMAGE_TILING_OPTIMAL,
        nvmtl_depth_usage(sampled), VK_SHARING_MODE_EXCLUSIVE, 0, NULL, VK_IMAGE_LAYOUT_UNDEFINED };
    VKCK(nvmtl_opaque_CreateImage(g_dev, &ici, NULL, &out->img), "vkCreateImage(placed depth)");
    out->usage = (uint32_t)ici.usage;
    VkMemoryRequirements mr; pvkGetImageMemoryRequirements(g_dev, out->img, &mr);
    if (placed_ok(&mr, heap, offset, "placed depth image")) { pvkDestroyImage(g_dev, (VkImage)out->img, NULL); memset(out, 0, sizeof *out); return -1; }
    VKCK(pvkBindImageMemory(g_dev, out->img, (VkDeviceMemory)heap->mem, offset), "vkBindImageMemory(placed depth)");
    out->mem = heap->mem; out->placed = 1; out->alloc = 0;
    VkImageViewCreateInfo vci = { VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO, NULL, 0, out->img, VK_IMAGE_VIEW_TYPE_2D,
        (VkFormat)vkfmt, { 0 }, { (VkImageAspectFlags)aspect, 0, 1, 0, 1 } };
    VKCK(nvmtl_opaque_CreateImageView(g_dev, &vci, NULL, &out->view), "vkCreateImageView(placed depth)");
    return 0;
}
int nvmtl_vk_buffer_size_align(size_t size, size_t *out_size, size_t *out_align)
{
    if (nvmtl_vk_init()) return -1;
    VkBufferCreateInfo bci = { VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO, NULL, 0, size ? size : 1, NVMTL_BUFFER_USAGE, VK_SHARING_MODE_EXCLUSIVE, 0, NULL };
    VkBuffer b = VK_NULL_HANDLE;
    VKCK(pvkCreateBuffer(g_dev, &bci, NULL, &b), "vkCreateBuffer(size query)");
    VkMemoryRequirements mr; pvkGetBufferMemoryRequirements(g_dev, b, &mr); pvkDestroyBuffer(g_dev, b, NULL);
    *out_size = (size_t)mr.size; *out_align = (size_t)(mr.alignment ? mr.alignment : 256);
    return 0;
}
static int nvmtl_vk_image_size_align_uncached(uint32_t w, uint32_t h, uint32_t vkfmt, uint32_t mips, uint32_t mtl_type, uint32_t layers, int depth_attachment, int storage, size_t *out_size, size_t *out_align)
{
    if (nvmtl_vk_init()) return -1;
    if (!mips) mips = 1;
    if (!layers) layers = 1;
    uint32_t qbw = 1, qbh = 1, qbb = 0; int compressed = nvmtl_vk_format_block(vkfmt, &qbw, &qbh, &qbb);
    storage = storage && !depth_attachment && !compressed && nvmtl_vk_format_is_storage(vkfmt);
    VkImageCreateInfo ici = { VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO, NULL, (!depth_attachment && (mtl_type == 5 || mtl_type == 6)) ? VK_IMAGE_CREATE_CUBE_COMPATIBLE_BIT : 0, (!depth_attachment && mtl_type == 7) ? VK_IMAGE_TYPE_3D : (!depth_attachment && mtl_type < 2) ? VK_IMAGE_TYPE_1D : VK_IMAGE_TYPE_2D,
        (VkFormat)vkfmt, { w, h, (!depth_attachment && mtl_type == 7) ? layers : 1 }, depth_attachment ? 1 : mips, (depth_attachment || mtl_type == 7) ? 1 : layers, VK_SAMPLE_COUNT_1_BIT, VK_IMAGE_TILING_OPTIMAL,
        depth_attachment ? NVMTL_DEPTH_USAGE
                         : ((compressed ? 0 : VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT) | VK_IMAGE_USAGE_TRANSFER_SRC_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT |
                            VK_IMAGE_USAGE_SAMPLED_BIT | (storage ? VK_IMAGE_USAGE_STORAGE_BIT : 0)),
        VK_SHARING_MODE_EXCLUSIVE, 0, NULL, VK_IMAGE_LAYOUT_UNDEFINED };
    VkImage im = VK_NULL_HANDLE;
    if (!depth_attachment) ici.flags |= VK_IMAGE_CREATE_MUTABLE_FORMAT_BIT;
    if (!depth_attachment && nvmtl_vk_cube_compat(mtl_type, w, h, layers))
        ici.flags |= VK_IMAGE_CREATE_CUBE_COMPATIBLE_BIT;
    if (!depth_attachment && ici.imageType == VK_IMAGE_TYPE_3D && (ici.usage & VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT)
        && nvmtl_vk_3d_slice_ok(ici.format, ici.usage))
        ici.flags |= VK_IMAGE_CREATE_2D_ARRAY_COMPATIBLE_BIT;
    VKCK(nvmtl_typed_CreateImage(g_dev, &ici, NULL, &im), "vkCreateImage(size query)");
    VkMemoryRequirements mr; pvkGetImageMemoryRequirements(g_dev, im, &mr); pvkDestroyImage(g_dev, im, NULL);
    if (depth_attachment) {   /* #124: an unsampled depth image keeps HiZ, a sampled one has none: report the larger */
        ici.usage = nvmtl_depth_usage(0); im = VK_NULL_HANDLE;
        VKCK(nvmtl_typed_CreateImage(g_dev, &ici, NULL, &im), "vkCreateImage(size query)");
        VkMemoryRequirements m2; pvkGetImageMemoryRequirements(g_dev, im, &m2); pvkDestroyImage(g_dev, im, NULL);
        if (m2.size > mr.size) mr.size = m2.size;
        if (m2.alignment > mr.alignment) mr.alignment = m2.alignment;
    }
    *out_size = (size_t)mr.size; *out_align = (size_t)(mr.alignment ? mr.alignment : 256);
    return 0;
}

typedef struct {
    VkDevice dev;
    uint32_t key[8];
    size_t size, align;
    int valid;
} nvmtl_sizequery_entry;
static nvmtl_sizequery_entry nvmtl_sizequeries[256];
static unsigned nvmtl_sizequery_next;
static pthread_mutex_t nvmtl_sizequery_lock = PTHREAD_MUTEX_INITIALIZER;
static _Atomic unsigned long g_sq_hit, g_sq_miss;
int nvmtl_vk_image_size_align(uint32_t w, uint32_t h, uint32_t vkfmt, uint32_t mips, uint32_t mtl_type, uint32_t layers, int depth_attachment, int storage, size_t *out_size, size_t *out_align)
{
    if (nvmtl_vk_init()) return -1;
    const uint32_t key[8] = {w, h, vkfmt, mips, mtl_type, layers,
                            (uint32_t)depth_attachment, (uint32_t)storage};
    const char *disable = getenv("NVMTL_NO_SIZEQUERY_CACHE");
    const int enabled = !(disable && disable[0] && disable[0] != '0');
    if (enabled) {
        pthread_mutex_lock(&nvmtl_sizequery_lock);
        for (unsigned i = 0; i < 256; ++i) {
            const nvmtl_sizequery_entry *e = &nvmtl_sizequeries[i];
            if (e->valid && e->dev == g_dev && !memcmp(e->key, key, sizeof key)) {
                *out_size = e->size; *out_align = e->align;
                pthread_mutex_unlock(&nvmtl_sizequery_lock);
                unsigned long hn = ++g_sq_hit;
                if (!(hn & (hn - 1))) nvlog("sizequery: HIT %ux%u fmt %u -> %zu/%zu [%lu hit, %lu miss]", w, h, vkfmt, *out_size, *out_align, hn, (unsigned long)g_sq_miss);
                return 0;
            }
        }
        pthread_mutex_unlock(&nvmtl_sizequery_lock);
    }
    const int rc = nvmtl_vk_image_size_align_uncached(w, h, vkfmt, mips, mtl_type,
                      layers, depth_attachment, storage, out_size, out_align);
    unsigned long mn = ++g_sq_miss;
    if (!(mn & (mn - 1))) nvlog("sizequery: %s %ux%u fmt %u rc %d [%lu hit, %lu miss]", enabled ? "miss" : "OFF", w, h, vkfmt, rc, (unsigned long)g_sq_hit, mn);
    if (!rc && enabled) {
        pthread_mutex_lock(&nvmtl_sizequery_lock);
        nvmtl_sizequery_entry *e = &nvmtl_sizequeries[nvmtl_sizequery_next++ % 256];
        e->dev = g_dev; memcpy(e->key, key, sizeof key);
        e->size = *out_size; e->align = *out_align; e->valid = 1;
        pthread_mutex_unlock(&nvmtl_sizequery_lock);
    }
    return rc;
}

/* Texture-to-texture copy with a depth range. A 3D image keeps its depth in ->layers; a Metal copy into or out of a 3D texture names
   the plane with origin.z and the plane count with size.depth (slice must be 0). WAS: z and depth were dropped, so every plane of a
   3D destination landed on plane 0 (Factorio builds its night colour-grading LUT, a 16x16x16 3D texture, from sixteen 16x16 copies). */
int nvmtl_vk_cmd_copy_image_sub3(nvk_cmdbuf *c, nvk_image *src, uint32_t sl, uint32_t ss, uint32_t sx, uint32_t sy, uint32_t sz,
                                 nvk_image *dst, uint32_t dl, uint32_t ds, uint32_t dx, uint32_t dy, uint32_t dz,
                                 uint32_t w, uint32_t h, uint32_t depth)
{
    nvmtl_vk_tex_park_use(c, src); nvmtl_vk_tex_park_use(c, dst);   /* R6 */
    if (!depth) depth = 1;
    const int s3 = src && src->mtl_type == 7, d3 = dst && dst->mtl_type == 7;
    if (!c || !src || !dst || !w || !h || src->fmt != dst->fmt
        || (src->samples ? src->samples : 1) != (dst->samples ? dst->samples : 1)
        || ss >= (src->layers ? src->layers : 1) || ds >= (dst->layers ? dst->layers : 1)
        || sl >= (src->mips ? src->mips : 1) || dl >= (dst->mips ? dst->mips : 1)) {
        nvlog("copy_image_sub: incompatible format/sample count or invalid subresource");
        return -1;
    }
    const uint32_t sw = nvmtl_lvl(src->w, sl), sh = nvmtl_lvl(src->h, sl);
    const uint32_t dw = nvmtl_lvl(dst->w, dl), dh = nvmtl_lvl(dst->h, dl);
    if (sx > sw || w > sw - sx || sy > sh || h > sh - sy
        || dx > dw || w > dw - dx || dy > dh || h > dh - dy) {
        nvlog("copy_image_sub: region outside selected mip extent");
        return -1;
    }
    {   /* planes: a 3D image has nvmtl_lvl(layers, level) of them; a 2D image only plane 0 */
        const uint32_t sd = s3 ? nvmtl_lvl(src->layers ? src->layers : 1, sl) : 1u, dd = d3 ? nvmtl_lvl(dst->layers ? dst->layers : 1, dl) : 1u;
        if ((s3 ? (sz > sd || depth > sd - sz) : (sz != 0 || (!d3 && depth != 1)))
            || (d3 ? (dz > dd || depth > dd - dz) : (dz != 0 || (!s3 && depth != 1)))) {
            nvlog("copy_image_sub: depth range z %u/%u +%u is outside the 3D extent (%u / %u planes)", sz, dz, depth, sd, dd);
            return -1;
        }
    }

    const VkImageAspectFlags aspects = nvmtl_barrier_aspect(src);
    VkImageCopy regions[2]; uint32_t count = 0;
    for (VkImageAspectFlags aspect = VK_IMAGE_ASPECT_COLOR_BIT;
         aspect <= VK_IMAGE_ASPECT_STENCIL_BIT; aspect <<= 1) {
        if (!(aspects & aspect)) continue;
        /* Vulkan: a 3D image uses base layer 0 / layer count 1 and offset.z; a 2D side of a 2D<->3D copy carries the plane count as its layerCount */
        regions[count++] = (VkImageCopy){ { aspect, sl, s3 ? 0u : ss, s3 ? 1u : (d3 ? depth : 1u) }, { (int32_t)sx, (int32_t)sy, s3 ? (int32_t)sz : 0 },
                                         { aspect, dl, d3 ? 0u : ds, d3 ? 1u : (s3 ? depth : 1u) }, { (int32_t)dx, (int32_t)dy, d3 ? (int32_t)dz : 0 },
                                         { w, h, depth } };
    }
    nvmtl_vk_cmd_barrier(c);
    img_to(c, src, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, VK_ACCESS_MEMORY_WRITE_BIT | VK_ACCESS_MEMORY_READ_BIT, VK_ACCESS_TRANSFER_READ_BIT,
           VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT);
    img_to(c, dst, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_ACCESS_MEMORY_WRITE_BIT | VK_ACCESS_MEMORY_READ_BIT, VK_ACCESS_TRANSFER_WRITE_BIT,
           VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT);
    pvkCmdCopyImage(c->cb, (VkImage)src->img, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
                   (VkImage)dst->img, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, count, regions);
    img_to(c, dst, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL, VK_ACCESS_TRANSFER_WRITE_BIT, VK_ACCESS_SHADER_READ_BIT,
           VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT);
    nvmtl_vk_cmd_barrier(c);
    return 0;
}
int nvmtl_vk_cmd_copy_image_sub(nvk_cmdbuf *c, nvk_image *src, uint32_t sl, uint32_t ss, uint32_t sx, uint32_t sy,
                                nvk_image *dst, uint32_t dl, uint32_t ds, uint32_t dx, uint32_t dy, uint32_t w, uint32_t h)
{
    nvmtl_vk_tex_park_use(c, src); nvmtl_vk_tex_park_use(c, dst);   /* R6 */
    return nvmtl_vk_cmd_copy_image_sub3(c, src, sl, ss, sx, sy, 0, dst, dl, ds, dx, dy, 0, w, h, 1);
}
int nvmtl_vk_image_view_create_range(nvk_image *img, uint32_t vkfmt, int a8, uint32_t baseLevel, uint32_t levelCount,
                                     uint32_t baseLayer, uint32_t layerCount, uint32_t mtl_view_type, void **out_view)
{
    nvk_image format_image = {.fmt = vkfmt};
    return nvmtl_vk_image_view_create_range_aspect(img, vkfmt, a8, nvmtl_copy_aspect(&format_image), baseLevel, levelCount, baseLayer, layerCount, mtl_view_type, out_view);
}
int nvmtl_vk_image_view_create_range_aspect(nvk_image *img, uint32_t vkfmt, int a8, uint32_t aspect, uint32_t baseLevel, uint32_t levelCount,
                                     uint32_t baseLayer, uint32_t layerCount, uint32_t mtl_view_type, void **out_view)
{
    if (!img || !out_view || nvmtl_vk_init()) return -1;
    nvk_image format_image = {.fmt = vkfmt};
    if (!aspect || (aspect & ~nvmtl_barrier_aspect(&format_image))) return -1;
    const uint32_t mips = img->mips ? img->mips : 1, layers = img->layers ? img->layers : 1;
    if (baseLevel >= mips || baseLayer >= layers) return -1;
    if (!levelCount) levelCount = mips - baseLevel;
    if (!layerCount) layerCount = layers - baseLayer;
    if (levelCount > mips - baseLevel) { nvlog("image_view_create(range): levels [%u,%u) is outside the %u level(s)", baseLevel, baseLevel + levelCount, mips); return -1; }
    if (layerCount > layers - baseLayer) { nvlog("image_view_create(range): slices [%u,%u) is outside the %u slice(s)", baseLayer, baseLayer + layerCount, layers); return -1; }
    VkImageViewType vt;
    switch (mtl_view_type) {
        case 0: vt = VK_IMAGE_VIEW_TYPE_1D; break;
        case 1: vt = VK_IMAGE_VIEW_TYPE_1D_ARRAY; break;
        case 2: vt = VK_IMAGE_VIEW_TYPE_2D; if (layerCount != 1) { nvlog("image_view_create(range): a 2D view of %u slices", layerCount); return -1; } break;
        case 3: vt = VK_IMAGE_VIEW_TYPE_2D_ARRAY; break;
        case 4: vt = VK_IMAGE_VIEW_TYPE_2D; if ((img->mtl_type != 4 && img->mtl_type != 8) || layerCount != 1 || baseLevel != 0 || levelCount != 1) { nvlog("image_view_create(range): a multisample view of a %u-typed image / %u slices", img->mtl_type, layerCount); return -1; } break;
        case 8: vt = VK_IMAGE_VIEW_TYPE_2D_ARRAY; if (img->mtl_type != 8 || baseLevel != 0 || levelCount != 1) return -1; break;
        case 5: vt = VK_IMAGE_VIEW_TYPE_CUBE; if (layerCount != 6) { nvlog("image_view_create(range): a cube view of %u slices", layerCount); return -1; } break;
        case 6: vt = VK_IMAGE_VIEW_TYPE_CUBE_ARRAY; if (layerCount % 6) { nvlog("image_view_create(range): a cube-array view of %u slices", layerCount); return -1; } break;
        case 7: vt = VK_IMAGE_VIEW_TYPE_3D; if (img->mtl_type != 7) { nvlog("image_view_create(range): a 3D view of a non-3D image"); return -1; } layerCount = 1; break;
        default: nvlog("image_view_create(range): view textureType %u is not carried", mtl_view_type); return -1;
    }
    VkComponentMapping swz = a8 ? (VkComponentMapping){ VK_COMPONENT_SWIZZLE_ZERO, VK_COMPONENT_SWIZZLE_ZERO, VK_COMPONENT_SWIZZLE_ZERO, VK_COMPONENT_SWIZZLE_R }
                                : (VkComponentMapping){ 0, 0, 0, 0 };
    VkImageViewCreateInfo vci = { VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO, NULL, 0, (VkImage)img->img, vt, (VkFormat)vkfmt, swz,
        { (VkImageAspectFlags)aspect, baseLevel, levelCount, baseLayer, layerCount } };
    VkImageViewUsageCreateInfo uci;
    int vg = nvmtl_vk_view_guard(img, vkfmt, a8, vci.viewType, vci.subresourceRange.levelCount, &uci, "image_view_create(range)");
    if (vg < 0) return -1;
    if (vg > 0) vci.pNext = &uci;
    VkImageView v = VK_NULL_HANDLE;
    VKCK(pvkCreateImageView(g_dev, &vci, NULL, &v), "vkCreateImageView(range)");
    *out_view = v;
    return 0;
}

static void nvmtl_destroy_pipe_once(VkPipeline *seen, uint32_t *nseen, uint32_t cap, VkPipeline h)
{
    if (!h) return;
    for (uint32_t i = 0; i < *nseen; i++) if (seen[i] == h) return;
    if (*nseen < cap) seen[(*nseen)++] = h;
    pvkDestroyPipeline(g_dev, h, NULL);
}
void nvmtl_vk_pipeline_destroy(nvk_pipeline *p)
{
    if (!p || !g_dev) return;
    if (p->bsn) { CFRelease(p->bsn); p->bsn = NULL; }
    VkPipeline seen[64]; uint32_t nseen = 0;
    pthread_mutex_lock(&g_var_lock);
    for (uint32_t i = 0; i < p->nvar; i++) nvmtl_destroy_pipe_once(seen, &nseen, 64, (VkPipeline)p->var[i].pipe);
    free(p->var); p->var = NULL; p->nvar = p->capvar = 0;
    pthread_mutex_unlock(&g_var_lock);
    nvmtl_destroy_pipe_once(seen, &nseen, 64, (VkPipeline)p->pipe);
    pthread_mutex_lock(&g_ag_lock);
    nvk_pipeline *safe = (nvk_pipeline *)p->ag_safe; p->ag_safe = NULL;
    pthread_mutex_unlock(&g_ag_lock);
    if (safe) { nvmtl_vk_pipeline_destroy(safe); free(safe); }
    pthread_mutex_lock(&g_rpv_lock);
    for (uint32_t i = 1; i < 4; i++) if (p->rpv[i] && p->rpv[i] != p->rp) pvkDestroyRenderPass(g_dev, (VkRenderPass)p->rpv[i], NULL);
    for (uint32_t i = 0; i < p->nrpx; i++) if (p->rpx[i] && p->rpx[i] != p->rp) pvkDestroyRenderPass(g_dev, (VkRenderPass)p->rpx[i], NULL);
    free(p->rpx); free(p->rpxk); p->rpx = NULL; p->rpxk = NULL; p->nrpx = p->crpx = 0;
    if (p->shape_identity) {
        uint32_t w = 0;
        for (uint32_t i = 0; i < g_nsrp; i++) {
            if (g_srp[i].identity == p->shape_identity) { if (g_srp[i].rp) pvkDestroyRenderPass(g_dev, (VkRenderPass)g_srp[i].rp, NULL); }
            else g_srp[w++] = g_srp[i];
        }
        g_nsrp = w;
    }
    pthread_mutex_unlock(&g_rpv_lock);
    if (p->rp) pvkDestroyRenderPass(g_dev, (VkRenderPass)p->rp, NULL);
    if (p->mod) pvkDestroyShaderModule(g_dev, (VkShaderModule)p->mod, NULL);
    if (p->layout) pvkDestroyPipelineLayout(g_dev, (VkPipelineLayout)p->layout, NULL);
    free(p->ag_src);
    memset(p, 0, sizeof *p);
    static _Atomic unsigned long long freed;
    const unsigned long long k = atomic_fetch_add(&freed, 1) + 1;
    if (!(k & (k - 1))) nvlog("psofree: %llu pipeline state(s) freed after their last command buffer completed", k);
}
