#ifndef NVMTL_AVIEW_H
#define NVMTL_AVIEW_H
#include <stdint.h>
#include <string.h>

// Attachment views kept with their image (#123, bigsurf-metal-opt bit 0x01). A pass whose attachment is not the
// image's own view (a mip level or slice, every colour level of a mipmapped or layered image, a layered or
// mipmapped depth image, a view format other than the image's) made a VkImageView for that pass and destroyed it
// with the command buffer; the framebuffer cache is keyed by view handles, so such a pass always made a new
// framebuffer, and the view's destruction dropped it again (2026-11-13 space switch: 8,229 framebuffers made against
// 186 displaced, so about 7,800 entries left the cache with a destroyed handle). The image keeps up to
// NVMTL_AVIEW_N such views, found by what they view; they are destroyed with the image's own view. An image whose
// slots are full makes per-pass views as before. Handles are opaque here.
#define NVMTL_AVIEW_N 8u

// fmt: the view's VkFormat; flags: NVMTL_AVIEW_DEPTH, NVMTL_AVIEW_A8; vt: the view type selector the caller uses.
enum { NVMTL_AVIEW_DEPTH = 1u, NVMTL_AVIEW_A8 = 2u };
// A key field that does not fit (a level, slice or layer count over 65535) is not kept: nvmtl_aview_key_of returns 0.
typedef struct { uint32_t fmt; uint16_t level, slice, nlayers; uint8_t vt, flags; } nvmtl_aview_key;
typedef struct { nvmtl_aview_key k[NVMTL_AVIEW_N]; void *v[NVMTL_AVIEW_N]; } nvmtl_aview_set;

static inline int nvmtl_aview_key_of(nvmtl_aview_key *k, uint32_t fmt, uint32_t level, uint32_t slice, uint32_t nlayers,
                                     uint32_t vt, uint32_t flags)
{
    memset(k, 0, sizeof *k);
    if (!nlayers) nlayers = 1;
    if (level > 0xffffu || slice > 0xffffu || nlayers > 0xffffu || vt > 0xffu || flags > 0xffu) return 0;
    k->fmt = fmt; k->level = (uint16_t)level; k->slice = (uint16_t)slice; k->nlayers = (uint16_t)nlayers;
    k->vt = (uint8_t)vt; k->flags = (uint8_t)flags;
    return 1;
}
static inline void *nvmtl_aview_find(const nvmtl_aview_set *s, const nvmtl_aview_key *k)
{
    for (uint32_t i = 0; i < NVMTL_AVIEW_N; i++) if (s->v[i] && !memcmp(&s->k[i], k, sizeof *k)) return s->v[i];
    return NULL;
}
// Keeps v for k (k not present). 1 when kept, 0 when every slot is taken (the caller retires v with its pass).
static inline int nvmtl_aview_keep(nvmtl_aview_set *s, const nvmtl_aview_key *k, void *v)
{
    for (uint32_t i = 0; v && i < NVMTL_AVIEW_N; i++) if (!s->v[i]) { s->k[i] = *k; s->v[i] = v; return 1; }
    return 0;
}
// Empties the set into out[NVMTL_AVIEW_N]; returns how many views the caller destroys.
static inline uint32_t nvmtl_aview_take_all(nvmtl_aview_set *s, void **out)
{
    uint32_t n = 0;
    for (uint32_t i = 0; i < NVMTL_AVIEW_N; i++) if (s->v[i]) out[n++] = s->v[i];
    memset(s, 0, sizeof *s);
    return n;
}
#endif
