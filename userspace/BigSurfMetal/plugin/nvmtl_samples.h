// SPDX-License-Identifier: MIT
#ifndef NVMTL_SAMPLES_H
#define NVMTL_SAMPLES_H
// #763: the IOSurfaces one command buffer samples, for the BigSurfEncode record, so a primary composite during a
// sweep can be attributed to the surfaces (and their IOSurface name, when WindowServer sets one) its draws read.
// Filled on the encoding thread at the first use of each surface in the buffer; a fixed set, no allocation.
#include <stdint.h>
#include <stdio.h>
#include <string.h>

#define NVMTL_SAMPLE_MAX 6
#define NVMTL_SAMPLE_NAME 16

typedef struct {
    uint32_t id;        // IOSurface ID
    uint32_t fcc;       // IOSurface pixel format (FourCC)
    uint16_t w, h;      // IOSurface size, clamped
    char name[NVMTL_SAMPLE_NAME];   // IOSurface "IOSurfaceName" when set, else empty
} nvmtl_sample;

typedef struct {
    uint8_t n;
    uint8_t overflow;   // more surfaces were read than NVMTL_SAMPLE_MAX: the record names the first ones only
    nvmtl_sample s[NVMTL_SAMPLE_MAX];
} nvmtl_samples;

static inline void nvmtl_samples_reset(nvmtl_samples *x)
{
    x->n = 0;
    x->overflow = 0;
}

// Adds a surface; an ID already present is not added again. Returns its index, or -1 for id 0, a duplicate, or when
// the set is full (then overflow is set).
static inline int nvmtl_samples_add(nvmtl_samples *x, uint32_t id, uint32_t fcc, uint32_t w, uint32_t h, const char *name)
{
    if (!id) return -1;
    for (uint8_t i = 0; i < x->n; i++) if (x->s[i].id == id) return -1;
    if (x->n >= NVMTL_SAMPLE_MAX) { x->overflow = 1; return -1; }
    nvmtl_sample *e = &x->s[x->n];
    e->id = id;
    e->fcc = fcc;
    e->w = (uint16_t)(w > UINT16_MAX ? UINT16_MAX : w);
    e->h = (uint16_t)(h > UINT16_MAX ? UINT16_MAX : h);
    if (name && name[0]) snprintf(e->name, sizeof e->name, "%s", name); else e->name[0] = 0;
    return (int)x->n++;
}

// The set as `id@WxH:fcc4:name,...` (or "-") for one log record; names are shown as a printable FourCC or hex.
static inline void nvmtl_samples_text(const nvmtl_samples *x, char *out, size_t cap)
{
    size_t k = 0;
    if (!x || !x->n) { snprintf(out, cap, "-"); return; }
    out[0] = 0;
    for (uint8_t i = 0; i < x->n && k + 1 < cap; i++) {
        char fcc[5] = "....";
        for (unsigned b = 0; b < 4; b++) {
            const unsigned char ch = (unsigned char)(x->s[i].fcc >> (24 - 8 * b));
            fcc[b] = ch >= 32 && ch < 127 ? (char)ch : '.';
        }
        const int wrote = snprintf(out + k, cap - k, "%s%u@%ux%u:%s:%s", i ? "," : "", x->s[i].id, x->s[i].w,
                                   x->s[i].h, fcc, x->s[i].name[0] ? x->s[i].name : "-");
        if (wrote < 0) break;
        k += (size_t)wrote;
    }
    if (x->overflow && k + 1 < cap) snprintf(out + k, cap - k, ",+more");
}
#endif
