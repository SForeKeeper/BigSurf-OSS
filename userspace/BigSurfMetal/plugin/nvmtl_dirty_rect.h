/*
 * BigSurf Metal plugin: the part of a surface-backed image written since it was last published.
 * Rects are half-open texel ranges [x0,x1) x [y0,y1) on level 0, layer 0.
 */

#ifndef NVMTL_DIRTY_RECT_H
#define NVMTL_DIRTY_RECT_H
#include <stdint.h>
#include <stdlib.h>

typedef struct { uint32_t x0, y0, x1, y1; } nvmtl_rect;

static inline nvmtl_rect nvmtl_rect_empty(void) { nvmtl_rect r = { UINT32_MAX, UINT32_MAX, 0, 0 }; return r; }
static inline nvmtl_rect nvmtl_rect_full(void)  { nvmtl_rect r = { 0, 0, UINT32_MAX, UINT32_MAX }; return r; }
static inline int nvmtl_rect_is_empty(nvmtl_rect r) { return r.x0 >= r.x1 || r.y0 >= r.y1; }
static inline nvmtl_rect nvmtl_rect_xywh(uint64_t x, uint64_t y, uint64_t w, uint64_t h)
{
    const uint64_t x1 = x + w, y1 = y + h;
    nvmtl_rect r = { x > UINT32_MAX ? UINT32_MAX : (uint32_t)x, y > UINT32_MAX ? UINT32_MAX : (uint32_t)y,
                     x1 > UINT32_MAX ? UINT32_MAX : (uint32_t)x1, y1 > UINT32_MAX ? UINT32_MAX : (uint32_t)y1 };
    return w && h ? r : nvmtl_rect_empty();
}
static inline void nvmtl_rect_union(nvmtl_rect *a, nvmtl_rect b)
{
    if (nvmtl_rect_is_empty(b)) return;
    if (nvmtl_rect_is_empty(*a)) { *a = b; return; }
    if (b.x0 < a->x0) a->x0 = b.x0;
    if (b.y0 < a->y0) a->y0 = b.y0;
    if (b.x1 > a->x1) a->x1 = b.x1;
    if (b.y1 > a->y1) a->y1 = b.y1;
}

/* What a command buffer, and each part it seals, writes of each surface (#421): the root texture (kept alive by the
 * buffer's or the part's surface set) -> the union of its write rects. A table of a few entries, searched linearly; it
 * grows by doubling, so an encoder that writes a surface already listed allocates nothing. A surface the table could
 * not take (allocation failed) reads back as written in full. */
typedef struct { const void *key; nvmtl_rect r; } nvmtl_rect_ent;
typedef struct { nvmtl_rect_ent *v; uint32_t n, cap; } nvmtl_rect_tab;
static inline void nvmtl_rect_tab_add(nvmtl_rect_tab *t, const void *key, nvmtl_rect r)
{
    for (uint32_t i = 0; i < t->n; i++) if (t->v[i].key == key) { nvmtl_rect_union(&t->v[i].r, r); return; }
    if (t->n == t->cap) {
        uint32_t cap = t->cap ? t->cap * 2 : 8;
        nvmtl_rect_ent *v = (nvmtl_rect_ent *)realloc(t->v, cap * sizeof *v);
        if (!v) return;
        t->v = v; t->cap = cap;
    }
    t->v[t->n].key = key; t->v[t->n].r = nvmtl_rect_empty(); nvmtl_rect_union(&t->v[t->n].r, r); t->n++;
}
static inline nvmtl_rect nvmtl_rect_tab_get(const nvmtl_rect_tab *t, const void *key)
{
    for (uint32_t i = 0; i < t->n; i++) if (t->v[i].key == key) return t->v[i].r;
    return nvmtl_rect_full();
}
/* The sealed part takes the buffer's table; the buffer starts an empty one. */
static inline nvmtl_rect_tab nvmtl_rect_tab_take(nvmtl_rect_tab *t)
{
    nvmtl_rect_tab out = *t; t->v = NULL; t->n = t->cap = 0;
    return out;
}
static inline void nvmtl_rect_tab_free(nvmtl_rect_tab *t) { free(t->v); t->v = NULL; t->n = t->cap = 0; }

/* What a publication reads back from a w x h image: 0 nothing, 1 the rect in *out (x, y, width, height), 2 the whole image.
 * The first publication of a surface and block-compressed images read everything. */
static inline int nvmtl_publish_region(nvmtl_rect dirty, int published_before, uint32_t w, uint32_t h,
                                       uint32_t bw, uint32_t bh, uint32_t out[4])
{
    if (!published_before || bw > 1 || bh > 1) return 2;
    if (dirty.x1 > w) dirty.x1 = w;
    if (dirty.y1 > h) dirty.y1 = h;
    if (nvmtl_rect_is_empty(dirty)) return 0;
    if (!dirty.x0 && !dirty.y0 && dirty.x1 == w && dirty.y1 == h) return 2;
    out[0] = dirty.x0; out[1] = dirty.y0; out[2] = dirty.x1 - dirty.x0; out[3] = dirty.y1 - dirty.y0;
    return 1;
}
#endif
