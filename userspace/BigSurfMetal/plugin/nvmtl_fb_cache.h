#ifndef NVMTL_FB_CACHE_H
#define NVMTL_FB_CACHE_H
#include <stdint.h>
#include <string.h>

// Framebuffers kept across passes and command buffers (#123 fix 2, bigsurf-metal-opt bit 0x01). A framebuffer is a
// function of the render pass compatibility class it is made for, its attachment views and its extent; an entry is
// found by exactly those. Every pipeline makes its own VkRenderPass (nvmtl_make_render_pass), built only from the
// pipeline's attachment shape: the key holds that shape (sig), not the handle, so a target whose pass is opened by a
// different pipeline of the same shape finds its framebuffer (Vulkan: a framebuffer is usable with any compatible
// render pass, and its render pass is not accessed after vkCreateFramebuffer). A resolve-shape render pass, which
// is not built from the shape alone, is keyed by its handle (rp). An entry that names a view or rp is dropped when
// that handle is destroyed (the handle can be reused by a new object), so the caller passes every destroyed view
// and render pass to nvmtl_fbc_take_ref. Handles are opaque here.
//
// Capacity and eviction (#123, 2026-11-13 space switch: 186 displaced entries): WindowServer keeps a few hundred
// targets alive across Mission Control, the space switch and the desktop, and the round-robin cache of 256 entries
// displaced live ones while in-flight command buffers' entries were still held. The cache holds 1024 entries; a full
// cache displaces the entry used longest ago. Lookups compare a 32-bit hash of each entry first.
#define NVMTL_FBC_CAP 1024u
#define NVMTL_FBC_NV  18u   /* 2 * NVMTL_NCOL + 2: colour, depth, colour resolves, depth resolve */
#define NVMTL_FBC_NCOL 8u   /* NVMTL_NCOL */
#define NVMTL_FBC_SIG (NVMTL_FBC_NCOL + 5u)   /* ncol, colour formats, resolve mask, depth format, stencil, samples */

typedef struct { const void *rp; uint32_t sig[NVMTL_FBC_SIG]; const void *v[NVMTL_FBC_NV]; uint32_t nv, w, h, layers; } nvmtl_fbc_key;
typedef struct { nvmtl_fbc_key k; void *fb; uint64_t used; } nvmtl_fbc_ent;
typedef struct { uint32_t h[NVMTL_FBC_CAP]; nvmtl_fbc_ent e[NVMTL_FBC_CAP]; uint32_t n; uint64_t tick; } nvmtl_fbc;

static inline int nvmtl_fbc_views_eq(const nvmtl_fbc_key *a, const nvmtl_fbc_key *b)
{ return a->nv == b->nv && !memcmp(a->v, b->v, a->nv * sizeof a->v[0]); }
static inline int nvmtl_fbc_key_eq(const nvmtl_fbc_key *a, const nvmtl_fbc_key *b)
{
    return a->rp == b->rp && a->w == b->w && a->h == b->h && a->layers == b->layers &&
           !memcmp(a->sig, b->sig, sizeof a->sig) && nvmtl_fbc_views_eq(a, b);
}
// FNV-1a over exactly the fields nvmtl_fbc_key_eq compares, so equal keys hash equal.
static inline uint32_t nvmtl_fbc_hash(const nvmtl_fbc_key *k)
{
    uint32_t x = 2166136261u;
#define NVMTL_FBC_MIX(p, n) do { const uint8_t *b_ = (const uint8_t *)(p); for (size_t i_ = 0; i_ < (n); i_++) { x ^= b_[i_]; x *= 16777619u; } } while (0)
    NVMTL_FBC_MIX(&k->rp, sizeof k->rp); NVMTL_FBC_MIX(k->sig, sizeof k->sig); NVMTL_FBC_MIX(k->v, k->nv * sizeof k->v[0]);
    NVMTL_FBC_MIX(&k->nv, sizeof k->nv); NVMTL_FBC_MIX(&k->w, sizeof k->w); NVMTL_FBC_MIX(&k->h, sizeof k->h);
    NVMTL_FBC_MIX(&k->layers, sizeof k->layers);
#undef NVMTL_FBC_MIX
    return x;
}
// The key of a pass: rp_shape is the resolve-shape render pass when one is used, else NULL and the pipeline's
// attachment shape (ncol colour formats cf, resolve mask, depth format or 0, stencil, samples) stands for its
// render pass. 0 when nv exceeds the key (the caller does not cache).
static inline int nvmtl_fbc_key_make(nvmtl_fbc_key *k, const void *rp_shape, uint32_t ncol, const uint32_t *cf, uint32_t rmask,
                                     uint32_t dfmt, uint32_t stencil, uint32_t samples, const void *const *views, uint32_t nv,
                                     uint32_t w, uint32_t h, uint32_t layers)
{
    memset(k, 0, sizeof *k);
    if (nv > NVMTL_FBC_NV || ncol > NVMTL_FBC_NCOL) return 0;
    k->rp = rp_shape;
    k->sig[0] = ncol;
    for (uint32_t i = 0; i < ncol; i++) k->sig[1 + i] = cf[i];
    k->sig[NVMTL_FBC_NCOL + 1] = rmask; k->sig[NVMTL_FBC_NCOL + 2] = dfmt;
    k->sig[NVMTL_FBC_NCOL + 3] = stencil; k->sig[NVMTL_FBC_NCOL + 4] = samples > 1 ? samples : 1u;
    for (uint32_t i = 0; i < nv; i++) k->v[i] = views[i];
    k->nv = nv; k->w = w; k->h = h; k->layers = layers;
    return 1;
}
// The framebuffer made for k, or NULL; a hit marks the entry as used now.
static inline void *nvmtl_fbc_find(nvmtl_fbc *c, const nvmtl_fbc_key *k)
{
    const uint32_t h = nvmtl_fbc_hash(k);
    for (uint32_t i = 0; i < c->n; i++)
        if (c->h[i] == h && nvmtl_fbc_key_eq(&c->e[i].k, k)) { c->e[i].used = ++c->tick; return c->e[i].fb; }
    return NULL;
}
// Why k (not present) misses, for the per-reason miss counters: an entry with the same views and another extent or
// layer count (EXTENT), one with the same views and extent and another attachment shape or render pass (SHAPE),
// else views no entry names together (VIEWS).
enum { NVMTL_FBC_MISS_VIEWS, NVMTL_FBC_MISS_EXTENT, NVMTL_FBC_MISS_SHAPE };
static inline int nvmtl_fbc_miss_reason(const nvmtl_fbc *c, const nvmtl_fbc_key *k)
{
    int r = NVMTL_FBC_MISS_VIEWS;
    for (uint32_t i = 0; i < c->n; i++) {
        const nvmtl_fbc_key *e = &c->e[i].k;
        if (!nvmtl_fbc_views_eq(e, k)) continue;
        if (e->w == k->w && e->h == k->h && e->layers == k->layers) return NVMTL_FBC_MISS_SHAPE;
        r = NVMTL_FBC_MISS_EXTENT;
    }
    return r;
}
// Keeps fb for k (k not present, nv <= NVMTL_FBC_NV). Returns the framebuffer the entry displaced when the cache was
// full (the entry used longest ago), NULL otherwise; the caller retires it like an uncached framebuffer.
static inline void *nvmtl_fbc_put(nvmtl_fbc *c, const nvmtl_fbc_key *k, void *fb)
{
    uint32_t s; void *old = NULL;
    if (c->n < NVMTL_FBC_CAP) s = c->n++;
    else {
        s = 0;
        for (uint32_t i = 1; i < c->n; i++) if (c->e[i].used < c->e[s].used) s = i;
        old = c->e[s].fb;
    }
    c->e[s].k = *k; c->e[s].fb = fb; c->e[s].used = ++c->tick; c->h[s] = nvmtl_fbc_hash(k);
    return old;
}
// Removes one entry whose render pass or one of whose views is h and returns its framebuffer; NULL when none is left.
static inline void *nvmtl_fbc_take_ref(nvmtl_fbc *c, const void *h)
{
    if (!h) return NULL;
    for (uint32_t i = 0; i < c->n; i++) {
        const nvmtl_fbc_key *k = &c->e[i].k;
        int hit = k->rp == h;
        for (uint32_t j = 0; !hit && j < k->nv; j++) hit = k->v[j] == h;
        if (!hit) continue;
        void *fb = c->e[i].fb;
        c->n--; c->e[i] = c->e[c->n]; c->h[i] = c->h[c->n];
        return fb;
    }
    return NULL;
}
#endif
