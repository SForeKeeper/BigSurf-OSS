/*
 * NullMoth NVIDIA driver for macOS
 * Copyright (c) 2026 NullMoth Systems.
 * SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
 */

#pragma once
#include <stdint.h>
#include <stddef.h>
#include <time.h>
#include "nvmtl_early.h"
#include "nvmtl_aview.h"
const char *nvmtl_image_ident(const void *addr, char *out, size_t n);
typedef struct { void *buf; void *mem; void *map; size_t size; size_t alloc; int placed; void *pool; size_t poff; int imported; int readonly; /* imported pages the task maps without write access (#676) */ int bar1; size_t moff; int sparse, sysmem; int mtype1; /* memory type + 1 of mem, or 0 when unknown (sparse) */ uint32_t ab; /* NVMTL_AB_* bucket + 1, 0 = Private (#117) */
                 uint64_t va; void *va_buf; /* #971: buf's device address, read once (nvmtl_vk_buffer_address); valid while va_buf == buf */ } nvk_buffer;
#include "nvmtl_sample_positions.h"
#include "nvmtl_dyn_state.h"
typedef struct { void *img; void *mem; void *view; uint32_t w, h; size_t alloc; uint32_t layout; uint32_t mips; uint32_t fmt, bpp; uint32_t storage, mtl_type, layers; int placed; uint32_t bw, bh; uint32_t samples; uint32_t sysmem; uint32_t vkflags, usage;  uint32_t vpair;  uint64_t up_token;
                 uint32_t park_dirty;   /* taken from the texture park; its first use clears it (R6) */
                 uint32_t mtype1;   /* #922 SM2: memory type + 1 of memory that is one size bucket (alloc), else 0 */
                 uint32_t ab;   /* NVMTL_AB_* bucket + 1 of its memory, 0 = Private texture (#117) */
                 uint32_t ds_sampled;   /* depth/stencil a shader may sample (Metal ShaderRead or Unknown): its pass
                    ends in SHADER_READ_ONLY_OPTIMAL, so ANV resolves HiZ into the surface the sampler reads (#124) */
                 nvmtl_aview_set aviews;   /* attachment views other than `view`, kept with the image (#123, nvmtl_aview.h) */
               } nvk_image;
#define NVMTL_TEX_PARK_ITEM nvk_image
#include "nvmtl_tex_park.h"
#define NVMTL_NVAR 16
#define NVMTL_NVAR_MAX 4096
#define NVMTL_NCOL 8
#define NVMTL_RPX_MAX  1020
#define NVMTL_RPX_GROW 4
#define NVMTL_LOAD_COLOUR(i) ((i) ? (1u << ((i) + 2)) : 1u)
#define NVMTL_LOAD_DEPTH 2u
#define NVMTL_LOAD_STENCIL 4u
#define NVMTL_LOAD_ALL 0x3ffu
typedef struct { void *rp; void *pipe; void *layout; int has_depth; uint32_t dfmt; uint32_t stex_hi[2];
    void *rpv[4]; uint32_t cfmt;
    void *mod; uint32_t nvar, capvar; struct nvmtl_cvar { uint32_t l[3]; void *pipe; } *var;
    uint32_t vin_mask;
    uint32_t samples;
    uint32_t tess, tess_n, tess_cpidx, tess_nvb, tess_vb[8];
    uint32_t ncol, cfmts[NVMTL_NCOL], has_stencil, rmask;
    void **rpx; uint32_t *rpxk, nrpx, crpx;
    uint32_t vin_dyn, vin_stride[32];
    uint64_t bmask[4]; uint32_t bmask_ok;
    uint32_t heapr[2], lcompat;   /* #405 B1: stage reads the bindless heap (set 2); layout compatibility class, 0 unknown */
    uint64_t gmask[2][4]; uint32_t gmask_ok;
    uint32_t ag_mask, ag_req; void *ag_src; size_t ag_srcn; void *ag_safe;
    uint64_t shape_identity;
    uint32_t lin;
    uint64_t tbm[2][4]; uint32_t tbany;
    void *bsn; uint32_t bsn_safe;   /* NIR route (#105 N6.3): the kernel's compile context (retained), its SAFE flag */
    uint32_t tpush[2];   /* #405 B3 (0x100): the vertex / fragment container reads the address table by push constant */
    uint32_t esrc;       /* #667: bit 0 the vertex stage, bit 1 the fragment stage is a container (render pipelines) */
    uint8_t bound_constant_variant;   /* 0 none, 1 original in a pair, 2 bound-descriptor variant */
    uint32_t ecls[2];    /* #667: each stage's empty-set class (nvmtl_empty_set.h), 0 not capable or not tagged */
    char crumb_fn[48];   /* #731: the function name a job-timeout capture shows (nvmtl_vk_pipeline_name) */
} nvk_pipeline;
void nvmtl_vk_pipeline_destroy(nvk_pipeline *p);
/* #731: name p for the job-timeout breadcrumb: "a", or "a/b" for a render pipeline's vertex/fragment functions */
void nvmtl_vk_pipeline_name(nvk_pipeline *p, const char *a, const char *b);
/* #667: classify a render pipeline's stages for the empty stage set once it is made; linked: it links visible
   functions; names for the log (any may be NULL). Logs the first 4 capable pipelines of each class. */
void nvmtl_vk_pipeline_empty_tag(nvk_pipeline *p, int linked, const char *label, const char *vname, const char *fname);
/* #667: the empty-set class mask now (0 when the switch is off), and the per-class counters (NVMTL_EMPTY_CELLS each) */
uint32_t nvmtl_vk_empty_mask(void);
void nvmtl_vk_empty_counts(uint64_t elig[], uint64_t taken[]);
typedef struct { void *pool; nvk_buffer stage; } nvk_queue;
#include "nvmtl_sampler_desc.h"
typedef struct { void *s; int linear, repeat; float lod_min, lod_max; nvmtl_sampler_desc desc; int full_state;
                 uint32_t hslot; /* #405 B4 (0x200): the sampler's slot in the sampler heap (its interned index) */ } nvk_sampler;
typedef struct { void *pool, *set; unsigned lay; } nvk_setref;   /* lay: 1 = the fragment set layout (#405 B1) */
typedef struct {
    uint64_t gpu_tick, uptime_ns, uncertainty_ns;
    uint32_t valid_bits;
    double period_ns;
    unsigned valid;
} nvmtl_gpu_clock;
typedef struct {
    nvmtl_gpu_clock clock;
    uint64_t start_tick, end_tick, host_before_ns, host_after_ns;
    unsigned valid;
} nvmtl_gpu_interval;
void nvmtl_vk_clock_refresh(void);
int nvmtl_vk_interval_seconds(const nvmtl_gpu_interval *t, double *start, double *end);
// One compile-cache lookup (or compile) for the frame trace: layer, hit (1 hit, 0 miss, -1 no cache of its own),
// wall time and the first 8 bytes of the layer's key (zeros when the layer has none). Counts every event; records
// it in memory only inside the trace window. No file I/O, no formatting, no allocation.
// IC-0 (PLAN-icons): whole API calls, timed around the call: library loads (hit 1: the index served it), stitched
// libraries, the link stage (1 memo hit, 2 lk2 file hit, 0 a link), render and compute pipeline states, readbacks,
// waitUntilCompleted, command queue creation.
enum { NVMTL_CL_AIR, NVMTL_CL_SPV, NVMTL_CL_FC, NVMTL_CL_VARIANT, NVMTL_CL_SAMPLER, NVMTL_CL_REFL, NVMTL_CL_LINK,
       NVMTL_CL_ADDR, NVMTL_CL_PIPE, NVMTL_CL_LIB, NVMTL_CL_STITCH, NVMTL_CL_LSTAGE, NVMTL_CL_RPS, NVMTL_CL_CPS,
       NVMTL_CL_READ, NVMTL_CL_WAIT, NVMTL_CL_QUEUE, NVMTL_CL_COUNT };
// c0: the thread's CPU time (NVMTL_CPU_NS) when the ns interval began; the record carries the CPU time over it and
// the thread's QoS class (R1: a throttled compile thread waits, it does not compute).
#define NVMTL_CPU_NS() clock_gettime_nsec_np(CLOCK_THREAD_CPUTIME_ID)
void bs_trace_compile(unsigned layer, int hit, uint64_t ns, const uint8_t key[8], uint64_t c0);
// Records one whole-call layer when the scope ends, with name.hit as the caller sets it (default -1). A call of the
// same layer inside it (an options variant calling the plain one) records nothing: the outer call holds its time.
typedef struct { unsigned layer; int hit, outer; uint64_t t0, c0; } nvmtl_layer_scope;
static inline uint32_t *nvmtl_layer_active(void) { static __thread uint32_t active; return &active; }
// Whole-call timing belongs to the boot or explicit login recorder.
__attribute__((visibility("hidden"))) int nvmtl_layer_timing_on(void);
static inline nvmtl_layer_scope nvmtl_layer_scope_begin(unsigned layer) {
    if (!nvmtl_layer_timing_on()) return (nvmtl_layer_scope){0};
    uint32_t *a = nvmtl_layer_active(); const int outer = !(*a & (1u << layer)); *a |= 1u << layer;
    return (nvmtl_layer_scope){ layer, -1, outer, clock_gettime_nsec_np(CLOCK_MONOTONIC_RAW), NVMTL_CPU_NS() }; }
static inline void nvmtl_layer_scope_end(nvmtl_layer_scope *s) {
    if (!s->outer) return;
    *nvmtl_layer_active() &= ~(1u << s->layer);
    bs_trace_compile(s->layer, s->hit, clock_gettime_nsec_np(CLOCK_MONOTONIC_RAW) - s->t0, NULL, s->c0); }
#define NVMTL_LAYER(name, layer) __attribute__((cleanup(nvmtl_layer_scope_end))) nvmtl_layer_scope name = \
    nvmtl_layer_scope_begin(layer)

typedef struct { void *cb; void *fb; void *pool; void *dset[2]; void *depth_view; void *table;
                 void **fbs; unsigned nfb, capfb;
                 uint32_t clip_w, clip_h;   /* #123: the Metal render area when the Vulkan one was widened; 0 none */
                 nvk_setref *sets; unsigned nsets, capsets;
                 void *address_pages; unsigned address_count;
                 unsigned nobind, skipped;
                 unsigned set_taken, set_fail;   /* descriptor sets taken for draws, failed vkAllocateDescriptorSets calls */
                 unsigned set_recycled, set_writes, set_reuse, dcache_recycled; /* of set_taken: from retired sets;
                    descriptor writes; draws that kept the previous set; dcache holds retired sets */
                 void *dcache[32]; void *dcachepool; unsigned ndcache;
                 unsigned in_rp, occlusion_reset, coverage_pass; uint32_t wseq;
                 /* The fragment texture slots bound to an attachment of the open pass in the feedback-loop layout, one
                    bit per slot (nvmtl_feedback_slot_bind); zero outside a pass. A draw records the feedback-loop
                    barrier while any bit is set, and feedback_barriers counts those barriers. */
                 uint64_t coverage_feedback[2]; unsigned feedback_barriers;
                 unsigned direct_sass;   /* recorded a dispatch of compiled machine code: never reuse this pool */
                 void *occlusion_pages; uint32_t occlusion_count;
                 void *timing_pool; nvmtl_gpu_interval timing;
                 void *pt_pool; unsigned pt_n, pt_open; uint32_t pt_w[128], pt_h[128], pt_f[128]; uint32_t pt_fs[128][4];
                 unsigned pt_sample, pt_req;   /* #920: the pass timer samples this buffer (every 8th of WindowServer's);
                    a request (/tmp/nvmtl-passtime-request) armed one of its passes, so its BigSurfPass lines are written */
                 uint8_t pt_k[128];            /* #920: each timed pass's target backing, nvk_pass.backing */
                 uint8_t pt_load[128]; uint32_t pt_draws[128];   /* #990: colour 0's Metal load action and recorded draws */
                 uint32_t pt_aw[128], pt_ah[128];   /* #716: colour 0's attachment size at the pass's level (pt_w, pt_h are
                    the render area, which a Clear ignores: it writes the whole attachment); 0 without a colour attachment */
                 uint32_t pt_surface[128]; uint64_t pt_command; /* #923: join the target and command to presentation traces */
                 struct nvmtl_pt_use *pt_use;
                 void *counter_recording; unsigned counter_error;
                 nvmtl_sample_pattern sample_pattern;
                 void **rvs; unsigned nrv, caprv;
                 nvmtl_dyn_state dyn;       /* pipeline, topology, vertex buffers last sent (D4b DP7) */
                 uint32_t addr_dyn[2];      /* dynamic offsets of the bound sets' address tables (D4b DP3) */
                 unsigned park_clear_folded;   /* First-use zeros covered by this recording's colour clears. */
                 void *pclr; unsigned npclr, cappclr;   /* park images cleared in this buffer's pre-submit prologue (R6) */
                 void *probe; unsigned nprobe, capprobe, probe_from, probe_mark;   /* #123 early submit: nvmtl_early_probe[];
                    from: first not yet taken; mark: those that belong to early parts (compared at commit) */
                 void *setkeys; uint64_t setkey0; unsigned nsetkeys, set_dup;   /* #123 per-draw descriptors: keys of the sets
                    made (stage, pipeline masks, slot handles and offsets, table page); set_dup: new sets equal to an earlier one */
                 void *pass_ds[2];          /* the open pass's depth attachment and depth resolve target (#124) */
                 void *dcache1[32]; void *dcachepool1; unsigned ndcache1, dcache1_recycled;   /* #405 B1: the fragment
                    layout's batch, as dcache (bigsurf-metal-opt 0x40 only) */
                 unsigned slot_visits, set_copies, upd_calls, bind_calls, bind_skips; uint64_t table_bytes;   /* #405 B1:
                    slots the set builds looked at, descriptor copies, vkUpdateDescriptorSets and graphics
                    vkCmdBindDescriptorSets calls, binds left out (0x40), bytes written into address tables */
                 void *bound_cb, *bound_set[3]; uint32_t bound_dyn[2], bound_compat, bound_n;   /* the last graphics bind (0x40) */
                 uint32_t tab_noheap[2];   /* the table being written serves a stage that never reads the heap (0x40) */
                 unsigned heap_miss;       /* #405 B2 (0x80): texture binds whose view got no heap slot */
                 void *tp_cb; uint32_t tp_compat; uint64_t tp_pushed[2];   /* #405 B3 (0x100): the table addresses last
                    pushed to the vertex and fragment stages of tp_cb under layout class tp_compat */
                 void *null_cb; uint32_t null_tex, null_pushed;   /* #711: fragment texture slots bound to nil (bit i),
                    and the mask this command buffer holds at BSN_NULL_TEX_MASK; pushed only when it changes */
                 unsigned push_calls; uint64_t push_bytes;   /* #405 B3: table-address vkCmdPushConstants calls, bytes */
                 unsigned set_first, set_empty;   /* #667: NVMTL_OC_SET_FIRST and NVMTL_OC_SET_EMPTY of this buffer */
                 uint32_t crumb_seq;        /* #731: this buffer's breadcrumb number, 0 without the breadcrumb */
                 uint32_t crumb_kind, crumb_var[3]; uint64_t crumb_pipe; const void *crumb_p;
                 char crumb_fn[48];         /* #731: the last pipeline bound: kind, variant key, VkPipeline, name */
               } nvk_cmdbuf;
struct nvmtl_fence_call { uint64_t begin, end, tid; };
typedef struct {
    uint64_t until;  /* capture deadline in mach_absolute_time ticks */
    struct nvmtl_fence_call call[2];  /* longest pass begin and direct draw on the Metal command buffer */
} nvmtl_fence_trace;
uint64_t nvmtl_vk_fence_deadline(uint64_t created);
int  nvmtl_vk_init(void);
int nvmtl_vk_sample_positions_backend(void);
int nvmtl_vk_sample_positions_default(uint32_t count, nvmtl_sample_pattern *out);
int  nvmtl_vk_cmd_abandon(nvk_cmdbuf *c);
void nvmtl_vk_cmd_counts(uint64_t *begun, uint64_t *submitted, uint64_t *abandoned);
const char *nvmtl_vk_device_name(void);
int nvmtl_vk_pipeline_cache_uuid(uint8_t out[16]);
/* the GPU vendor (0x10de, 0x1002, 0x8086) of this process's Metal device; set from the accelerator it was made on */
uint16_t nvmtl_vk_set_accelerator(mach_port_t accelerator);
uint16_t nvmtl_vk_vendor(void);
void nvmtl_vk_limits(uint32_t *layers, uint32_t *shared_bytes, uint32_t wg[3], uint32_t *wg_inv, uint32_t *sm);
int nvmtl_vk_tg_reject(const uint32_t l[3], const uint32_t *t, const char *kernel, uint32_t lin);
void nvmtl_vk_pubcaps(uint32_t *color_samples, uint32_t *depth_samples, uint64_t *max_storage_range, uint64_t *linear_align);
int  nvmtl_vk_buffer_create(size_t size, int host_visible, nvk_buffer *out);
enum { NVP_BEGIN, NVP_BUFNEW, NVP_BUFPOOL, NVP_BUFDEL, NVP_HEAP, NVP_SYNCIN, NVP_SYNCOUT, NVP_COPY, NVP_N };
uint64_t nvmtl_perf_now(void);
void nvmtl_perf_note(int what, uint64_t t0, uint64_t bytes);
int  nvmtl_vk_buffer_import_host(void *ptr, size_t size, nvk_buffer *out);
size_t nvmtl_vk_host_import_align(void);
int  nvmtl_host_range_readonly(const void *ptr, size_t size);
/* #920 (SM0): the pass timer's sample of WindowServer's render passes since the last take, by target backing (0 an
   image, 1 mapped surface pages) and render area (4 MP+, 1-4 MP, 0.1-1 MP, under 0.1 MP), and by fragment function
   (FNV-1a of its SPIR-V; a pass counts for each function it used); names from nvmtl_vk_pt_name. */
enum { NVMTL_PTS_KINDS = 2, NVMTL_PTS_SIZES = 4, NVMTL_PTS_FS = 16 };
#include "nvmtl_pt_fn.h"   /* #923: nvmtl_ptf_stats, the passes that start with fixed_frag_lph_cph Xh */
#include "nvmtl_pt_names.h"
typedef struct { uint64_t buffers, passes, gpu_ns; uint64_t n[NVMTL_PTS_KINDS][NVMTL_PTS_SIZES], ns[NVMTL_PTS_KINDS][NVMTL_PTS_SIZES],
                 px[NVMTL_PTS_KINDS][NVMTL_PTS_SIZES]; uint32_t fs[NVMTL_PTS_FS]; uint64_t fs_ns[NVMTL_PTS_FS], fs_n[NVMTL_PTS_FS];
                 uint64_t fs_other_ns, fs_other_n, pools_made, requested, unread;
                 nvmtl_ptf_stats fn; uint64_t since_ns, until_ns; } nvmtl_pass_stats;   /* requested: buffers a
                    request armed (their passes are BigSurfPass lines); unread: timed buffers whose timestamps could not be read;
                    #923 fn: the passes that start with the watched function; since_ns, until_ns: the sample's span on
                    CLOCK_UPTIME_RAW (mach_absolute_time in ns, the clock of the workload's markers and of BigSurfPass tick) */
void nvmtl_vk_pass_stats_take(nvmtl_pass_stats *out);
void nvmtl_vk_pt_name(uint32_t fs, const char *name, const char *vertex_name);   /* nvmtl_pt_names_put: a fragment
   function without a name is registered by the vertex function its pipeline pairs it with */
void nvmtl_vk_pt_watch(uint32_t fs);   /* #923: fs is a build of the function nvmtl_pt_fn.h names */
const char *nvmtl_vk_pt_name_of(uint32_t fs);   /* NULL when unknown */
unsigned nvmtl_vk_pt_sample_next(void);   /* 1 for every 8th command buffer in WindowServer */
void nvmtl_vk_kmem_take(uint64_t out[4]);   /* #920: image memory from the kernel since the last take: count, mach ticks, max;
                                              #922 SM2: [3] image memory reused from a parked image of its size bucket */
/* #970: what each of those allocations was. A parkable texture's memory comes by size bucket and only a parked image of
   its (bucket, memory type) gives it one: FIRST is the pair's first memory in this process, GROWTH is more of the pair
   live at once than it ever had, AGAIN is memory the pair freed before (the park's age, caps or drain) and takes back.
   The others are in no bucket: DEPTH a depth texture and UNPARKED a colour image that is not a parkable texture's (no
   render target, an IOSurface's private copy, an internal image), neither ever parked; OWN a parkable texture's memory
   of its own size (above 64 MB, the bucket option off, system memory), which only its own key takes from the park.
   out: the count of each class since the last take, then the largest one's bytes and class. */
enum { NVMTL_KC_FIRST, NVMTL_KC_GROWTH, NVMTL_KC_AGAIN, NVMTL_KC_DEPTH, NVMTL_KC_UNPARKED, NVMTL_KC_OWN, NVMTL_KC_N };
void nvmtl_vk_kmem_class_take(uint64_t out[NVMTL_KC_N + 2]);
/* #880: foreground bucket allocations >=0.5 ms, kept on the calling thread for the slowest encode. */
enum { NVMTL_KMEM_LOOKUP_UNKNOWN, NVMTL_KMEM_LOOKUP_EMPTY, NVMTL_KMEM_LOOKUP_NO_BORROW,
       NVMTL_KMEM_LOOKUP_MISSED_BORROW };
enum { NVMTL_KMEM_WARM_UNKNOWN, NVMTL_KMEM_WARM_DISABLED, NVMTL_KMEM_WARM_RECLAIM,
       NVMTL_KMEM_WARM_COLD, NVMTL_KMEM_WARM_THIS, NVMTL_KMEM_WARM_OTHER,
       NVMTL_KMEM_WARM_CAP, NVMTL_KMEM_WARM_UNSCHEDULED };
typedef struct {
    uint64_t begin, end, requested, bucket, reservation, reservation_tick;
    int32_t wanted_type, actual_type, result;
    uint32_t cls, lookup, warm;
} nvmtl_kmem_slow;
__attribute__((visibility("hidden")))
int nvmtl_vk_kmem_slowest(uint64_t begin, uint64_t end, nvmtl_kmem_slow *out);
void nvmtl_vk_host_import_counts(uint64_t out[2]);   /* host-pointer imports bound [0] writable, [1] read-only (#676) */
#define NVMTL_MAX_GEOMS 256
typedef struct { void *as; uint64_t addr; size_t size; int instance; } nvk_accel;
typedef struct { uint64_t vertices; uint32_t stride; uint32_t count; uint32_t vertex_format; uint32_t max_vertex;
                 uint64_t indices; uint32_t index_type; uint32_t opaque;
                 uint64_t boxes; uint32_t box_stride; uint32_t is_boxes; } nvmtl_geom;
int  nvmtl_vk_rt_available(void);
int  nvmtl_vk_accel_sizes(const nvmtl_geom *g, uint32_t ngeom, int instance, uint32_t instance_count, size_t *as_size, size_t *scratch_size);
int  nvmtl_vk_accel_create(nvk_buffer *backing, size_t size, int instance, nvk_accel *out);
void nvmtl_vk_accel_destroy(nvk_accel *a);
int  nvmtl_vk_cmd_build_accel(nvk_cmdbuf *c, nvk_accel *dst, const nvmtl_geom *g, uint32_t ngeom, uint64_t instances_addr, uint32_t instance_count, uint64_t scratch_addr);
int  nvmtl_vk_cmd_copy_accel(nvk_cmdbuf *c, nvk_accel *src, nvk_accel *dst);
int  nvmtl_vk_convert_instances(const void *mtl_instances, uint32_t stride, uint32_t count, const uint64_t *as_addrs, uint32_t n_as, void *vk_instances_out,
                                uint32_t mtl_type,
                                uint32_t *uid_out,
                                const uint32_t *as_ift);
int  nvmtl_vk_image_create(uint32_t w, uint32_t h, nvk_image *out);
int  nvmtl_vk_image_create_fmt(uint32_t w, uint32_t h, int bgra, nvk_image *out);
int  nvmtl_vk_pipeline_create(const void *vs, size_t vn, const void *fs, size_t fn, nvk_pipeline *out);
int  nvmtl_vk_pipeline_create_fmt(const void *vs, size_t vn, const void *fs, size_t fn, int bgra, nvk_pipeline *out);
int  nvmtl_vk_pipeline_create_depth(const void *vs, size_t vn, const void *fs, size_t fn, int bgra, int hasDepth, nvk_pipeline *out);
int  nvmtl_vk_depth_create(uint32_t w, uint32_t h, nvk_image *out);
void nvmtl_vk_cmd_set_depth(nvk_cmdbuf *c, int test, int write, int compare);
int  nvmtl_vk_queue_create(nvk_queue *out);
int  nvmtl_vk_cmd_begin(nvk_queue *q, nvk_cmdbuf *out);
int  nvmtl_vk_cmd_begin_render(nvk_cmdbuf *c, nvk_image *img, nvk_pipeline *p, const float clear[4]);
int  nvmtl_vk_cmd_begin_render_ex(nvk_cmdbuf *c, nvk_image *img, nvk_pipeline *p, const float clear[4], uint32_t load);
int  nvmtl_vk_cmd_begin_render_ms(nvk_cmdbuf *c, nvk_image *img, nvk_pipeline *p, const float clear[4], uint32_t load, nvk_image *resolve);
uint64_t nvmtl_vk_working_set(void);
void nvmtl_vk_mem_figures(uint64_t *heap, uint64_t *budget, uint64_t *used, int *measured, uint64_t *ws_discrete);   /* #117 start line */
uint64_t nvmtl_vk_vram_bytes(void);
void     nvmtl_vk_mem_split(uint64_t *vram, uint64_t *sys);
int  nvmtl_vk_image_create_ms(uint32_t w, uint32_t h, uint32_t vkfmt, uint32_t bpp, uint32_t samples, nvk_image *out);
int  nvmtl_vk_image_create_ms_full(uint32_t w, uint32_t h, uint32_t vkfmt, uint32_t bpp, uint32_t samples, uint32_t mtl_type, uint32_t layers, nvk_image *out);
int  nvmtl_vk_depth_create_ms(uint32_t w, uint32_t h, uint32_t vkfmt, uint32_t aspect, uint32_t samples, nvk_image *out);
int  nvmtl_vk_pipeline_create_vin_ms(const void *vs, size_t vn, const void *fs, size_t fn, uint32_t vkfmt, uint32_t depthfmt, const void *blend, const void *vin, uint32_t samples, void *out);
void nvmtl_vk_cmd_set_viewport(nvk_cmdbuf *c, float x, float y, float w, float h, float zn, float zf);
void nvmtl_vk_cmd_draw(nvk_cmdbuf *c, uint32_t first, uint32_t count, uint32_t instances, uint32_t baseInstance);
int  nvmtl_vk_cmd_clear_image(nvk_cmdbuf *c, nvk_image *img, const float clear[4]);
void nvmtl_vk_cmd_set_scissor(nvk_cmdbuf *c, int32_t x, int32_t y, uint32_t w, uint32_t h);
void nvmtl_vk_cmd_set_cull(nvk_cmdbuf *c, int mode);
int  nvmtl_vk_cmd_set_topology(nvk_cmdbuf *c, unsigned mtlType);
void nvmtl_vk_cmd_draw_indexed(nvk_cmdbuf *c, nvk_buffer *idx, size_t offset, uint32_t count, int is32,
                               uint32_t instances, int32_t baseVertex, uint32_t baseInstance);
#define NVMTL_NQUERY 128
#define NVMTL_NQUERY_WORDS ((NVMTL_NQUERY + 63) / 64)
#define NVMTL_NQUERY_NOANS 32
int nvmtl_vk_cmd_sum_occlusion(nvk_cmdbuf *c, nvk_buffer *src, size_t first, uint32_t count, nvk_buffer *dst, size_t offset);
int nvmtl_vk_cmd_alloc_occlusion(nvk_cmdbuf *c, uint32_t *query);
void nvmtl_vk_cmd_retire_occlusion(nvk_cmdbuf *c);
void *nvmtl_vk_ts_pool_create(uint32_t count);
void nvmtl_vk_ts_pool_destroy(void *pool);
int  nvmtl_vk_cmd_ts_write(nvk_cmdbuf *c, void *pool, uint32_t idx, int barrier);
int  nvmtl_vk_cmd_ts_resolve(nvk_cmdbuf *c, void *pool, uint32_t first, uint32_t count, nvk_buffer *dst, size_t off);
int  nvmtl_vk_ts_read(void *pool, uint32_t first, uint32_t count, uint64_t *out);
int  nvmtl_vk_gpu_timestamp(uint64_t *cpu_ns, uint64_t *gpu);
int  nvmtl_vk_cmd_begin_occlusion(nvk_cmdbuf *c, uint32_t idx);
void nvmtl_vk_cmd_end_occlusion(nvk_cmdbuf *c, uint32_t idx);
int  nvmtl_vk_cmd_copy_occlusion(nvk_cmdbuf *c, uint32_t first, uint32_t count, nvk_buffer *dst, size_t off);
int  nvmtl_vk_have_polygon_mode(void);
int  nvmtl_vk_have_provoking_last(void);                 /* #971: the device takes last-vertex mode as dynamic state */
int  nvmtl_vk_gl_native(void);                           /* #971: NVMTL_GLN_* (nvmtl_gl_native.h) */
int  nvmtl_vk_cmd_set_provoking(nvk_cmdbuf *c, int last); /* #971: -1 when last is asked and the device has no such mode */
int  nvmtl_vk_cmd_set_depth_clip(nvk_cmdbuf *c, int clip);
int  nvmtl_vk_cmd_set_polygon_mode(nvk_cmdbuf *c, int line);
void nvmtl_vk_cmd_set_blend_color(nvk_cmdbuf *c, const float rgba[4]);
void nvmtl_vk_cmd_set_stencil_ref(nvk_cmdbuf *c, uint32_t front, uint32_t back);
void nvmtl_vk_cmd_set_depth_bias(nvk_cmdbuf *c, float constant, float slope, float clamp);
void nvmtl_vk_cmd_set_line_width(nvk_cmdbuf *c, float w);
int  nvmtl_vk_fill_buffer(nvk_queue *q, nvk_buffer *b, size_t offset, size_t size, uint8_t value);
int  nvmtl_vk_bind_buffer(nvk_cmdbuf *c, uint32_t set, uint32_t index, nvk_buffer *b, size_t offset);
int  nvmtl_vk_trace_buffers(nvk_cmdbuf *c, char *out, size_t cap);
int  nvmtl_vk_bind_buffer_offset(nvk_cmdbuf *c, uint32_t set, uint32_t index, size_t offset);
int  nvmtl_vk_bind_texture(nvk_cmdbuf *c, uint32_t set, uint32_t index, nvk_image *img);
int  nvmtl_vk_sampler_create(int linear, int repeat, nvk_sampler *out);
int  nvmtl_vk_sampler_create_desc(const nvmtl_sampler_desc *desc, nvk_sampler *out);
void nvmtl_vk_sampler_destroy(nvk_sampler *s);
int  nvmtl_vk_bind_sampler(nvk_cmdbuf *c, uint32_t set, uint32_t index, nvk_sampler *s);
typedef struct { nvk_pipeline pipeline; uint32_t slots; uint16_t ends[32]; } nvk_bound_render;
int nvmtl_vk_bound_slot_ready(const nvk_cmdbuf *c, unsigned index, void *buffer, size_t offset, unsigned end);
void nvmtl_vk_cmd_bind_set(nvk_cmdbuf *c, nvk_pipeline *p);
int  nvmtl_vk_compute_pipeline_create(const void *cs, size_t n, nvk_pipeline *out);
/* NIR route (#105 N6.3): a compute pipeline from a kernel compile context (NVMTLShaderRoute.m), one container per
   local size; safe: every container compiled with BSN_OPT_SAFE_ALIGN. */
int  nvmtl_vk_compute_pipeline_create_bsn(void *kernel, int safe, nvk_pipeline *out);
void nvmtl_vk_cmd_dispatch(nvk_cmdbuf *c, nvk_pipeline *p, uint32_t gx, uint32_t gy, uint32_t gz);
void nvmtl_vk_cmd_dispatch_threads(nvk_cmdbuf *c, nvk_pipeline *p, const uint32_t threads[3], const uint32_t tg[3]);
void nvmtl_vk_cmd_dispatch_indirect_tg(nvk_cmdbuf *c, nvk_pipeline *p, nvk_buffer *b, size_t off, const uint32_t tg[3]);
void nvmtl_vk_cmd_end_render(nvk_cmdbuf *c);
int  nvmtl_vk_submit_wait_at(nvk_cmdbuf *c, const char *who);
typedef struct nvmtl_inflight nvmtl_inflight;
nvmtl_inflight *nvmtl_vk_inflight_new(void);
void nvmtl_vk_inflight_free(nvmtl_inflight *f);
int nvmtl_vk_image_reback(nvk_image *i, int to_sysmem, int a8);
void nvmtl_vk_res1_stats(uint64_t out[6]);
int nvmtl_vk_image_migrate(nvk_image *i, int to_sysmem, int a8, nvk_image *old_out);
void nvmtl_vk_image_free_backing(nvk_image *old);
int nvmtl_vk_vram_room(uint64_t want);
uint64_t nvmtl_vk_vram_free_now(void);
uint64_t nvmtl_vk_vram_headroom(void);
void nvmtl_vk_bindless_rewrite(uint32_t slot, void *view);
void nvmtl_vk_res2_stats(uint64_t out[5]);
int nvmtl_vk_buffer_migrate(nvk_buffer *b, int to_sysmem);
void nvmtl_vk_res3_stats(uint64_t out[6]);
// A bounded exec retry was refused before the GPU saw any command. The queue remains usable.
enum { NVMTL_SUBMIT_OUT_OF_MEMORY = -3 };
int  nvmtl_vk_submit_begin_at(nvk_cmdbuf *c, nvmtl_inflight *f, const char *who);
#define nvmtl_vk_submit_wait(c) nvmtl_vk_submit_wait_at((c), __func__)
#define nvmtl_vk_submit_begin(c, f) nvmtl_vk_submit_begin_at((c), (f), __func__)
int  nvmtl_vk_submit_finish(nvmtl_inflight *f);
int  nvmtl_vk_surface_write_fence(const nvmtl_inflight *f, uint32_t surfaceID);
// #416: where the queue submit started (mach tick) and its CPU time on the submitting thread (0 unless split is on).
void nvmtl_vk_exec_split(int on);
void nvmtl_vk_inflight_exec(const nvmtl_inflight *f, uint64_t *tick, uint64_t *cpu_ns);
// #624: after a -2 from nvmtl_vk_submit_begin or _finish, what the submission was (NVMTL_LOSS_*, nvmtl_recover.h):
// GUILTY saw the loss and replaced the exec queue, VICTIM was on the replaced queue, OFF the backend is off.
int  nvmtl_vk_inflight_loss(const nvmtl_inflight *f);
uint32_t nvmtl_vk_queue_generation(void);
unsigned long long nvmtl_vk_recovered(void);   // exec-queue replacements that succeeded
void nvmtl_vk_gsub_nvk_stats(uint64_t *out, unsigned n);
int nvmtl_vk_pre_open(void);
int nvmtl_vk_pre_copy(nvk_buffer *src, size_t srcOff, nvk_buffer *dst, size_t dstOff, size_t size);
int nvmtl_vk_pre_fill(nvk_buffer *b, size_t offset, size_t size, uint32_t word);
void nvmtl_vk_pre_hold(void *retained);
extern void (*nvmtl_pre_release_hook)(void *);
extern void (*nvmtl_pre_submit_hook)(void);
int  nvmtl_vk_image_read(nvk_queue *q, nvk_image *img, void *dst, size_t row_bytes);
int  nvmtl_vk_image_read_preserving_layout(nvk_queue *q, nvk_image *img, void *dst, size_t row_bytes);
int  nvmtl_vk_image_read_rect(nvk_queue *q, nvk_image *img, void *dst, size_t row_bytes, uint32_t x, uint32_t y, uint32_t w, uint32_t h);
int  nvmtl_vk_image_write(nvk_queue *q, nvk_image *img, const void *src, size_t row_bytes);
int  nvmtl_vk_copy_buffer(nvk_queue *q, nvk_buffer *src, size_t srcOff, nvk_buffer *dst, size_t dstOff, size_t size);
int  nvmtl_vk_image_create_mips(uint32_t w, uint32_t h, int bgra, uint32_t mips, nvk_image *out);
int  nvmtl_vk_image_create_ex(uint32_t w, uint32_t h, uint32_t vkfmt, uint32_t bpp, int a8, uint32_t mips, nvk_image *out);
int  nvmtl_vk_image_create_ex2(uint32_t w, uint32_t h, uint32_t vkfmt, uint32_t bpp, int a8, uint32_t mips, int storage, nvk_image *out);
int  nvmtl_vk_format_is_storage(uint32_t vkfmt);
int  nvmtl_vk_format_renderable(uint32_t vkfmt);
int  nvmtl_vk_bind_storage_view(nvk_cmdbuf *c, uint32_t set, uint32_t index, void *view);
uint32_t nvmtl_vk_bindless_put(void *view);
void nvmtl_vk_heap_census(uint32_t out[3]);   /* #405 B2: heap slots live, released and queued, next unused */
int nvmtl_vk_heap_textures(void);             /* #405 B2: bigsurf-metal-opt 0x80 is on and the heap exists */
int nvmtl_vk_heap_samplers(void);   /* #405 B4: bigsurf-metal-opt 0x200 and the sampler heap exists */
void     nvmtl_vk_bindless_drop(uint32_t slot);
int  nvmtl_vk_pipeline_create_ex(const void *vs, size_t vn, const void *fs, size_t fn, uint32_t vkfmt, int hasDepth, nvk_pipeline *out);
int  nvmtl_vk_image_view_create_ex(nvk_image *img, uint32_t vkfmt, int a8, uint32_t baseLevel, uint32_t levelCount, void **out_view);
int  nvmtl_vk_depth_create_ex(uint32_t w, uint32_t h, uint32_t vkfmt, uint32_t aspect, nvk_image *out);
typedef struct { uint32_t enabled, src_rgb, dst_rgb, op_rgb, src_alpha, dst_alpha, op_alpha, write_mask; } nvk_blend_state;
int nvmtl_vk_pipeline_create_blend(const void *vs, size_t vn, const void *fs, size_t fn, uint32_t vkfmt, uint32_t depthfmt, const nvk_blend_state *blend, nvk_pipeline *out);
#define NVMTL_NVIN 31
_Static_assert(NVMTL_NVIN <= 32, "nvk_pipeline.vin_stride and every vin mask hold 32 buffer indices");
#define NVMTL_STRIDE_DYNAMIC 0xFFFFFFFFu
typedef struct { uint32_t nattr; struct { uint32_t location, buffer, mtlfmt, offset; } attr[NVMTL_NVIN];
                 struct { uint32_t stride, step, rate; } layout[NVMTL_NVIN]; } nvk_vertex_input;
#define NVMTL_TESS_DESC_DEFINED
typedef struct { uint32_t patch_type, n, partition, winding, stepfn, scale_en, cpidx; float maxf; int32_t inst_loc; } nvk_tess_desc;
int nvmtl_vk_pipeline_create_tess(const void *vs, size_t vn, const void *fs, size_t fn, uint32_t vkfmt, uint32_t depthfmt, const void *blend,
                                  const void *vin, uint32_t samples, const nvk_tess_desc *td, void *out);
int nvmtl_spirv_tess_info(const void *spv, size_t bytes, uint32_t *patchType, uint32_t *cps);
typedef struct { uint32_t ncol, cfmt[NVMTL_NCOL]; nvk_blend_state blend[NVMTL_NCOL]; uint32_t dfmt, discard, a2c, a2one; } nvk_rt;
typedef struct { nvk_image *col[NVMTL_NCOL]; void *colview[NVMTL_NCOL]; uint32_t colw[NVMTL_NCOL], colh[NVMTL_NCOL];
    nvk_image *res[NVMTL_NCOL]; void *resview[NVMTL_NCOL]; uint32_t resw[NVMTL_NCOL], resh[NVMTL_NCOL];
    float clear[NVMTL_NCOL][4]; nvk_image *ds; void *dsview; float clear_depth; uint32_t clear_stencil, load, w, h;
    uint32_t layers; nvk_image *dres; void *dresview; uint32_t dresmode, sresmode;
    nvmtl_sample_pattern sample_pattern; uint32_t depth_store_options, stencil_store_options;
    uint32_t ds_level, ds_layer;
    uint32_t colfmt[NVMTL_NCOL], resfmt[NVMTL_NCOL];
    uint32_t col_level[NVMTL_NCOL], col_layer[NVMTL_NCOL];
    uint32_t backing;   /* colour 0's backing: 0 tiled, 1 mapped linear, 2 family VRAM */
    uint32_t load_action;   /* colour 0's Metal load action */
    uint32_t trace_surface; /* colour 0's IOSurface ID during the presentation trace */
    uint32_t trace_plane, trace_encoder;
} nvk_pass;
typedef struct { uint32_t ncol, cfmts[NVMTL_NCOL], has_depth, dfmt, samples; } nvk_rtsig;
enum { NVMTL_BOUND_READY = 1, NVMTL_BOUND_SELECTED, NVMTL_BOUND_COLD, NVMTL_BOUND_UNSUPPORTED };
int nvmtl_vk_bound_pipeline_create(const void *vs, size_t vn, const void *fs, size_t fn, const nvk_rt *rt,
                                   const void *vin, uint32_t samples, nvk_pipeline *out);
int  nvmtl_vk_pipeline_create_rt(const void *vs, size_t vn, const void *fs, size_t fn, const nvk_rt *rt, const void *vin, uint32_t samples,
                                 const nvk_tess_desc *td, void *out);
int  nvmtl_vk_bind_fragment_texture(nvk_cmdbuf *c, uint32_t index, void *view,
                                    const nvk_image *image, const nvk_pass *pass);
int  nvmtl_vk_cmd_begin_pass(nvk_cmdbuf *c, const nvk_pass *ps, nvk_pipeline *p);
int  nvmtl_vk_cmd_empty_pass(nvk_cmdbuf *c, const nvk_pass *ps);
int  nvmtl_vk_pass_kind(const nvk_pass *ps);
void nvmtl_vk_cmd_set_stencil(nvk_cmdbuf *c, int enable, const uint32_t *front6, const uint32_t *back6);
int  nvmtl_vk_cmd_retire_view(nvk_cmdbuf *c, void *view);
int  nvmtl_vk_cmd_attachment_view(nvk_cmdbuf *c, nvk_image *img, int depth, uint32_t level, uint32_t slice, void **out, uint32_t *w, uint32_t *h);
int  nvmtl_vk_depth_create_full(uint32_t w, uint32_t h, uint32_t vkfmt, uint32_t aspect, uint32_t samples, uint32_t mtl_type,
                                uint32_t layers, uint32_t mips, nvk_image *out);
int  nvmtl_vk_depth_create_usage(uint32_t w, uint32_t h, uint32_t vkfmt, uint32_t aspect, uint32_t samples, uint32_t mtl_type,
                                 uint32_t layers, uint32_t mips, int sampled, nvk_image *out);
int  nvmtl_vk_dual_src(void);
int  nvmtl_vk_texel_on(void);
int  nvmtl_vk_texel_view_create(nvk_buffer *b, size_t offset, size_t range, uint32_t vkfmt, int storage, void **alias, void **view, int *storage_ok);
void nvmtl_vk_texel_view_destroy(void *alias, void *view);
int  nvmtl_vk_bind_texel_view(nvk_cmdbuf *c, uint32_t set, uint32_t index, void *view, int storage);
int  nvmtl_spirv_has_index1(const void *p, size_t n);
int  nvmtl_vk_cmd_attachment_view_n(nvk_cmdbuf *c, nvk_image *img, int depth, uint32_t level, uint32_t slice, uint32_t nlayers,
                                    uint32_t vkfmt, int a8, void **out, uint32_t *w, uint32_t *h);
int  nvmtl_vk_image_view_create_range_swz(nvk_image *img, uint32_t vkfmt, int a8, uint32_t baseLevel, uint32_t levelCount, uint32_t baseLayer,
                                          uint32_t layerCount, uint32_t mtl_view_type, const uint8_t mtl_swz[4], void **out_view);
void nvmtl_vk_pipeline_sig(const nvk_pipeline *p, nvk_rtsig *out);
int  nvmtl_vk_pipeline_compatible(const nvk_rtsig *sig, const nvk_pipeline *p);
int nvmtl_vk_cmd_draw_patches(nvk_cmdbuf *c, const nvk_pipeline *p, uint64_t fac, uint32_t istride, float scale, uint64_t cpx, uint64_t pix,
                              uint32_t start, uint32_t count, uint32_t instances, uint32_t baseInstance, nvk_buffer *ind, size_t indoff);
int nvmtl_vk_pipeline_create_vin(const void *vs, size_t vn, const void *fs, size_t fn, uint32_t vkfmt, uint32_t depthfmt, const nvk_blend_state *blend,
                                 const nvk_vertex_input *vin, nvk_pipeline *out);
int nvmtl_vk_cmd_vertex_inputs(nvk_cmdbuf *c, const nvk_pipeline *p, const uint32_t *vstride, uint32_t vset);
int  nvmtl_vk_pipeline_create_ex2(const void *vs, size_t vn, const void *fs, size_t fn, uint32_t vkfmt, uint32_t depthfmt, nvk_pipeline *out);
void nvmtl_vk_cmd_bind_pipeline(nvk_cmdbuf *c, nvk_pipeline *p);
int  nvmtl_vk_image_gen_mipmaps(nvk_queue *q, nvk_image *img);
int  nvmtl_vk_image_view_create(nvk_image *img, int bgra, uint32_t baseLevel, uint32_t levelCount, void **out_view);
void nvmtl_vk_image_view_destroy(void *view);
int  nvmtl_vk_bind_texture_view(nvk_cmdbuf *c, uint32_t set, uint32_t index, void *view);
int  nvmtl_vk_image_write_region_level(nvk_queue *q, nvk_image *img, const void *src, size_t row_bytes,
                                       uint32_t x, uint32_t y, uint32_t w, uint32_t h, uint32_t level);
int  nvmtl_vk_image_read_region_level(nvk_queue *q, nvk_image *img, void *dst, size_t row_bytes,
                                      uint32_t x, uint32_t y, uint32_t w, uint32_t h, uint32_t level);
int  nvmtl_vk_image_write_region(nvk_queue *q, nvk_image *img, const void *src, size_t row_bytes,
                                 uint32_t x, uint32_t y, uint32_t w, uint32_t h);
int  nvmtl_vk_image_read_region(nvk_queue *q, nvk_image *img, void *dst, size_t row_bytes,
                                uint32_t x, uint32_t y, uint32_t w, uint32_t h);
int  nvmtl_vk_copy_image(nvk_queue *q, nvk_image *src, uint32_t sx, uint32_t sy,
                         nvk_image *dst, uint32_t dx, uint32_t dy, uint32_t w, uint32_t h);
int  nvmtl_vk_copy_buffer_to_image(nvk_queue *q, nvk_buffer *b, size_t off, uint32_t row_bytes,
                                   nvk_image *img, uint32_t x, uint32_t y, uint32_t w, uint32_t h);
int  nvmtl_vk_copy_image_to_buffer(nvk_queue *q, nvk_image *img, uint32_t x, uint32_t y, uint32_t w, uint32_t h,
                                   nvk_buffer *b, size_t off, uint32_t row_bytes);
void nvmtl_vk_cmd_draw_indirect(nvk_cmdbuf *c, nvk_buffer *b, size_t off);
void nvmtl_vk_cmd_draw_indexed_indirect(nvk_cmdbuf *c, nvk_buffer *idx, size_t idxOff, int is32, nvk_buffer *b, size_t off);
void nvmtl_vk_cmd_dispatch_indirect(nvk_cmdbuf *c, nvk_pipeline *p, nvk_buffer *b, size_t off);
void nvmtl_vk_cmd_barrier(nvk_cmdbuf *c);
// A released Metal buffer may keep its backing in the reuse park until allocation pressure.
void nvmtl_vk_buffer_retire(nvk_buffer *b);
void nvmtl_vk_buffer_destroy(nvk_buffer *b);
void nvmtl_vk_image_destroy(nvk_image *i);
/* R6 texture park. take: 0 and a dead image of this key in *out, marked (park_dirty) unless it was never used; -1 none.
   put: 0 when the image is parked (*i is cleared), -1 when the caller destroys it. use: the first use of a marked image
   by c other than as a render pass attachment (sampling, blits, compute): clears it to zero in c before the use, in c's
   pre-submit prologue when a render pass is open, or at once with c NULL (CPU reads and writes). */
int  nvmtl_vk_tex_park_take(const nvmtl_tex_park_key *key, nvk_image *out);
int  nvmtl_vk_tex_park_put(const nvmtl_tex_park_key *key, nvk_image *i);
/* #922 SM2 (bigsurf-metal-opt 0x800): on, the next colour or multisample image this thread makes is a parkable texture
   whose memory comes in its size bucket, from a parked image of that bucket when one is there (nvmtl_tex_park.h) */
void nvmtl_vk_mem_bucket_next(int on);
/* Xe2 compression (#716): the image the calling thread creates next with nvmtl_vk_image_create_typed takes the
   compressed memory type when the driver offers it one (nvmtl_mm_image_type). The texture's creation sets it from
   nvmtl_mm_tex_compressed and clears it after the call. nvmtl_vk_ccs_counts: out[0] images given compressed memory
   since the device came up, out[1] their bytes. */
void nvmtl_vk_image_ccs_next(int on);
void nvmtl_vk_ccs_counts(uint64_t out[2]);
void nvmtl_vk_tex_park_counts(uint64_t out[8]);   /* R6 park: parked, reused, evicted, expired, drained, clears x3 */
void nvmtl_vk_tex_park_held(uint64_t out[2]);   /* #922 SM2b: entries and bytes held now */
/* #978: memory pressure on the park: a warning (0) leaves it half its byte cap, oldest gone first; critical (1) empties
   it. The memory-pressure source calls it on its own queue; host tests call it. counts: images taken so far, events. */
void nvmtl_vk_tex_park_pressure(int critical);
void nvmtl_vk_tex_park_pressure_counts(uint64_t out[2]);
/* #988: thread CPU total and longest destroy batch, in ns, since the last take. */
enum { NVMTL_TP_FREE_EXPIRY, NVMTL_TP_FREE_CAP, NVMTL_TP_FREE_DRAIN, NVMTL_TP_FREE_PRESSURE, NVMTL_TP_FREE_N };
typedef struct { uint64_t ns, max_ns; } nvmtl_tpark_cost;
void nvmtl_vk_tex_park_cost_take(nvmtl_tpark_cost out[NVMTL_TP_FREE_N]);
/* Unbound bucket BOs made on the worker and handed to texture creation. */
void nvmtl_vk_tex_park_spares(uint64_t out[2]);
/* #1055: exec ENOMEM recovery since the device came up: refusals, parked textures drained, their bytes, resubmits that
   went in, resubmits refused again, retire-queue waits that timed out, longest stall in ns from the first attempt to the resubmit's return
   (tests/ExecEnomemTests.c) */
void nvmtl_vk_exec_enomem_counts(uint64_t out[7]);
void nvmtl_vk_tex_park_use(nvk_cmdbuf *c, nvk_image *i);
/* R2-P1: descriptor pools open and the sets they hold together. */
unsigned nvmtl_vk_desc_pools(unsigned *sets);
// Finish any in-flight asynchronous texture upload to this image (NVMTL_ASYNC_TEX_UPLOAD) before its memory
// is read back, migrated or freed. A no-op when none is pending, which is always the case with the flag off.
void nvmtl_vk_image_upload_barrier(nvk_image *img);
void nvmtl_vk_queue_destroy(nvk_queue *q);
size_t nvmtl_vk_allocated_bytes(void);
// #117: where the allocated bytes sit. Live bytes per bucket; the first NVMTL_AB_SUM buckets add up to
// nvmtl_vk_allocated_bytes(). Textures and buffers count their own (direct) allocations by Metal storage mode, parked
// ones included (buffers the plugin makes for itself count as Shared when host-visible, else Private); HEAP is MTLHeap memory with everything placed in it; POOL the blocks small Shared and Managed buffers
// are carved from; IMPORT the caller's pages the GPU maps (IOSurfaces and newBufferWithBytesNoCopy:), which the
// process holds whatever the plugin does. TPARK and BPARK are the parked parts of the texture and buffer buckets.
enum { NVMTL_AB_TEX_PRIVATE, NVMTL_AB_TEX_SHARED, NVMTL_AB_TEX_MANAGED, NVMTL_AB_BUF_PRIVATE, NVMTL_AB_BUF_SHARED,
       NVMTL_AB_BUF_MANAGED, NVMTL_AB_HEAP, NVMTL_AB_POOL, NVMTL_AB_IMPORT, NVMTL_AB_SUM, NVMTL_AB_TPARK = NVMTL_AB_SUM,
       NVMTL_AB_BPARK, NVMTL_AB_N };
void nvmtl_vk_alloc_split(uint64_t out[NVMTL_AB_N]);
// #123: per-process operation counts since the last call (the BigSurfEncode record takes and clears them):
// framebuffers created and reused by render pass begins, whole-image colour clears recorded outside a pass, clears
// done by a widened render pass instead, fences created for submits, graphics pipeline binds sent to Vulkan,
// cached framebuffers displaced by a new one because the cache was full.
enum { NVMTL_OC_FB_NEW, NVMTL_OC_FB_HIT, NVMTL_OC_CLEAR_IMG, NVMTL_OC_CLEAR_RP, NVMTL_OC_FENCE_NEW, NVMTL_OC_PIPE_BIND, NVMTL_OC_FB_EVICT,
       /* #123 per-reason framebuffer misses (cached path): a view made for this command buffer only (PVIEW), else
          nvmtl_fbc_miss_reason's EXTENT / SHAPE / VIEWS; entries dropped with a destroyed view or render pass (DROP);
          attachment views made for a pass (AV_NEW, kept or not) and found kept with their image (AV_KEPT) */
       NVMTL_OC_FB_MISS_PVIEW, NVMTL_OC_FB_MISS_EXTENT, NVMTL_OC_FB_MISS_SHAPE, NVMTL_OC_FB_MISS_VIEWS, NVMTL_OC_FB_DROP,
       NVMTL_OC_AV_NEW, NVMTL_OC_AV_KEPT, NVMTL_OC_HEAP_MISS /* #405 B2 (0x80): a texture bound without a heap slot */,
       NVMTL_OC_BIND /* #405 B3: graphics vkCmdBindDescriptorSets */, NVMTL_OC_TAB_PUSH /* #405 B3 (0x100): table-address pushes */,
       /* #667 (0x40): set 0 / set 1 sets made with no set of that stage taken earlier in the Vulkan command buffer
          (its first draw there); SET_EMPTY stays 0 since the shared empty set was taken out */
       NVMTL_OC_SET_FIRST, NVMTL_OC_SET_EMPTY,
       /* #971: vkGetBufferDeviceAddress calls (nvmtl_vk_buffer_address), and per-call function lookups of embedded
          and static sampler lists (nvmtl_bind_embedded; a pipeline's own copy is not counted) */
       NVMTL_OC_VA_QUERY, NVMTL_OC_EMB_LOOKUP,
       NVMTL_OC_PROVOKE_FIRST, NVMTL_OC_PROVOKE_LAST /* #971: vkCmdSetProvokingVertexModeEXT sent with each mode */,
       NVMTL_OC_QUAD_DRAW /* #971: quad and quad-strip draws from the pattern buffer */,
       NVMTL_OC_QUAD_INDEXED /* #971: indexed quad draws converted on the CPU */,
       NVMTL_OC_N };
void nvmtl_vk_op_note(unsigned which);   // #971: one more of NVMTL_OC_<which>
void nvmtl_vk_op_counts(uint64_t out[NVMTL_OC_N]);
unsigned nvmtl_vk_fb_cached(void);   // #123: framebuffers the cache holds (drawbench)
uint32_t nvmtl_vk_opt(void);         // #123: the bigsurf-metal-opt mask (nvmtl_opt.h), 0 before Vulkan init
// #123 early submit (nvmtl_early.h): the switch as read at Vulkan init. Probes are noted only when its mode is not 0:
// note one address (16 bytes at most of len), take every noted probe at a render pass end, mark the noted ones as
// belonging to an early part, and at commit count the marked ones that changed and free them all.
const nvmtl_early_cfg *nvmtl_vk_early(void);
void nvmtl_vk_probe_note(nvk_cmdbuf *c, const void *at, size_t len);
void nvmtl_vk_probe_take(nvk_cmdbuf *c);
void nvmtl_vk_probe_mark(nvk_cmdbuf *c);
unsigned nvmtl_vk_probe_check(nvk_cmdbuf *c);
// A texture's own memory counts under its Metal storage mode (0 Shared, 1 Managed, 2 Private); call after creating it.
void nvmtl_vk_image_account(nvk_image *i, uint32_t storage_mode);
// The same for a buffer's own memory (a Managed buffer's device-local part and its shadow both count as Managed).
void nvmtl_vk_buffer_account(nvk_buffer *b, uint32_t storage_mode);
#include "nvmtl_mem_model.h"
const nvmtl_mem_model *nvmtl_vk_mem_model(void);   /* #117: the memory model decided at device init; all zero while Vulkan is down */
uint64_t nvmtl_vk_buffer_address(nvk_buffer *b);

int nvmtl_vk_image_create_typed(uint32_t w, uint32_t h, uint32_t vkfmt, uint32_t bpp, int a8, uint32_t mips, int storage, uint32_t mtl_type, uint32_t layers, nvk_image *out);
typedef struct { void *mem; void *map; size_t size; uint32_t memtype; int host_visible; uint32_t ab; /* NVMTL_AB_* + 1, 0 = a Metal heap */ } nvk_heap;
int  nvmtl_vk_heap_create(size_t size, int host_visible, nvk_heap *out);
int  nvmtl_vk_format_block(uint32_t vkfmt, uint32_t *bw, uint32_t *bh, uint32_t *block_bytes);
static inline uint32_t nvmtl_vk_layers_for_type(uint32_t t, uint32_t n) { n = n ? n : 1; return (t == 1 || t == 3 || t == 8) ? n : t == 5 ? 6u : t == 6 ? 6u * n : 1u; }
int nvmtl_vk_cmd_prepare_sampled_image(nvk_cmdbuf *c, nvk_image *img, int storage);
int  nvmtl_vk_image_view_create_range(nvk_image *img, uint32_t vkfmt, int a8, uint32_t baseLevel, uint32_t levelCount, uint32_t baseLayer, uint32_t layerCount, uint32_t mtl_view_type, void **out_view);
int  nvmtl_vk_image_view_create_range_aspect(nvk_image *img, uint32_t vkfmt, int a8, uint32_t aspect, uint32_t baseLevel, uint32_t levelCount, uint32_t baseLayer, uint32_t layerCount, uint32_t mtl_view_type, void **out_view);
int  nvmtl_vk_image_write_region_level_layer(nvk_queue *q, nvk_image *img, const void *src, size_t row_bytes, uint32_t x, uint32_t y, uint32_t w, uint32_t h, uint32_t level, uint32_t layer);
int  nvmtl_vk_image_read_region_level_layer(nvk_queue *q, nvk_image *img, void *dst, size_t row_bytes, uint32_t x, uint32_t y, uint32_t w, uint32_t h, uint32_t level, uint32_t layer);
int  nvmtl_vk_cmd_copy_image_sub(nvk_cmdbuf *c, nvk_image *src, uint32_t sl, uint32_t ss, uint32_t sx, uint32_t sy, nvk_image *dst, uint32_t dl, uint32_t ds, uint32_t dx, uint32_t dy, uint32_t w, uint32_t h);
int  nvmtl_vk_cmd_copy_image_sub3(nvk_cmdbuf *c, nvk_image *src, uint32_t sl, uint32_t ss, uint32_t sx, uint32_t sy, uint32_t sz, nvk_image *dst, uint32_t dl, uint32_t ds, uint32_t dx, uint32_t dy, uint32_t dz, uint32_t w, uint32_t h, uint32_t depth);
int  nvmtl_vk_image_view_create_aspect(nvk_image *img, uint32_t vkfmt, uint32_t aspect, uint32_t baseLevel, uint32_t levelCount, void **out_view);
void nvmtl_vk_heap_destroy(nvk_heap *h);
int  nvmtl_vk_buffer_create_placed(size_t size, nvk_heap *heap, size_t offset, nvk_buffer *out);
int  nvmtl_vk_image_create_buffer_alias(uint32_t w, uint32_t h, uint32_t vkfmt, uint32_t bpp, int a8, int storage, int render,
                                        const nvk_buffer *b, size_t offset, size_t row_pitch, nvk_image *out);
int  nvmtl_vk_image_placed_fits(const nvk_image *img, size_t len);
int  nvmtl_vk_image_create_typed_placed(uint32_t w, uint32_t h, uint32_t vkfmt, uint32_t bpp, int a8, uint32_t mips, int storage, uint32_t mtl_type, uint32_t layers, nvk_heap *heap, size_t offset, nvk_image *out);
int  nvmtl_vk_depth_create_ex_placed(uint32_t w, uint32_t h, uint32_t vkfmt, uint32_t aspect, nvk_heap *heap, size_t offset, nvk_image *out);
int  nvmtl_vk_depth_create_placed_usage(uint32_t w, uint32_t h, uint32_t vkfmt, uint32_t aspect, nvk_heap *heap, size_t offset, int sampled,
                                        nvk_image *out);
int  nvmtl_vk_buffer_size_align(size_t size, size_t *out_size, size_t *out_align);
int  nvmtl_vk_image_size_align(uint32_t w, uint32_t h, uint32_t vkfmt, uint32_t mips, uint32_t mtl_type, uint32_t layers, int depth_attachment, int storage, size_t *out_size, size_t *out_align);
int nvmtl_vk_copy_buffer_to_image_layer(nvk_queue *q, nvk_buffer *b, size_t off, uint32_t row_bytes,
                                  nvk_image *img, uint32_t x, uint32_t y, uint32_t w, uint32_t h, uint32_t layer);
int nvmtl_vk_copy_image_to_buffer_layer(nvk_queue *q, nvk_image *img, uint32_t x, uint32_t y, uint32_t w, uint32_t h,
                                  nvk_buffer *b, size_t off, uint32_t row_bytes, uint32_t layer);

int nvmtl_vk_cmd_fill_buffer(nvk_cmdbuf *c, nvk_buffer *b, size_t offset, size_t size, uint8_t value);
int nvmtl_vk_cmd_write_word(nvk_cmdbuf *c, nvk_buffer *b, size_t offset, uint32_t word);

int nvmtl_vk_cmd_copy_buffer(nvk_cmdbuf *c, nvk_buffer *src, size_t srcOff, nvk_buffer *dst, size_t dstOff, size_t size);

int nvmtl_vk_cmd_copy_image(nvk_cmdbuf *c, nvk_image *src, uint32_t sx, uint32_t sy,
                        nvk_image *dst, uint32_t dx, uint32_t dy, uint32_t w, uint32_t h);

void nvmtl_vk_copy_aspect_override(uint32_t aspect, uint32_t bpp);
int nvmtl_vk_cmd_copy_buffer_to_image_level_layer(nvk_cmdbuf *c, nvk_buffer *b, size_t off, uint32_t row_bytes, nvk_image *img, uint32_t x, uint32_t y, uint32_t w, uint32_t h, uint32_t level, uint32_t layer);
int nvmtl_vk_cmd_copy_image_to_buffer_level_layer(nvk_cmdbuf *c, nvk_image *img, uint32_t x, uint32_t y, uint32_t w, uint32_t h, nvk_buffer *b, size_t off, uint32_t row_bytes, uint32_t level, uint32_t layer);
int nvmtl_vk_cmd_copy_buffer_to_image_layer(nvk_cmdbuf *c, nvk_buffer *b, size_t off, uint32_t row_bytes,
                                  nvk_image *img, uint32_t x, uint32_t y, uint32_t w, uint32_t h, uint32_t layer);

int nvmtl_vk_cmd_copy_image_to_buffer_layer(nvk_cmdbuf *c, nvk_image *img, uint32_t x, uint32_t y, uint32_t w, uint32_t h,
                                  nvk_buffer *b, size_t off, uint32_t row_bytes, uint32_t layer);

int nvmtl_vk_cmd_image_gen_mipmaps(nvk_cmdbuf *c, nvk_image *img);

int nvmtl_vk_surface_share_on(void);
int nvmtl_vk_surface_vram(uint32_t surfaceID, uint32_t plane, size_t need, nvk_buffer *out);
int nvmtl_vk_surface_dirty(uint32_t surfaceID, uint32_t plane);
