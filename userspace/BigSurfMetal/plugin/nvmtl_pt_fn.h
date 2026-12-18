// #923 (SM3): the pass timer's account of one fragment function, Core Animation's `fixed_frag_lph_cph` in its
// specialization `Xh`: the timed passes that start with it (it is the first pipeline's fragment function), by render
// area, so WindowServer's `#428 frame stats gpu:` line gives the function's GPU ms per render-area MP in every window.
// The function is known by the names its pipeline carries (BigSurfMTLFunction's _fname and _specName); the hash of its
// SPIR-V, which changes with the translator, is only how a timed pass names it (nvk_cmdbuf.pt_fs).
// The per-MP cost falls with the area (a 1312x844 pass 1.16 ms/MP, a 2400x1622 one 0.69, a full-screen one 0.19 in
// #923's records), so the areas are kept apart: 4 MP+, 2-4 MP, 1-2 MP, under 1 MP.
#pragma once
#include <stdint.h>
#include <string.h>

#define NVMTL_PTF_NAME "fixed_frag_lph_cph"
#define NVMTL_PTF_SPEC "Xh"
enum { NVMTL_PTF_SIZES = 4, NVMTL_PTF_HASHES = 8 };
typedef struct { uint64_t n[NVMTL_PTF_SIZES], ns[NVMTL_PTF_SIZES], px[NVMTL_PTF_SIZES]; } nvmtl_ptf_stats;
// The hashes the function has in this process (one per build of it: a route change or a fallback gives another).
typedef struct { uint32_t fs[NVMTL_PTF_HASHES]; unsigned n; } nvmtl_ptf_watch;

static inline int nvmtl_ptf_is(const char *fname, const char *spec)
{ return fname && spec && !strcmp(fname, NVMTL_PTF_NAME) && !strcmp(spec, NVMTL_PTF_SPEC); }
static inline int nvmtl_ptf_watched(const nvmtl_ptf_watch *w, uint32_t fs)
{
    for (unsigned i = 0; fs && i < w->n; i++) if (w->fs[i] == fs) return 1;
    return 0;
}
static inline void nvmtl_ptf_watch_add(nvmtl_ptf_watch *w, uint32_t fs)
{ if (fs && !nvmtl_ptf_watched(w, fs) && w->n < NVMTL_PTF_HASHES) w->fs[w->n++] = fs; }
static inline unsigned nvmtl_ptf_size(uint64_t px)
{ return px >= 4000000ull ? 0u : px >= 2000000ull ? 1u : px >= 1000000ull ? 2u : 3u; }
// One timed pass: first_fs is the fragment function of the first pipeline set in it, ns its GPU time, px its render area.
static inline void nvmtl_ptf_add(nvmtl_ptf_stats *s, const nvmtl_ptf_watch *w, uint32_t first_fs, uint64_t ns, uint64_t px)
{
    if (!nvmtl_ptf_watched(w, first_fs)) return;
    const unsigned z = nvmtl_ptf_size(px);
    s->n[z]++; s->ns[z] += ns; s->px[z] += px;
}
