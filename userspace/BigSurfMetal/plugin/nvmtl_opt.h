#ifndef NVMTL_OPT_H
#define NVMTL_OPT_H
#include <stdint.h>
#include <stdlib.h>
#include "nvmtl_early.h"

// #123 optimisations, each behind one bit of bigsurf-metal-opt=N (a whole kern.bootargs token, decimal or 0x hex);
// NVMTL_OPT=N overrides it for one process. Read once at Vulkan init, beside bigsurf-metal-early, and logged there.
// Absent, malformed or naming an unknown bit = 0: every path below runs as in kit 021 (543a016).
//   0x01 framebuffers cached per render-pass shape, views and extent (228c519, nvmtl_fb_cache.h); attachment views
//        other than an image's own kept with the image, so level, slice and format-view passes hit (nvmtl_aview.h)
//   0x02 a Clear attachment larger than the render area cleared by a widened render pass, and the whole-image
//        clear's first barrier scope narrowed to the stages that touch colour images (228c519)
//   0x04 submit fences reset after their wait and reused (bfebd0f, nvmtl_fence_pool.h)
//   0x08 sampler pixel states kept in 16-slot arrays instead of an NSString-keyed dictionary (05baa8c)
//   0x10 setRenderPipelineState returns at once for the state already set in the pass and leaves the bind to the
//        next draw (7454c51)
//   0x20 commitAndWaitUntilSubmitted runs the scheduled handlers its own commit releases on its thread, through the
//        same order and completion queues with dispatch_sync, instead of waking another thread and waiting for it (#416)
//   0x40 a descriptor set costs only the slots its pipeline reads (#405 B1, nvmtl_vk.c): the set build walks the
//        mask's set bits, copies unchanged buffer slots, skips the #405 set_dup key unless NVMTL_ENC78_CENSUS is set;
//        a table writes its texture heap entries only for a stage that reads the heap and its self pointers once per
//        page slot; a draw whose sets and offsets equal the last bind sends no vkCmdBindDescriptorSets; set 0 is
//        visible to the vertex, tessellation and compute stages and set 1 to fragment and compute, so ANV re-emits
//        only the stage whose set changed (#667's shared empty set for a stage that reads nothing from its set is
//        off: on the Surface the menu and glass materials rendered plain white with it; bigsurf-metal-empty turns it on
//        per pipeline class, nvmtl_empty_set.h)
//   0x80 NIR-route textures read through the bindless heap (#405 B2): the plugin compiles NIR-route functions with
//        BSN_OPT_HEAP_TEXTURES (NVMTLShaderRoute.m), so sampled texture n is heap[table[2 * 32 + n]] and declares no
//        texture binding; such a stage keeps its set on a texture rebind. A texture bind whose view got no heap slot is
//        counted (heap_miss in BigSurfEncode), and nvmtl_vk_heap_textures() says the heap exists
//   0x100 the address table by push constant (#405 B3): NIR-route vertex and fragment functions are compiled with
//        BSN_OPT_TABLE_PUSH and read the table through its 8-byte device address at push-constant offset 168 (vertex)
//        or 160 (fragment) instead of the dynamic uniform buffer at binding 640; every graphics layout gets those push
//        ranges, a changed table is one vkCmdPushConstants of 8 bytes and leaves the sets and dynamic offsets bound
//   0x200 samplers through a sampler heap (#405 B4): the heap set gains binding 5, an update-after-bind array of the
//        4096 interned samplers at their interned index (0 the dummy); NIR-route functions are compiled with
//        BSN_OPT_HEAP_SAMPLERS and read sampler n as heap[table[2 * 32 + n] >> 32], so a sampler rebind changes only
//        the table; freed interned indices are reused only once all 4096 have been handed out
//   0x400 (#921, nvmtl_finish_rule.h) WindowServer only: CoreAnimation's throttle finish (-waitUntilCompleted from
//        CA::OGL::MetalContext::finish() < set_surface(CA::OGL::Surface*)) returns once the buffer is submitted, while
//        fewer than half of the submit-ahead cap (8 of 16) parts of other buffers are in flight; every other caller
//        waits for completion as before
//   0x800 (#922 SM2, nvmtl_tex_park.h) a parkable texture's memory is allocated in its size bucket (iris's
//        bucket_for_size), and a texture that misses the park takes the memory of a parked image of its bucket and
//        memory type instead of a new kernel allocation; the image made over it is cleared at its first use
//   0x1000 (#923 SM3 D2) NIR-route functions are compiled with BSN_OPT_FP_CONTRACT: an fadd, fsub or fmul is exact only
//        where its AIR fast-math flags forbid contraction or reassociation, so the backend fuses ffma as for SPIR-V
//   0x2000 (#923 SM3 D3) NIR-route functions are compiled with BSN_OPT_CONSTANT_REORDER: constant buffers are read
//        with load_global_constant (non-writeable, can-reorder), so uniform reads become block loads as for SPIR-V
//   0x4000 (#923 SM3 D1) NIR-route functions are compiled with BSN_OPT_FP16_MODE_ON_USE: only a shader with a 16-bit
//        float ALU operation carries the fp16 denorm-preserve controls (the cr0 write; MSL 8.6 keeps half denormals
//        from float-to-half conversion), every other shader runs the default mode as for SPIR-V
//   0x8000 (#892) a render pipeline's recorded pixel-sampler variants (sampvar/ records, a6232942) are built by its
//        creation, on the creating thread, before it returns, as ANV builds a pipeline's shaders in
//        vkCreateGraphicsPipelines and Metal in newRenderPipelineState; without it they are prebuilt on a utility
//        queue, which a draw issued at once after the creation outruns, so that draw builds the variant itself
enum {
    NVMTL_OPT_FB_CACHE = 0x01, NVMTL_OPT_WIDE_CLEAR = 0x02, NVMTL_OPT_FENCE_REUSE = 0x04,
    NVMTL_OPT_SAMPLER_ARRAYS = 0x08, NVMTL_OPT_PSO_SKIP = 0x10, NVMTL_OPT_SCHED_SYNC = 0x20, NVMTL_OPT_SET_LEAN = 0x40,
    NVMTL_OPT_HEAP_TEX = 0x80, NVMTL_OPT_TAB_PUSH = 0x100, NVMTL_OPT_SAMP_HEAP = 0x200, NVMTL_OPT_FINISH_THROTTLE = 0x400,
    NVMTL_OPT_MEM_BUCKET = 0x800, NVMTL_OPT_FP_CONTRACT = 0x1000,
    NVMTL_OPT_CONST_REORDER = 0x2000, NVMTL_OPT_FP16_MODE_ON_USE = 0x4000,
    NVMTL_OPT_SAMPVAR_AT_CREATE = 0x8000, NVMTL_OPT_ALL = 0xffff
};

// The mask a token value spells: decimal or 0x/0X hex digits up to the end of the token, no unknown bit; else 0.
static inline uint32_t nvmtl_opt_of(const char *v)
{
    if (!v || !*v || *v == ' ' || *v == '\t' || *v == '\n' || *v == '-' || *v == '+') return 0;
    char *end = NULL;
    const int hex = v[0] == '0' && (v[1] == 'x' || v[1] == 'X');
    if (hex && !((v[2] >= '0' && v[2] <= '9') || (v[2] >= 'a' && v[2] <= 'f') || (v[2] >= 'A' && v[2] <= 'F'))) return 0;
    const unsigned long m = strtoul(v, &end, hex ? 16 : 10);
    if (end == v || !(*end == 0 || *end == ' ' || *end == '\t' || *end == '\n')) return 0;
    return m & ~(unsigned long)NVMTL_OPT_ALL ? 0u : (uint32_t)m;
}
// boot_args: kern.bootargs (NULL when unreadable); env: NVMTL_OPT (NULL when unset), which wins when set.
static inline uint32_t nvmtl_opt_decide(const char *boot_args, const char *env)
{
    return env ? nvmtl_opt_of(env) : nvmtl_opt_of(nvmtl_early_boot_value(boot_args, "bigsurf-metal-opt="));
}
#endif
