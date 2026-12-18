// nvmtl_sampler_key.h: sampler descriptors interned to small ids (#100 D4 draw path DP4, DP6).
//
// newSamplerStateWithDescriptor: looks a descriptor up here and returns the state it made before for an equal one
// (Metal sampler states are immutable). A pixel-coordinate sampler also carries the id of its descriptor with
// lod_max_clamp normalised away (the "variant id"), the same normalisation nvmtl_pixel_sampler_norm applies to the
// dictionaries the sampler translator keys on. The render encoder keeps one variant id per vertex and fragment
// sampler slot; equal 32-id keys mean equal translator keys, so a draw finds its pipeline variant by the ids and
// builds the JSON key only to create a new variant. Descriptors compare bit for bit, which is never coarser than the
// JSON comparison it stands in for.
//
// Plain C; the caller serialises access to one table.

#ifndef NVMTL_SAMPLER_KEY_H
#define NVMTL_SAMPLER_KEY_H

#include <stdint.h>
#include <string.h>

typedef struct {
    uint32_t pixel;                       // 1: unnormalised (pixel) coordinates
    uint32_t min_filter, mag_filter, mip_filter;
    uint32_t address_s, address_t, address_r;
    uint32_t compare_function, max_anisotropy, border_color;
    float lod_min, lod_max;
} nvmtl_skey_desc;

#define NVMTL_SKEY_CAP   1024u            // ids 1..NVMTL_SKEY_CAP
#define NVMTL_SKEY_NONE  0u               // empty slot, or the table is full
#define NVMTL_SKEY_NOID  0xffffu          // encoder slot: a pixel sampler that has no id
#define NVMTL_SKEY_HASH  (2u * NVMTL_SKEY_CAP)
#define NVMTL_SKEY_LOD_MAX_NORM 65504.0f  // the value nvmtl_pixel_sampler_norm writes

typedef struct {
    uint32_t n;
    nvmtl_skey_desc d[NVMTL_SKEY_CAP + 1];    // d[id]
    uint16_t slot[NVMTL_SKEY_HASH];           // open addressing; 0 = free
} nvmtl_skey_table;

static inline uint32_t nvmtl_skey_hash(const nvmtl_skey_desc *d)
{
    const uint8_t *p = (const uint8_t *)d; uint32_t h = 2166136261u;
    for (size_t i = 0; i < sizeof *d; i++) h = (h ^ p[i]) * 16777619u;
    return h;
}

// The id of an equal descriptor, or NVMTL_SKEY_NONE.
static inline uint16_t nvmtl_skey_find(const nvmtl_skey_table *t, const nvmtl_skey_desc *d)
{
    for (uint32_t i = nvmtl_skey_hash(d) % NVMTL_SKEY_HASH, k = 0; k < NVMTL_SKEY_HASH; k++, i = (i + 1) % NVMTL_SKEY_HASH) {
        const uint16_t id = t->slot[i];
        if (!id) return NVMTL_SKEY_NONE;
        if (!memcmp(&t->d[id], d, sizeof *d)) return id;
    }
    return NVMTL_SKEY_NONE;
}

// The id of d, added when new; NVMTL_SKEY_NONE when the table is full (the caller then works without an id).
static inline uint16_t nvmtl_skey_intern(nvmtl_skey_table *t, const nvmtl_skey_desc *d)
{
    uint32_t i = nvmtl_skey_hash(d) % NVMTL_SKEY_HASH;
    for (uint32_t k = 0; k < NVMTL_SKEY_HASH; k++, i = (i + 1) % NVMTL_SKEY_HASH) {
        const uint16_t id = t->slot[i];
        if (!id) break;
        if (!memcmp(&t->d[id], d, sizeof *d)) return id;
    }
    if (t->n >= NVMTL_SKEY_CAP) return NVMTL_SKEY_NONE;
    const uint16_t id = (uint16_t)++t->n;
    t->d[id] = *d; t->slot[i] = id;
    return id;
}

// The variant id: the id of d with lod_max_clamp normalised, unless the normalisation is off (NVMTL_NO_SAMPKEY).
static inline uint16_t nvmtl_skey_variant(nvmtl_skey_table *t, const nvmtl_skey_desc *d, int norm_off)
{
    nvmtl_skey_desc v = *d;
    if (!norm_off) v.lod_max = NVMTL_SKEY_LOD_MAX_NORM;
    return nvmtl_skey_intern(t, &v);
}

// The encoder's sampler slots as one key: 16 vertex then 16 fragment variant ids.
typedef struct { uint16_t id[32]; } nvmtl_svar_key;

static inline void nvmtl_svar_key_make(const uint16_t v[16], const uint16_t f[16], nvmtl_svar_key *k)
{
    memcpy(k->id, v, 16 * sizeof(uint16_t)); memcpy(k->id + 16, f, 16 * sizeof(uint16_t));
}
static inline int nvmtl_svar_key_eq(const nvmtl_svar_key *a, const nvmtl_svar_key *b) { return !memcmp(a, b, sizeof *a); }
// A key stands for the translator key only when every bound pixel sampler has an id.
static inline int nvmtl_svar_key_usable(const nvmtl_svar_key *k)
{
    for (int i = 0; i < 32; i++) if (k->id[i] == NVMTL_SKEY_NOID) return 0;
    return 1;
}

#endif
