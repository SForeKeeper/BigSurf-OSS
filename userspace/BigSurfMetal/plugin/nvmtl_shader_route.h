#ifndef NVMTL_SHADER_ROUTE_H
#define NVMTL_SHADER_ROUTE_H
// Shader route (#105): which compiler turns a Metal function's
// AIR into what the ICD consumes. Plain C, so the host tests run it.
//
// bigsurf_shader_compiler=V (a whole kern.bootargs token, read once per process at plugin load):
//   absent or spirv  AIR -> SPIR-V through libnvmtl_translate (every call and cache name as before this file existed)
//   nir              AIR -> NIR container through libbigsurf_air2nir.dylib; a function or pipeline it cannot carry is
//                    an explicit error, and nothing reads or writes the SPIR-V caches (spvcache, fc1, refl1, al2, lk*)
//   nir-fallback     the NIR route; a pipeline with any stage the NIR route refuses is built whole through SPIR-V
//                    (both stages, never a mix) and logged
//   anything else    one diagnostic, then spirv
// NVMTL_SHADER_COMPILER=V overrides it for one test process; WindowServer ignores the override (decision D3).
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include "nvmtl_early.h"
#include "../../SurfinAir/frontend/bsn.h"

enum { NVMTL_ROUTE_SPIRV = 0, NVMTL_ROUTE_NIR = 1, NVMTL_ROUTE_NIR_FALLBACK = 2 };
#define NVMTL_ROUTE_BOOT_KEY "bigsurf_shader_compiler="
#define NVMTL_ROUTE_ENV "NVMTL_SHADER_COMPILER"

typedef struct {
    int route;          // NVMTL_ROUTE_*
    int invalid;        // the value read named no route: spirv was taken (log it once)
    int from_env;       // the value came from NVMTL_SHADER_COMPILER
    int env_ignored;    // NVMTL_SHADER_COMPILER was set in WindowServer and not used
} nvmtl_route_cfg;

static inline const char *nvmtl_route_name(int route)
{
    return route == NVMTL_ROUTE_NIR ? "nir" : route == NVMTL_ROUTE_NIR_FALLBACK ? "nir-fallback" : "spirv";
}
static inline int nvmtl_route_token_end(char c) { return c == 0 || c == ' ' || c == '\t' || c == '\n'; }
// The route a token value spells (the word, then the end of the token), or -1.
static inline int nvmtl_route_of(const char *v)
{
    static const struct { const char *word; int route; } W[] = {
        { "spirv", NVMTL_ROUTE_SPIRV }, { "nir", NVMTL_ROUTE_NIR }, { "nir-fallback", NVMTL_ROUTE_NIR_FALLBACK } };
    if (!v) return -1;
    for (unsigned i = 0; i < sizeof W / sizeof W[0]; i++) {
        const size_t n = strlen(W[i].word);
        if (!strncmp(v, W[i].word, n) && nvmtl_route_token_end(v[n])) return W[i].route;
    }
    return -1;
}
// boot_args: kern.bootargs (NULL when unreadable); env: NVMTL_SHADER_COMPILER (NULL when unset); windowserver: the
// process is WindowServer, which takes the boot's route only.
static inline nvmtl_route_cfg nvmtl_route_decide(const char *boot_args, const char *env, int windowserver)
{
    nvmtl_route_cfg c = { NVMTL_ROUTE_SPIRV, 0, 0, 0 };
    const char *v;
    if (env && !windowserver) { v = env; c.from_env = 1; }
    else { c.env_ignored = env != NULL; v = nvmtl_early_boot_value(boot_args, NVMTL_ROUTE_BOOT_KEY); }
    if (!v) return c;
    const int r = nvmtl_route_of(v);
    if (r < 0) c.invalid = 1; else c.route = r;
    return c;
}

// ---- the route-neutral module blob (BigSurfMTLFunction::_spirv): SPIR-V or a container, told apart by the first word
enum { NVMTL_BLOB_NONE = 0, NVMTL_BLOB_SPIRV = 1, NVMTL_BLOB_CONTAINER = 2, NVMTL_BLOB_OTHER = 3 };
static inline int nvmtl_blob_kind(const void *p, size_t n)
{
    uint32_t w = 0;
    if (!p || n < 4) return NVMTL_BLOB_NONE;
    memcpy(&w, p, 4);
    return w == 0x07230203u ? NVMTL_BLOB_SPIRV : w == BSN_CONTAINER_MAGIC ? NVMTL_BLOB_CONTAINER : NVMTL_BLOB_OTHER;
}

// ---- one pipeline's route: its stages' blob kinds decide (plan 3.2 item 8, contract R-rules)
enum { NVMTL_PIPE_SPIRV = 0, NVMTL_PIPE_NIR = 1, NVMTL_PIPE_FALLBACK = 2, NVMTL_PIPE_REFUSE = 3, NVMTL_PIPE_OVERRIDE = 4 };
// kind[i]: NVMTL_BLOB_* of stage i; stub: bit i set when stage i is the plugin's resource-free empty fragment (kept as
// SPIR-V beside a NIR vertex stage, contract table row 16). Under nir-fallback a pipeline that is not all containers is
// built from SPIR-V for every stage; under nir it is refused.
// #619: overridden, bit i set when stage i's module is SPIR-V because its function is on the override list
// (nvmtl_route_override.h). A pipeline whose every stage that is not a container is an overridden one is built whole
// from SPIR-V under both nir routes (NVMTL_PIPE_OVERRIDE, counted apart from fallbacks); with any other SPIR-V stage
// the rule above holds.
static inline int nvmtl_route_pipeline_ov(int route, const int *kind, unsigned n, unsigned stub, unsigned overridden)
{
    if (route == NVMTL_ROUTE_SPIRV) return NVMTL_PIPE_SPIRV;
    unsigned containers = 0, others = 0, others_ov = 0;
    for (unsigned i = 0; i < n; i++) {
        if (stub & (1u << i)) continue;
        if (kind[i] == NVMTL_BLOB_CONTAINER) containers++;
        else { others++; if (overridden & (1u << i)) others_ov++; }
    }
    if (containers && !others) return NVMTL_PIPE_NIR;
    if (others && others_ov == others) return NVMTL_PIPE_OVERRIDE;
    return route == NVMTL_ROUTE_NIR ? NVMTL_PIPE_REFUSE : NVMTL_PIPE_FALLBACK;
}
static inline int nvmtl_route_pipeline(int route, const int *kind, unsigned n, unsigned stub)
{
    return nvmtl_route_pipeline_ov(route, kind, n, stub, 0);
}
// #619: a function on the override list takes the SPIR-V route under nir and nir-fallback, before the NIR route or
// its nircache is consulted; under spirv the list is not read. hit: nvmtl_route_override_find's result.
static inline int nvmtl_route_fn_override(int route, int hit) { return route != NVMTL_ROUTE_SPIRV && hit >= 0; }
// The SPIR-V twin of a container stage is made under nir-fallback, and under nir only for a pipeline built from
// SPIR-V because of an override.
static inline int nvmtl_route_twin_allowed(int route, int overridden)
{
    return route == NVMTL_ROUTE_NIR_FALLBACK || (route == NVMTL_ROUTE_NIR && overridden);
}
// A NIR pipeline the ICD did not build: nir-fallback rebuilds it whole from SPIR-V, nir fails it.
static inline int nvmtl_route_retry_spirv(int route) { return route == NVMTL_ROUTE_NIR_FALLBACK; }
// #711: NIR fills have their own state and sweep only nircache. nir-fallback runs both fills in separate processes
// (the plugin chooses its route once), NIR first; spirv's state.json and caches remain available on a route revert.
static inline const char *nvmtl_route_fill_state(int route)
{
    return route == NVMTL_ROUTE_NIR ? "nir-state.json" : "state.json";
}
// Recipes contain library provenance, not the recording process. These are WindowServer's display/compositor
// libraries and QuartzCore; prioritize their recipes without adding process-dependent cache keys or recipe fields.
static inline int nvmtl_route_fill_priority(const char *library)
{
    return library && (strstr(library, "/CoreDisplay.framework/") || strstr(library, "/SkyLight.framework/") ||
                       strstr(library, "/RenderBox.framework/") || strstr(library, "/QuartzCore.framework/")) ? 0 : 1;
}
// Stable partition of the already planned indices. Done-set filtering, arrival order within a priority and the
// run's budget/continuation remain nvmtl_fill_plan's. scratch has n entries; priority is indexed by recipe index.
static inline void nvmtl_route_fill_prioritize(size_t *replay, size_t n, const unsigned char *priority, size_t *scratch)
{
    size_t k = 0;
    for (unsigned p = 0; p < 2; ++p)
        for (size_t i = 0; i < n; ++i) if ((priority[replay[i]] != 0) == p) scratch[k++] = replay[i];
    if (n) memcpy(replay, scratch, n * sizeof *replay);
}

// ---- nircache: <dir>/nircache/<64 hex key>.<stage>.<nir tag>.n1.bsn. Never a name or a file of spvcache
// ("<hex>.<stage>.<translator tag>.c3.spv"): the directory, the suffix and the accepted bytes all differ.
#define NVMTL_NIRCACHE_SUFFIX ".n1.bsn"
static inline int nvmtl_nircache_name(const uint8_t key[32], const char *stage, const char *tag, char *out, size_t cap)
{
    char hex[65];
    for (int i = 0; i < 32; i++) snprintf(hex + 2 * i, 3, "%02x", key[i]);
    const int n = snprintf(out, cap, "%s.%s.%s" NVMTL_NIRCACHE_SUFFIX, hex, stage ? stage : "", tag ? tag : "");
    return n > 0 && (size_t)n < cap ? 0 : -1;
}
// The nircache's acceptor (nvmtl_store_accept_fn): a well-formed container of any build; the reader then checks the
// build id against the loaded library. SPIR-V is never accepted, as nvmtl_store_accept_spirv never accepts a container.
static inline int nvmtl_nircache_accept(const void *bytes, size_t len, const char *build_id)
{
    return nvmtl_blob_kind(bytes, len) == NVMTL_BLOB_CONTAINER &&
           bsn_container_view(bytes, len, build_id, NULL, NULL, NULL, NULL) == BSN_OK;
}
static inline int nvmtl_store_accept_container(const void *bytes, size_t len)
{
    return nvmtl_nircache_accept(bytes, len, NULL);
}

// ---- a container's sidecar as pipeline creation reads it (contract section 1: scanners 1-12 -> sidecar fields)
typedef struct {
    uint64_t slot_mask[4];      // gmask / bmask (scanner 1)
    uint64_t texel_mask[4];     // tbm (scanner 3)
    uint32_t stex_hi;           // scanner 2
    uint32_t caps;              // BSN_CAP_* (scanner 10, rule R4)
    uint32_t heap;              // reads set 2 (scanner 5; never set by the adapter, rule R2)
    uint32_t index1;            // dual-source output (scanner 4)
    uint32_t tess;              // scanner 9 (never set: refused)
    uint32_t tpush;             // #405 B3: reads the address table through the push-constant address (BSN_SC_TABLE_PUSH)
    uint32_t samph;             // #405 B4: reads samplers from the sampler heap (BSN_SC_SAMPLER_HEAP)
    uint32_t align_mask, align_req, align_untraceable;   // rule R5
    uint32_t local_size[3];     // rule R7
    uint8_t  vertex_input_kind[32];                      // scanner 8
    uint64_t declared[2][8];    // scanner 12 as the unretargeted module saw it: [0] = the stage's own set (rule R8)
    const char *entry;          // VkPipelineShaderStageCreateInfo::pName
} nvmtl_bsn_facts;
// 0 and the facts, or a bsn_status (not a container, another build, a sidecar of another stage).
static inline int nvmtl_bsn_facts_of(const void *p, size_t n, const char *build_id, uint32_t stage, nvmtl_bsn_facts *f)
{
    const bsn_sidecar *s = NULL; const bsn_container_header *h = NULL;
    const int rc = bsn_container_view(p, n, build_id, &h, NULL, NULL, &s);
    if (rc != BSN_OK) return rc;
    if (h->stage != stage) return BSN_E_CONTAINER;
    memset(f, 0, sizeof *f);
    memcpy(f->slot_mask, s->slot_mask, sizeof f->slot_mask);
    memcpy(f->texel_mask, s->texel_mask, sizeof f->texel_mask);
    f->stex_hi = s->stex_hi; f->caps = s->caps;
    f->heap = (s->flags & BSN_SC_HEAP_SET) != 0; f->index1 = (s->flags & BSN_SC_INDEX1) != 0;
    f->tess = (s->flags & BSN_SC_TESSELLATION) != 0;
    f->tpush = (s->flags & BSN_SC_TABLE_PUSH) != 0;
    f->samph = (s->flags & BSN_SC_SAMPLER_HEAP) != 0;
    f->align_mask = s->align_mask; f->align_req = s->align_req; f->align_untraceable = s->align_untraceable;
    memcpy(f->local_size, s->local_size, sizeof f->local_size);
    memcpy(f->vertex_input_kind, s->vertex_input_kind, sizeof f->vertex_input_kind);
    const uint32_t own = s->set & 1u;
    memcpy(f->declared[0], s->declared[own], sizeof f->declared[0]);
    memcpy(f->declared[1], s->declared[own ^ 1u], sizeof f->declared[1]);
    f->entry = s->entry[0] && memchr(s->entry, 0, sizeof s->entry) ? s->entry : NULL;
    return f->entry ? BSN_OK : BSN_E_CONTAINER;
}
// A container's constexpr samplers (rule R6), bounds-checked against the sidecar; NULL and *n = 0 when none or malformed.
static inline const bsn_sampler *nvmtl_bsn_samplers(const void *p, size_t n, uint32_t *count)
{
    const bsn_sidecar *s = NULL; const bsn_container_header *h = NULL;
    *count = 0;
    if (nvmtl_blob_kind(p, n) != NVMTL_BLOB_CONTAINER || bsn_container_view(p, n, NULL, &h, NULL, NULL, &s) != BSN_OK) return NULL;
    const uint64_t end = (uint64_t)s->samplers_offset + (uint64_t)s->n_samplers * sizeof(bsn_sampler);
    if (!s->n_samplers || (s->samplers_offset & 7) || end > h->sidecar_size) return NULL;
    *count = s->n_samplers;
    return (const bsn_sampler *)((const char *)s + s->samplers_offset);
}
// The device features nvmtl_spirv_ok checks, by BSN_CAP_* bit (rule R4). Returns the first capability the device
// lacks, or 0.
typedef struct { int float16, storage16, uniform_storage16, vk_memory_model, vk_device_scope, coop_matrix, int64_atomics; } nvmtl_bsn_device;
static inline uint32_t nvmtl_bsn_caps_missing(uint32_t caps, const nvmtl_bsn_device *d)
{
    const struct { uint32_t bit; int have; } T[] = {
        { BSN_CAP_FLOAT16, d->float16 }, { BSN_CAP_STORAGE16, d->storage16 }, { BSN_CAP_UNIFORM_STORAGE16, d->uniform_storage16 },
        { BSN_CAP_VK_MEMORY_MODEL, d->vk_memory_model }, { BSN_CAP_VK_DEVICE_SCOPE, d->vk_device_scope },
        { BSN_CAP_COOP_MATRIX, d->coop_matrix }, { BSN_CAP_INT64_ATOMICS, d->int64_atomics } };
    for (unsigned i = 0; i < sizeof T / sizeof T[0]; i++) if ((caps & T[i].bit) && !T[i].have) return T[i].bit;
    return 0;
}
// MTL stage name -> enum bsn_stage, or -1 (mesh, object, visible, post-tessellation: not carried).
static inline int nvmtl_bsn_stage_of(const char *stage)
{
    if (!stage) return -1;
    if (!strcmp(stage, "vertex")) return BSN_STAGE_VERTEX;
    if (!strcmp(stage, "fragment")) return BSN_STAGE_FRAGMENT;
    if (!strcmp(stage, "kernel")) return BSN_STAGE_KERNEL;
    return -1;
}
// The options of one compile (rules R5, R7): render stages SAFE; a kernel at one local size with the dispatch's
// threadgroup(n) lengths (n_lengths 0..32), SAFE when asked (align guard).
static inline void nvmtl_bsn_options_for(int stage, const uint32_t local[3], const uint32_t *lengths, uint32_t n_lengths,
                                         int safe, bsn_options *o)
{
    memset(o, 0, sizeof *o);
    o->size = sizeof *o;
    if (stage != BSN_STAGE_KERNEL) { o->flags = BSN_OPT_SAFE_ALIGN; return; }
    o->flags = safe ? BSN_OPT_SAFE_ALIGN : 0;
    for (int i = 0; i < 3; i++) o->local_size[i] = local && local[i] ? local[i] : 1;
    if (n_lengths > 32) n_lengths = 32;
    o->n_threadgroup_lengths = n_lengths;
    for (uint32_t i = 0; i < n_lengths; i++) o->threadgroup_lengths[i] = lengths ? lengths[i] : 0;
}
// #105 N4: one pixel-coordinate sampler state, as the names BigSurfMTLSamplerState's _pixelState holds
// (NVMTLDevice.m newSamplerStateWithDescriptor), into bsn_options.pixel_samplers[slot]. Every axis's address in Metal
// numbering order of those names; the border colour counts only when an axis clamps to the border. 0, or -1 for a slot
// outside the 16 sampler arguments or a name the plugin does not write.
static inline int nvmtl_route_name_index(const char *v, const char *const *names, int n)
{
    for (int i = 0; v && i < n; i++) if (!strcmp(v, names[i])) return i;
    return -1;
}
static inline int nvmtl_bsn_pixel_sampler(bsn_options *o, uint32_t slot, const char *min_filter, const char *mag_filter,
                                          const char *mip_filter, const char *const address[3], const char *border,
                                          const char *compare, uint32_t anisotropy, float lod_min, float lod_max)
{
    static const char *const filters[] = { "Nearest", "Linear" }, *const mips[] = { "None", "Nearest", "Linear" },
        *const addrs[] = { "ClampToEdge", "MirrorClampToEdge", "Repeat", "MirroredRepeat", "ClampToZero", "ClampToBorder" },
        *const borders[] = { "TransparentBlack", "OpaqueBlack", "OpaqueWhite" },
        *const compares[] = { "None", "Less", "Equal", "LessEqual", "Greater", "NotEqual", "GreaterEqual", "Always" };
    static const uint8_t addr_code[6] = { 1, 4, 2, 3, 0, 0 };   /* bsn_sampler: zero or border 0, edge 1, repeat 2, mirrored 3, mirror edge 4 */
    const int mn = nvmtl_route_name_index(min_filter, filters, 2), mg = nvmtl_route_name_index(mag_filter, filters, 2);
    const int mp = nvmtl_route_name_index(mip_filter, mips, 3), bc = nvmtl_route_name_index(border, borders, 3);
    const int cf = nvmtl_route_name_index(compare, compares, 8);
    if (slot >= 16 || mn < 0 || mg < 0 || mp < 0 || bc < 0 || cf < 0) return -1;
    bsn_sampler *p = &o->pixel_samplers[slot];
    memset(p, 0, sizeof *p);
    int to_border = 0;
    for (int i = 0; i < 3; i++) {
        const int a = nvmtl_route_name_index(address[i], addrs, 6);
        if (a < 0) return -1;
        p->address[i] = addr_code[a]; to_border |= a == 5;
    }
    p->slot = slot; p->pixel_coords = 1;
    p->min_linear = (uint8_t)mn; p->mag_linear = (uint8_t)mg; p->mip_filter = (uint8_t)mp;
    p->compare = (uint8_t)(cf ? cf : 8); p->anisotropy = (uint8_t)(anisotropy > 16 ? 16 : anisotropy ? anisotropy : 1);
    p->border = (uint8_t)(to_border ? bc : 0); p->min_lod = lod_min; p->max_lod = lod_max;
    o->pixel_sampler_mask |= 1u << slot;
    return 0;
}
#endif
