// nvmtl_tex_park.h: dead Private render-target textures' images, kept for the next texture of the same shape
// (PLAN-rest R6, #100 D4: newTextureWithDescriptor: cost CoreAnimation 0.3 ms and more per frame).
//
// An entry is taken only by a texture whose key equals its own in every field, so a taken image has the size, format,
// levels, layers, samples, type, storage use, alpha-8 view and Metal usage a new one would have. take() hands out the
// newest entry of the key and removes it; put() adds one and evicts oldest first while the park holds more than
// NVMTL_TEX_PARK_N entries or cap bytes; expire() drops entries older than NVMTL_TEX_PARK_AGE_NS; drain() empties it;
// trim() drops the oldest until at most `keep` bytes are left (#978: memory pressure).
// Every function that removes entries writes them to `out` (room for NVMTL_TEX_PARK_OUT) for the caller to destroy
// outside its lock, at most NVMTL_TEX_PARK_OUT per call: expire(), drain() and trim() are called again while they return
// NVMTL_TEX_PARK_OUT, put() again while it returns -2. Plain C; the caller serialises calls.
//
// #970: a window scene (Stage Manager, Mission Control) makes and drops about 290 render targets of distinct sizes, so
// the 128 entries the park held before dropped most of them and the next scene took them from the kernel again (run
// 1121h). The park holds up to 4096 entries in a pool: one list in parking order (oldest first, for eviction and
// expiry); one node per distinct key, found by a hash of the key, with the key's entries newest first (take); and one
// list per (bucket, memory type) over the bucket-sized entries, oldest first (take_bucket). Index 0 is "none", so a
// zeroed park is an empty one. NVMTL_TEX_PARK_STEP() counts each chain step and eviction (tests/TexParkTests.cpp budgets).
//
// #922 SM2 (bigsurf-metal-opt 0x800): an entry whose memory is one size bucket (nvmtl_tex_park_bucket) also gives
// that memory to a texture of another key in its bucket (nvmtl_tex_park_take_bucket); the caller destroys the rest.
//
// Contents: a taken image holds what its last texture left. It is marked, and its first use clears it to zero unless
// that use writes all of it (nvmtl_tex_park_pass_rule for a render pass attachment).

#ifndef NVMTL_TEX_PARK_H
#define NVMTL_TEX_PARK_H

#include <stdint.h>
#include <string.h>

#ifndef NVMTL_TEX_PARK_ITEM
#define NVMTL_TEX_PARK_ITEM uint64_t
#endif
#ifndef NVMTL_TEX_PARK_STEP
#define NVMTL_TEX_PARK_STEP() ((void)0)
#endif
#define NVMTL_TEX_PARK_N      4096u   /* entries at most (#970; 128 before) */
#define NVMTL_TEX_PARK_OUT    32u     /* entries one call removes at most: the room of every `out` */
#define NVMTL_TEX_PARK_KH     4096u   /* key hash slots (a power of two) */
#define NVMTL_TEX_PARK_MT     32u     /* memory types (VK_MAX_MEMORY_TYPES) */
#define NVMTL_TEX_PARK_BS     26u     /* nvmtl_tex_park_bucket's 25 sizes, then one slot for any other size */
#define NVMTL_TEX_PARK_AGE_NS 30000000000ull

// storage: the texture asked for shader writes; a8: the image's view reads R as alpha (MTLPixelFormatA8Unorm).
typedef struct { uint32_t w, h, fmt, mips, layers, samples, mtl_type, storage, a8, usage; } nvmtl_tex_park_key;
// mtype1: memory type + 1 of an item whose memory is one size bucket (bytes == nvmtl_tex_park_bucket(bytes)), 0 when
// its memory is not bucket-sized; only such an entry gives its memory to a texture of another key (#922 SM2).
// older/newer: parking order (newer links a free slot); kn: its key's node; kprev/knext: the key's entries (knext is
// older); bprev/bnext: its bucket list (bprev is older).
typedef struct { nvmtl_tex_park_key key; uint64_t bytes, at; uint32_t mtype1; uint32_t older, newer, kn, kprev, knext, bprev, bnext;
                 NVMTL_TEX_PARK_ITEM item; } nvmtl_tex_park_entry;
// A distinct key: its newest entry, and its neighbours in the hash slot's chain (next links a free node).
typedef struct { nvmtl_tex_park_key key; uint32_t newest, prev, next; } nvmtl_tex_park_knode;
typedef struct {
    nvmtl_tex_park_entry e[NVMTL_TEX_PARK_N + 1];   // e[0] and kn[0] unused
    nvmtl_tex_park_knode kn[NVMTL_TEX_PARK_N + 1];
    uint32_t khead[NVMTL_TEX_PARK_KH];              // first node of each key slot
    uint32_t bhead[NVMTL_TEX_PARK_BS * NVMTL_TEX_PARK_MT], btail[NVMTL_TEX_PARK_BS * NVMTL_TEX_PARK_MT];   // newest, oldest
    uint32_t oldest, newest, free, used, kfree, kused;   // used: slots ever handed out; free: returned slots
    unsigned n; uint64_t bytes, cap;
} nvmtl_tex_park;

static inline int nvmtl_tex_park_key_eq(const nvmtl_tex_park_key *a, const nvmtl_tex_park_key *b)
{
    return a->w == b->w && a->h == b->h && a->fmt == b->fmt && a->mips == b->mips && a->layers == b->layers &&
           a->samples == b->samples && a->mtl_type == b->mtl_type && a->storage == b->storage && a->a8 == b->a8 &&
           a->usage == b->usage;
}
static inline uint32_t nvmtl_tex_park_mix(uint64_t h)
{
    h ^= h >> 33; h *= 0xff51afd7ed558ccdull; h ^= h >> 33; h *= 0xc4ceb9fe1a85ec53ull; h ^= h >> 33;
    return (uint32_t)h;
}
static inline uint32_t nvmtl_tex_park_khash(const nvmtl_tex_park_key *k)
{
    const uint32_t f[10] = { k->w, k->h, k->fmt, k->mips, k->layers, k->samples, k->mtl_type, k->storage, k->a8, k->usage };
    uint64_t h = 0x9e3779b97f4a7c15ull;
    for (unsigned i = 0; i < 10; i++) h = (h ^ f[i]) * 0x100000001b3ull;
    return nvmtl_tex_park_mix(h) & (NVMTL_TEX_PARK_KH - 1);
}
// The bucket list of (bytes, mtype1): each size nvmtl_tex_park_bucket returns has its own (4 KB, 8 KB .. 4 MB, 6 MB,
// 8 MB, then 10 .. 64 MB by quarters of a power of two), and any other size shares the last.
static inline uint32_t nvmtl_tex_park_bslot(uint64_t bytes, uint32_t mtype1)
{
    const uint64_t mb = 1ull << 20;
    uint32_t i = NVMTL_TEX_PARK_BS - 1;
    if (bytes >= 4096 && bytes <= 4 * mb && !(bytes & (bytes - 1))) i = (uint32_t)__builtin_ctzll(bytes) - 12;   // 0 .. 10
    else if (bytes == 6 * mb) i = 11;
    else if (bytes == 8 * mb) i = 12;
    else if (bytes > 8 * mb && bytes <= 64 * mb) {
        uint64_t base = 8 * mb; uint32_t j = 0; while (base * 2 < bytes) { base <<= 1; j++; }   // base < bytes <= 2 * base
        const uint64_t q = base / 4;
        if (!((bytes - base) % q)) i = 12 + 4 * j + (uint32_t)((bytes - base) / q);   // 13 .. 24
    }
    return i * NVMTL_TEX_PARK_MT + ((mtype1 - 1) & (NVMTL_TEX_PARK_MT - 1));
}
static inline void nvmtl_tex_park_init(nvmtl_tex_park *p, uint64_t cap) { memset(p, 0, sizeof *p); p->cap = cap; }
static inline void nvmtl_tex_park_remove(nvmtl_tex_park *p, uint32_t k, NVMTL_TEX_PARK_ITEM *out)
{
    nvmtl_tex_park_entry *x = &p->e[k];
    *out = x->item; p->bytes -= x->bytes; p->n--;
    if (x->older) p->e[x->older].newer = x->newer; else p->oldest = x->newer;
    if (x->newer) p->e[x->newer].older = x->older; else p->newest = x->older;
    nvmtl_tex_park_knode *kn = &p->kn[x->kn];
    if (x->kprev) p->e[x->kprev].knext = x->knext; else kn->newest = x->knext;
    if (x->knext) p->e[x->knext].kprev = x->kprev;
    if (!kn->newest) {   // the key's last entry: its node goes
        if (kn->prev) p->kn[kn->prev].next = kn->next; else p->khead[nvmtl_tex_park_khash(&kn->key)] = kn->next;
        if (kn->next) p->kn[kn->next].prev = kn->prev;
        kn->next = p->kfree; p->kfree = x->kn;
    }
    if (x->mtype1) {
        const uint32_t h = nvmtl_tex_park_bslot(x->bytes, x->mtype1);
        if (x->bnext) p->e[x->bnext].bprev = x->bprev; else p->bhead[h] = x->bprev;
        if (x->bprev) p->e[x->bprev].bnext = x->bnext; else p->btail[h] = x->bnext;
    }
    x->newer = p->free; p->free = k;
}
// The node of the key, or 0.
static inline uint32_t nvmtl_tex_park_knode_find(const nvmtl_tex_park *p, const nvmtl_tex_park_key *key, uint32_t h)
{
    for (uint32_t n = p->khead[h]; n; n = p->kn[n].next) {
        NVMTL_TEX_PARK_STEP();
        if (nvmtl_tex_park_key_eq(&p->kn[n].key, key)) return n;
    }
    return 0;
}
// 1 and the newest entry of the key in *out, or 0.
static inline int nvmtl_tex_park_take(nvmtl_tex_park *p, const nvmtl_tex_park_key *key, NVMTL_TEX_PARK_ITEM *out)
{
    const uint32_t n = nvmtl_tex_park_knode_find(p, key, nvmtl_tex_park_khash(key));
    if (!n) return 0;
    nvmtl_tex_park_remove(p, p->kn[n].newest, out);
    return 1;
}
// Parks the item; the evicted entries go to out. Returns their count; -1 when the item alone is over the cap (not
// parked, nothing evicted: the caller destroys it); -2 when NVMTL_TEX_PARK_OUT entries went to out and more must go
// (not parked yet: the caller destroys them and calls again).
static inline int nvmtl_tex_park_put_typed(nvmtl_tex_park *p, const nvmtl_tex_park_key *key, NVMTL_TEX_PARK_ITEM item,
                                           uint64_t bytes, uint32_t mtype1, uint64_t now, NVMTL_TEX_PARK_ITEM *out)
{
    if (bytes > p->cap) return -1;
    int n = 0;
    while (p->n && (p->n >= NVMTL_TEX_PARK_N || p->bytes + bytes > p->cap)) {
        if (n == (int)NVMTL_TEX_PARK_OUT) return -2;
        NVMTL_TEX_PARK_STEP();
        nvmtl_tex_park_remove(p, p->oldest, &out[n++]);
    }
    const uint32_t kh = nvmtl_tex_park_khash(key);
    uint32_t kn = nvmtl_tex_park_knode_find(p, key, kh);
    if (!kn) {   // a node for the key, first in its slot
        kn = p->kfree;
        if (kn) p->kfree = p->kn[kn].next; else kn = ++p->kused;
        p->kn[kn] = (nvmtl_tex_park_knode){ .key = *key, .next = p->khead[kh] };
        if (p->khead[kh]) p->kn[p->khead[kh]].prev = kn;
        p->khead[kh] = kn;
    }
    uint32_t k = p->free;
    if (k) p->free = p->e[k].newer; else k = ++p->used;
    nvmtl_tex_park_entry *x = &p->e[k];
    *x = (nvmtl_tex_park_entry){ .key = *key, .bytes = bytes, .at = now, .mtype1 = mtype1, .older = p->newest, .kn = kn,
                                 .knext = p->kn[kn].newest, .item = item };
    if (p->newest) p->e[p->newest].newer = k; else p->oldest = k;
    p->newest = k;
    if (x->knext) p->e[x->knext].kprev = k;
    p->kn[kn].newest = k;
    if (mtype1) {
        const uint32_t bh = nvmtl_tex_park_bslot(bytes, mtype1);
        x->bprev = p->bhead[bh]; if (x->bprev) p->e[x->bprev].bnext = k; else p->btail[bh] = k;
        p->bhead[bh] = k;
    }
    p->n++; p->bytes += bytes;
    return n;
}
static inline int nvmtl_tex_park_put(nvmtl_tex_park *p, const nvmtl_tex_park_key *key, NVMTL_TEX_PARK_ITEM item,
                                     uint64_t bytes, uint64_t now, NVMTL_TEX_PARK_ITEM *out)
{
    return nvmtl_tex_park_put_typed(p, key, item, bytes, 0, now, out);
}

// #922 SM2: the size bucket of an allocation, iris's bucket_for_size (refs/mesa-xe/src/gallium/drivers/iris/
// iris_bufmgr.c, init_cache_buckets): 4 KB, then powers of two up to 4 MB, 6 MB, 8 MB, then four buckets per power of
// two (1, 1.25, 1.5, 1.75 times it) up to 64 MB. Returns the bucket's size (>= size), or 0 for 0 and above 64 MB, which
// iris does not cache either.
static inline uint64_t nvmtl_tex_park_bucket(uint64_t size)
{
    const uint64_t mb = 1ull << 20;
    if (!size || size > 64 * mb) return 0;
    if (size <= 4096) return 4096;
    if (size <= 4 * mb) { uint64_t b = 8192; while (b < size) b <<= 1; return b; }
    if (size <= 6 * mb) return 6 * mb;
    if (size <= 8 * mb) return 8 * mb;
    uint64_t base = 8 * mb; while (base * 2 <= size) base <<= 1;   // base <= size < 2 * base
    const uint64_t q = base / 4, k = (size - base + q - 1) / q;   // DIV_ROUND_UP, 0..4
    return base + k * q;
}
// #922 SM2: a texture of another key takes the memory of the oldest entry whose memory is exactly the bucket `bucket`
// (never a smaller or larger one) of memory type mtype1 - 1, as iris takes a freed BO from its size's bucket. The
// oldest goes first: it is the nearest to expiry and the least likely to be asked for by its own key. 1 and the
// entry's item in *out (the caller keeps its memory and destroys the rest), or 0.
static inline int nvmtl_tex_park_take_bucket(nvmtl_tex_park *p, uint64_t bucket, uint32_t mtype1, NVMTL_TEX_PARK_ITEM *out)
{
    if (!bucket || !mtype1) return 0;
    for (uint32_t k = p->btail[nvmtl_tex_park_bslot(bucket, mtype1)]; k; k = p->e[k].bnext) {
        NVMTL_TEX_PARK_STEP();
        if (p->e[k].mtype1 == mtype1 && p->e[k].bytes == bucket) { nvmtl_tex_park_remove(p, k, out); return 1; }
    }
    return 0;
}
// Entries parked more than `age` ns before `now` go, oldest first. The caller that keeps its entries whatever their age
// (the compositor, #978) does not call it.
static inline unsigned nvmtl_tex_park_expire_age(nvmtl_tex_park *p, uint64_t now, uint64_t age, NVMTL_TEX_PARK_ITEM *out)
{
    unsigned n = 0;
    while (p->n && n < NVMTL_TEX_PARK_OUT && now - p->e[p->oldest].at > age) nvmtl_tex_park_remove(p, p->oldest, &out[n++]);
    return n;
}
static inline unsigned nvmtl_tex_park_expire(nvmtl_tex_park *p, uint64_t now, NVMTL_TEX_PARK_ITEM *out)
{
    return nvmtl_tex_park_expire_age(p, now, NVMTL_TEX_PARK_AGE_NS, out);
}
// #978: the oldest entries go while the park holds more than `keep` bytes (0 empties it); one step each.
static inline unsigned nvmtl_tex_park_trim(nvmtl_tex_park *p, uint64_t keep, NVMTL_TEX_PARK_ITEM *out)
{
    unsigned n = 0;
    while (p->n && n < NVMTL_TEX_PARK_OUT && p->bytes > keep) { NVMTL_TEX_PARK_STEP(); nvmtl_tex_park_remove(p, p->oldest, &out[n++]); }
    return n;
}
static inline unsigned nvmtl_tex_park_drain(nvmtl_tex_park *p, NVMTL_TEX_PARK_ITEM *out)
{
    unsigned n = 0;
    while (p->n && n < NVMTL_TEX_PARK_OUT) nvmtl_tex_park_remove(p, p->oldest, &out[n++]);
    return n;
}

// A base-level, single-layer colour clear covers all texels only for these image shapes.
static inline int nvmtl_tex_park_single_subresource(uint32_t mips, uint32_t layers, uint32_t mtl_type)
{
    return mips <= 1 && layers <= 1 && mtl_type != 7;
}

// The first render pass that uses a taken (marked) image as a colour or resolve attachment. whole: the image has one
// level and one layer, is not 3D, and the pass's render area covers the attachment. A whole image whose attachment
// loads (Load, or DontCare kept as Load) is loaded as cleared to zero instead; a whole image cleared by the pass needs
// nothing; any other image is cleared to zero before the pass. The mark is dropped in every case.
enum { NVMTL_TEX_PARK_PASS_NOTHING, NVMTL_TEX_PARK_PASS_LOAD_AS_CLEAR, NVMTL_TEX_PARK_PASS_CLEAR_FIRST };
static inline int nvmtl_tex_park_pass_rule(uint32_t mips, uint32_t layers, uint32_t mtl_type, uint32_t att_w, uint32_t att_h,
                                           uint32_t area_w, uint32_t area_h, int loads)
{
    const int whole = nvmtl_tex_park_single_subresource(mips, layers, mtl_type) && att_w <= area_w && att_h <= area_h;
    if (!whole) return NVMTL_TEX_PARK_PASS_CLEAR_FIRST;
    return loads ? NVMTL_TEX_PARK_PASS_LOAD_AS_CLEAR : NVMTL_TEX_PARK_PASS_NOTHING;
}
#endif
