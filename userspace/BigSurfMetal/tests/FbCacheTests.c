#include <assert.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include "../plugin/nvmtl_fb_cache.h"
#include "../plugin/nvmtl_aview.h"

#define H(n) ((const void *)(uintptr_t)(n))

// A resolve-shape pass: keyed by its render pass handle.
static nvmtl_fbc_key key(uintptr_t rp, uintptr_t v0, uintptr_t v1, uint32_t nv, uint32_t w, uint32_t h)
{
    nvmtl_fbc_key k; const void *v[2] = { H(v0), H(v1) }; const uint32_t cf[1] = { 44 };
    assert(nvmtl_fbc_key_make(&k, H(rp), 1, cf, 1, 0, 0, 4, v, nv, w, h, 1));
    return k;
}
// A pipeline's own render pass: keyed by its attachment shape (1 colour of format fmt, no depth, 1 sample).
static nvmtl_fbc_key skey(uint32_t fmt, uintptr_t v0, uint32_t w, uint32_t h)
{
    nvmtl_fbc_key k; const void *v[1] = { H(v0) }; const uint32_t cf[1] = { fmt };
    assert(nvmtl_fbc_key_make(&k, NULL, 1, cf, 0, 0, 0, 1, v, 1, w, h, 1));
    return k;
}

int main(void) {
    static nvmtl_fbc c;
    {   // Found by render pass, views and extent; any one differing misses.
        nvmtl_fbc_key k = key(1, 10, 11, 2, 418, 211);
        assert(!nvmtl_fbc_find(&c, &k));
        assert(!nvmtl_fbc_put(&c, &k, (void *)H(100)));
        assert(nvmtl_fbc_find(&c, &k) == H(100));
        nvmtl_fbc_key o = k; o.rp = H(2);    assert(!nvmtl_fbc_find(&c, &o));
        o = k; o.v[1] = H(12);               assert(!nvmtl_fbc_find(&c, &o));
        o = k; o.nv = 1;                     assert(!nvmtl_fbc_find(&c, &o));
        o = k; o.w = 2880;                   assert(!nvmtl_fbc_find(&c, &o));
        o = k; o.layers = 2;                 assert(!nvmtl_fbc_find(&c, &o));
        o = k; o.v[5] = H(99);               assert(nvmtl_fbc_find(&c, &o) == H(100));   // past nv: not part of the key
        o = k; o.sig[1] = 50;                assert(!nvmtl_fbc_find(&c, &o));
        nvmtl_fbc_key big; const void *v[NVMTL_FBC_NV + 1] = { 0 }; const uint32_t cf[1] = { 44 };
        assert(!nvmtl_fbc_key_make(&big, NULL, 1, cf, 0, 0, 0, 1, v, NVMTL_FBC_NV + 1, 8, 8, 1));   // not cached
    }
    {   // The space-switch pattern that missed: each frame the same targets are opened by whichever pipeline draws
        // first, every pipeline with a render pass of its own. Keyed by the shape, frame 1 makes one framebuffer per
        // target and every later frame finds them all, whichever pipeline opens the pass.
        static nvmtl_fbc s;
        enum { TARGETS = 40, FRAMES = 30 };
        unsigned made = 0, hit = 0;
        for (unsigned f = 0; f < FRAMES; f++)
            for (unsigned t = 0; t < TARGETS; t++) {
                const uint32_t fmt = t % 3 ? 44u : 97u;   // B8G8R8A8_UNORM targets and some RGBA16F ones
                nvmtl_fbc_key k = skey(fmt, 3000 + t, 418 + t, 211);
                if (nvmtl_fbc_find(&s, &k)) hit++;
                else { assert(!nvmtl_fbc_put(&s, &k, (void *)H(8000 + t))); made++; }
            }
        assert(made == TARGETS && hit == TARGETS * (FRAMES - 1) && s.n == TARGETS);
        // Same views, another attachment shape (a format view of the target): a different framebuffer.
        nvmtl_fbc_key other = skey(50, 3000, 418, 211);
        assert(!nvmtl_fbc_find(&s, &other));
        // A shape-keyed entry is never dropped by a render pass handle, only by its views.
        assert(!nvmtl_fbc_take_ref(&s, H(1)) && nvmtl_fbc_take_ref(&s, H(3000)) == H(8000) && s.n == TARGETS - 1);
    }
    {   // A destroyed view or render pass takes every framebuffer naming it, one per call, and nothing else.
        nvmtl_fbc_key a = key(1, 20, 0, 1, 64, 64), b = key(3, 20, 0, 1, 64, 64), d = key(3, 21, 0, 1, 64, 64);
        nvmtl_fbc_put(&c, &a, (void *)H(101)); nvmtl_fbc_put(&c, &b, (void *)H(102)); nvmtl_fbc_put(&c, &d, (void *)H(103));
        assert(c.n == 4);
        const void *x = nvmtl_fbc_take_ref(&c, H(20)), *y = nvmtl_fbc_take_ref(&c, H(20));
        assert(((x == H(101) && y == H(102)) || (x == H(102) && y == H(101))) && !nvmtl_fbc_take_ref(&c, H(20)));
        assert(c.n == 2 && nvmtl_fbc_find(&c, &d) == H(103) && !nvmtl_fbc_find(&c, &a));
        assert(nvmtl_fbc_take_ref(&c, H(3)) == H(103) && c.n == 1);                       // by render pass
        assert(nvmtl_fbc_take_ref(&c, H(1)) == H(100) && c.n == 0);
        assert(!nvmtl_fbc_take_ref(&c, NULL));
        // The handle comes back for a new view: no stale framebuffer is found for it.
        assert(!nvmtl_fbc_find(&c, &a));
    }
    {   // Full: a new entry displaces the one used longest ago and hands its framebuffer back; the rest stay found.
        for (uint32_t i = 0; i < NVMTL_FBC_CAP; i++) { nvmtl_fbc_key k = key(1, 1000 + i, 0, 1, 8, 8); assert(!nvmtl_fbc_put(&c, &k, (void *)H(5000 + i))); }
        nvmtl_fbc_key first = key(1, 1000, 0, 1, 8, 8), second = key(1, 1001, 0, 1, 8, 8), third = key(1, 1002, 0, 1, 8, 8);
        assert(nvmtl_fbc_find(&c, &first) == H(5000));                                    // used again: kept
        nvmtl_fbc_key k = key(1, 7, 0, 1, 8, 8);
        assert(nvmtl_fbc_put(&c, &k, (void *)H(9)) == H(5001) && c.n == NVMTL_FBC_CAP);
        assert(!nvmtl_fbc_find(&c, &second) && nvmtl_fbc_find(&c, &first) == H(5000) && nvmtl_fbc_find(&c, &k) == H(9));
        assert(nvmtl_fbc_put(&c, &second, (void *)H(10)) == H(5002) && !nvmtl_fbc_find(&c, &third));
        // Removing entries from a full cache lets new ones in without displacing anything.
        assert(nvmtl_fbc_take_ref(&c, H(1100)) == H(5100) && c.n == NVMTL_FBC_CAP - 1);
        nvmtl_fbc_key n2 = key(1, 8, 0, 1, 8, 8);
        assert(!nvmtl_fbc_put(&c, &n2, (void *)H(11)) && nvmtl_fbc_find(&c, &n2) == H(11));
        assert(nvmtl_fbc_find(&c, &k) == H(9) && nvmtl_fbc_find(&c, &second) == H(10));
        // An entry moved by a removal is still found by its hash.
        nvmtl_fbc_key last = key(1, 1000 + NVMTL_FBC_CAP - 1, 0, 1, 8, 8);
        assert(nvmtl_fbc_find(&c, &last) == H(5000 + NVMTL_FBC_CAP - 1));
    }
    {   // The 2026-11-13 space switch: WindowServer keeps about 300 targets alive between phases; every frame opens
        // them all. 256 round-robin entries displaced live ones each frame; 1024 hold them, and every later frame hits.
        static nvmtl_fbc s;
        enum { TARGETS = 300, FRAMES = 20 };
        unsigned made = 0, hit = 0, displaced = 0;
        for (unsigned f = 0; f < FRAMES; f++)
            for (unsigned t = 0; t < TARGETS; t++) {
                nvmtl_fbc_key k = skey(44, 20000 + t, 64 + t, 64);
                if (nvmtl_fbc_find(&s, &k)) hit++;
                else { if (nvmtl_fbc_put(&s, &k, (void *)H(30000 + t))) displaced++; made++; }
            }
        assert(made == TARGETS && hit == TARGETS * (FRAMES - 1) && !displaced);
    }
    {   // Miss reasons: the same views at another extent, the same views and extent in another shape, new views.
        static nvmtl_fbc s;
        nvmtl_fbc_key a = skey(44, 600, 128, 64);
        assert(!nvmtl_fbc_put(&s, &a, (void *)H(1)));
        nvmtl_fbc_key ext = skey(44, 600, 256, 64), shape = skey(97, 600, 128, 64), views = skey(44, 601, 128, 64);
        assert(nvmtl_fbc_miss_reason(&s, &ext) == NVMTL_FBC_MISS_EXTENT);
        assert(nvmtl_fbc_miss_reason(&s, &shape) == NVMTL_FBC_MISS_SHAPE);
        assert(nvmtl_fbc_miss_reason(&s, &views) == NVMTL_FBC_MISS_VIEWS);
        nvmtl_fbc_key lay = a; lay.layers = 2;
        assert(!nvmtl_fbc_find(&s, &lay) && nvmtl_fbc_miss_reason(&s, &lay) == NVMTL_FBC_MISS_EXTENT);
        assert(!nvmtl_fbc_put(&s, &ext, (void *)H(2)));   // the same views at both extents: a shape miss wins
        assert(nvmtl_fbc_miss_reason(&s, &shape) == NVMTL_FBC_MISS_SHAPE);
    }
    {   // Attachment views kept with their image (nvmtl_aview.h): found by format, level, slice, layers, type, flags.
        nvmtl_aview_set set; memset(&set, 0, sizeof set);
        nvmtl_aview_key k1, k2, kd, ka;
        assert(nvmtl_aview_key_of(&k1, 44, 1, 0, 1, 2, 0) && nvmtl_aview_key_of(&k2, 44, 2, 0, 0, 2, 0));
        assert(nvmtl_aview_key_of(&kd, 44, 1, 0, 1, 2, NVMTL_AVIEW_DEPTH) && nvmtl_aview_key_of(&ka, 44, 1, 0, 1, 2, NVMTL_AVIEW_A8));
        assert(!nvmtl_aview_find(&set, &k1) && nvmtl_aview_keep(&set, &k1, (void *)H(71)));
        assert(nvmtl_aview_find(&set, &k1) == H(71) && !nvmtl_aview_find(&set, &k2) && !nvmtl_aview_find(&set, &kd) && !nvmtl_aview_find(&set, &ka));
        nvmtl_aview_key k1b; assert(nvmtl_aview_key_of(&k1b, 44, 1, 0, 0, 2, 0));   // 0 layers is 1
        assert(nvmtl_aview_find(&set, &k1b) == H(71));
        nvmtl_aview_key big; assert(!nvmtl_aview_key_of(&big, 44, 0, 70000, 1, 2, 0));   // not kept
        for (uint32_t i = 1; i < NVMTL_AVIEW_N; i++) { nvmtl_aview_key k; assert(nvmtl_aview_key_of(&k, 44, 0, i, 1, 3, 0)); assert(nvmtl_aview_keep(&set, &k, (void *)H(80 + i))); }
        assert(!nvmtl_aview_keep(&set, &k2, (void *)H(99)));                       // full: retired with its pass
        void *gone[NVMTL_AVIEW_N]; assert(nvmtl_aview_take_all(&set, gone) == NVMTL_AVIEW_N && gone[0] == H(71));
        assert(!nvmtl_aview_find(&set, &k1) && nvmtl_aview_take_all(&set, gone) == 0);
        // A mip-chain pass per level per frame: one view and one framebuffer per level, then hits only.
        static nvmtl_fbc s; memset(&set, 0, sizeof set);
        unsigned views = 0, fbs = 0, fbhit = 0;
        for (unsigned f = 0; f < 10; f++)
            for (uint32_t lv = 1; lv < 5; lv++) {
                nvmtl_aview_key k; assert(nvmtl_aview_key_of(&k, 44, lv, 0, 1, 2, 0));
                void *v = nvmtl_aview_find(&set, &k);
                if (!v) { v = (void *)H(400 + lv); assert(nvmtl_aview_keep(&set, &k, v)); views++; }
                nvmtl_fbc_key fk = skey(44, (uintptr_t)v, 512u >> lv, 512u >> lv);
                if (nvmtl_fbc_find(&s, &fk)) fbhit++; else { assert(!nvmtl_fbc_put(&s, &fk, (void *)H(900 + lv))); fbs++; }
            }
        assert(views == 4 && fbs == 4 && fbhit == 36);
    }
    return 0;
}
