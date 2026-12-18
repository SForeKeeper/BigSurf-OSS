// The IOSurface keep table (plugin/nvmtl_surface_keep.h, #880): entries live while their surface's owner holds it or,
// once it let go, while CoreAnimation still uses the surface through other wrappers within the orphan grace and byte
// cap; room is made from cold entries only (orphans first), in one batch, and a steady working set never loses an entry.
// Build and run: xcrun clang++ -std=c++17 -O1 -g -fsanitize=address,undefined tests/SurfaceKeepTests.cpp -o /tmp/skt && /tmp/skt
#include <cassert>
#include <cstdint>
#include <map>
#include <memory>
#include "../plugin/nvmtl_surface_keep.h"

static nvmtl_surface_key key(uint32_t surface, uint32_t w = 1920, uint32_t h = 1080, uint64_t format = 80) {
    return nvmtl_surface_key{surface, 0, w, h, format, 0};
}
static void *obj(uintptr_t i) { return reinterpret_cast<void *>(i * 16); }
static void *owner(uintptr_t i) { return reinterpret_cast<void *>(0x100000 + i * 16); }
static const uint64_t S = 1000000000ull, MS = 1000000ull, MB = 1ull << 20;
static std::map<void *, unsigned long> g_refs;   // an owner's retain count, as CFGetRetainCount reads it
static unsigned long refs(void *o) { return g_refs.count(o) ? g_refs[o] : 1; }
static std::unique_ptr<nvmtl_surface_keep> table(uint64_t budget = 0) {
    std::unique_ptr<nvmtl_surface_keep> k(new nvmtl_surface_keep{});
    k->budget = budget;
    return k;
}
static unsigned put(nvmtl_surface_keep *k, uint32_t i, uint64_t now, uint64_t bytes = MB, void **out = nullptr, int *again = nullptr) {
    static void *scratch[NVMTL_SURFACE_KEEP_N + 1];
    nvmtl_surface_key a = key(i);
    return nvmtl_surface_keep_put(k, &a, obj(i), owner(i), bytes, now, again, out ? out : scratch);
}

int main() {
    {   // Writer keys: surface and plane both separate keys; no two (surface, plane) pairs share one.
        assert(nvmtl_surface_writer_key_of(7, 0) != nvmtl_surface_writer_key_of(7, 1));
        assert(nvmtl_surface_writer_key_of(7, 1) != nvmtl_surface_writer_key_of(8, 1));
        assert(nvmtl_surface_writer_key_of(1, 0) != nvmtl_surface_writer_key_of(0, 0x10000 - 1));
        assert(nvmtl_surface_writer_key_of(0xffffffffu, 0xffff) == 0xffffffffffffull);   // 48 bits
    }
    {   // A second request for a kept key is a hit; a put of the kept object again gives nothing up.
        auto k = table();
        nvmtl_surface_key a = key(7);
        assert(!nvmtl_surface_keep_touch(k.get(), &a, 0));
        assert(put(k.get(), 7, 0) == 0);
        assert(nvmtl_surface_keep_touch(k.get(), &a, 1) == obj(7));
        assert(put(k.get(), 7, 2) == 0 && k->count == 1 && k->bytes == MB);
    }
    {   // #880: a steady working set larger than the old 64 entries, used every frame for 10 s at 120 Hz: no entry is
        // given up (the old table evicted on every put once more than 64 keys were in use).
        for (uint32_t n : {32u, 64u, 65u, 200u, 600u}) {
            auto k = table();
            unsigned gone = 0;
            for (uint32_t frame = 0; frame < 1200; ++frame)
                for (uint32_t i = 1; i <= n; ++i) {
                    const uint64_t now = frame * 8333333ull + i;
                    nvmtl_surface_key a = key(i);
                    if (!nvmtl_surface_keep_touch(k.get(), &a, now)) { assert(frame == 0); gone += put(k.get(), i, now, 2 * MB); }
                }
            assert(gone == 0 && k->count == n && k->evicted == 0 && k->refused == 0);
            assert(k->bytes == n * 2 * MB && k->bytes_max == k->bytes && k->count_max == n);
        }
    }
    {   // Over the budget: one batch of cold entries, least recently used first, down to 7/8 of the budget; hot ones stay.
        auto k = table(64 * MB);
        for (uint32_t i = 1; i <= 64; ++i) put(k.get(), i, i * MS);              // 64 MB: at the budget
        const uint64_t now = 2 * S;                                             // all of them cold now ...
        for (uint32_t i = 33; i <= 64; ++i) { nvmtl_surface_key a = key(i); nvmtl_surface_keep_touch(k.get(), &a, now); }   // ... but 33-64
        void *out[NVMTL_SURFACE_KEEP_N + 1];
        const unsigned n = put(k.get(), 100, now, MB, out);
        assert(n == 9 && k->evicted == 9 && k->bytes == 56 * MB && k->over == 0);   // 65 MB -> 56 MB
        for (unsigned i = 0; i < n; ++i) assert(out[i] == obj(i + 1));           // the oldest: 1..9
        for (uint32_t i = 33; i <= 64; ++i) { nvmtl_surface_key a = key(i); assert(nvmtl_surface_keep_touch(k.get(), &a, now) == obj(i)); }
        int again = 0;
        assert(put(k.get(), 1, now, MB, out, &again) == 0 && again);             // an evicted key comes back: import_again
    }
    {   // Over the budget with every entry hot: nothing is given up (the bytes run over), the overrun is counted.
        auto k = table(8 * MB);
        for (uint32_t i = 1; i <= 12; ++i) assert(put(k.get(), i, 100 * MS + i) == 0);
        assert(k->count == 12 && k->bytes == 12 * MB && k->evicted == 0 && k->over == 4);
    }
    {   // Out of slots: the coldest entry goes; with every slot hot the new object is refused (given back), never a hot one.
        auto k = table();
        for (uint32_t i = 1; i <= NVMTL_SURFACE_KEEP_N; ++i) put(k.get(), i, i, 4096);
        void *out[NVMTL_SURFACE_KEEP_N + 1];
        assert(put(k.get(), 5000, 1000, 4096, out) == 1 && out[0] == obj(5000) && k->refused == 1 && k->count == NVMTL_SURFACE_KEEP_N);
        nvmtl_surface_key a = key(2); nvmtl_surface_keep_touch(k.get(), &a, S);   // 1 is now the coldest
        for (uint32_t i = 3; i <= NVMTL_SURFACE_KEEP_N; ++i) { nvmtl_surface_key b = key(i); nvmtl_surface_keep_touch(k.get(), &b, S); }
        assert(put(k.get(), 5001, S, 4096, out) == 1 && out[0] == obj(1) && k->evicted == 1);
        nvmtl_surface_key gone = key(1), fresh = key(5001);
        assert(!nvmtl_surface_keep_touch(k.get(), &gone, S) && nvmtl_surface_keep_touch(k.get(), &fresh, S) == obj(5001));
    }
    {   // The sweep: entries whose owner holds only the table's references ("orphaned") and that went unused for the
        // orphan grace go; a held one stays, however long unused, until the idle backstop; cold kept entries are
        // listed for the volatile question.
        auto k = table();
        put(k.get(), 1, 0); put(k.get(), 2, 0); put(k.get(), 3, 0);
        nvmtl_surface_key a3 = key(3, 640, 480);   // a second entry over surface 3's owner
        void *scratch[NVMTL_SURFACE_KEEP_N + 1];
        nvmtl_surface_keep_put(k.get(), &a3, obj(33), owner(3), MB, 0, nullptr, scratch);
        g_refs[owner(1)] = 1;   // the table's entry alone: orphaned
        g_refs[owner(2)] = 3;   // its owner and others hold it
        g_refs[owner(3)] = 2;   // the table's two entries alone: both orphaned
        void *out[NVMTL_SURFACE_KEEP_N]; nvmtl_surface_key cold[NVMTL_SURFACE_KEEP_N]; unsigned nc = 9;
        unsigned char orphan_drop[NVMTL_SURFACE_KEEP_N] = {};
        assert(nvmtl_surface_keep_sweep(k.get(), 30 * S, refs, out, cold, &nc, orphan_drop) == 3 && k->orphaned == 3);
        assert(orphan_drop[0] && orphan_drop[1] && orphan_drop[2] && !orphan_drop[3]);
        assert(k->count == 1 && k->bytes == MB && nc == 1 && nvmtl_surface_key_equal(&cold[0], &k->entry[0].key));
        assert(nvmtl_surface_keep_sweep(k.get(), 60 * S - 1, refs, out, cold, &nc, nullptr) == 0 && k->count == 1);
        assert(nvmtl_surface_keep_sweep(k.get(), 60 * S, refs, out, cold, &nc, nullptr) == 1 && out[0] == obj(2) && k->idle == 1);
        // A key given up as an orphan, and one given up idle, come back: import_again, each by its reason.
        int again = 0;
        assert(put(k.get(), 1, 61 * S, MB, scratch, &again) == 0 && again == NVMTL_SURFACE_GONE_ORPHANED);
        assert(put(k.get(), 2, 61 * S, MB, scratch, &again) == 0 && again == NVMTL_SURFACE_GONE_IDLE);
        assert(k->again[NVMTL_SURFACE_GONE_ORPHANED] == 1 && k->again[NVMTL_SURFACE_GONE_IDLE] == 1);
        assert(k->again[NVMTL_SURFACE_GONE_EVICTED] == 0 && k->again[NVMTL_SURFACE_GONE_VOLATILE] == 0);
        g_refs.clear();
    }
    {   // A surface whose first wrapper is gone and that CoreAnimation presents through a new wrapper every 100 ms:
        // each hit (the plugin's lookup touches the entry by key, whatever the wrapper) keeps it, for two minutes of
        // sweeps once a second. It stays marked orphaned.
        auto k = table();
        put(k.get(), 1, 0);
        g_refs[owner(1)] = 1;
        void *out[NVMTL_SURFACE_KEEP_N]; nvmtl_surface_key cold[NVMTL_SURFACE_KEEP_N]; unsigned nc = 0;
        const nvmtl_surface_key a = key(1);
        for (uint64_t t = 100 * MS; t <= 120 * S; t += 100 * MS) {
            assert(nvmtl_surface_keep_touch(k.get(), &a, t) == obj(1));
            if (t % S == 0) assert(nvmtl_surface_keep_sweep(k.get(), t + 50 * MS, refs, out, cold, &nc, nullptr) == 0);
        }
        assert(k->count == 1 && k->entry[0].orphan && k->orphaned == 0 && k->idle == 0);
        g_refs.clear();
    }
    {   // An orphan unused for the grace goes at the next sweep, as an orphan; a held entry unused as long stays.
        auto k = table();
        put(k.get(), 1, 0); put(k.get(), 2, 0);
        g_refs[owner(1)] = 1; g_refs[owner(2)] = 2;
        void *out[NVMTL_SURFACE_KEEP_N]; nvmtl_surface_key cold[NVMTL_SURFACE_KEEP_N]; unsigned nc = 0;
        unsigned char orphan_drop[NVMTL_SURFACE_KEEP_N] = {};
        assert(nvmtl_surface_keep_sweep(k.get(), NVMTL_SURFACE_KEEP_ORPHAN_NS - 1, refs, out, cold, &nc, orphan_drop) == 0);
        assert(k->count == 2 && nc == 2);   // both listed cold for the volatile question meanwhile
        assert(nvmtl_surface_keep_sweep(k.get(), NVMTL_SURFACE_KEEP_ORPHAN_NS, refs, out, cold, &nc, orphan_drop) == 1);
        assert(out[0] == obj(1) && orphan_drop[0] && k->orphaned == 1 && k->orphan_over == 0 && k->count == 1);
        nvmtl_surface_key b = key(2);
        assert(nvmtl_surface_keep_touch(k.get(), &b, NVMTL_SURFACE_KEEP_ORPHAN_NS) == obj(2));
        g_refs.clear();
    }
    {   // Orphans within their grace over the orphan byte cap: the least recently used go, hot or not, down to the cap;
        // a held entry older than all of them stays.
        auto k = table();
        put(k.get(), 99, 0, 16 * MB);
        g_refs[owner(99)] = 2;
        for (uint32_t i = 1; i <= 20; ++i) put(k.get(), i, i * 100 * MS, 16 * MB);   // 320 MB of orphans
        void *out[NVMTL_SURFACE_KEEP_N]; nvmtl_surface_key cold[NVMTL_SURFACE_KEEP_N]; unsigned nc = 0;
        unsigned char orphan_drop[NVMTL_SURFACE_KEEP_N] = {};
        assert(nvmtl_surface_keep_sweep(k.get(), 2 * S, refs, out, cold, &nc, orphan_drop) == 4);   // 320 -> 256 MB
        for (unsigned i = 0; i < 4; ++i) assert(out[i] == obj(i + 1) && orphan_drop[i]);
        assert(k->orphaned == 4 && k->orphan_over == 4 && k->count == 17);
        uint64_t ob = 0;
        assert(nvmtl_surface_keep_orphans(k.get(), &ob) == 16 && ob == NVMTL_SURFACE_KEEP_ORPHAN_BYTES);
        nvmtl_surface_key held = key(99);
        assert(nvmtl_surface_keep_touch(k.get(), &held, 2 * S) == obj(99));
        int again = 0;
        assert(put(k.get(), 1, 3 * S, 16 * MB, out, &again) == 0 && again == NVMTL_SURFACE_GONE_ORPHANED);
        g_refs.clear();
    }
    {   // Over the budget, cold orphans go before cold held entries, least recently used first among them.
        auto k = table(64 * MB);
        for (uint32_t i = 1; i <= 64; ++i) { put(k.get(), i, i * MS); g_refs[owner(i)] = i <= 32 ? 2 : 1; }   // 33-64 orphans
        void *out[NVMTL_SURFACE_KEEP_N + 1]; nvmtl_surface_key cold[NVMTL_SURFACE_KEEP_N]; unsigned nc = 0;
        assert(nvmtl_surface_keep_sweep(k.get(), S, refs, out, cold, &nc, nullptr) == 0);   // marks, within the grace
        const unsigned n = put(k.get(), 100, 2 * S, MB, out);
        assert(n == 9 && k->evicted == 9 && k->bytes == 56 * MB);
        for (unsigned i = 0; i < n; ++i) assert(out[i] == obj(33 + i));
        for (uint32_t i = 1; i <= 32; ++i) { nvmtl_surface_key a = key(i); assert(nvmtl_surface_keep_touch(k.get(), &a, 2 * S) == obj(i)); }
        int again = 0;
        put(k.get(), 33, 2 * S, MB, out, &again);
        assert(again == NVMTL_SURFACE_GONE_EVICTED && k->again[NVMTL_SURFACE_GONE_EVICTED] == 1);
        g_refs.clear();
    }
    {   // A hot entry is not listed cold, and a volatile drop spares an entry used since the listing.
        auto k = table();
        put(k.get(), 1, 0); put(k.get(), 2, 0);
        g_refs[owner(1)] = g_refs[owner(2)] = 2;
        void *out[NVMTL_SURFACE_KEEP_N]; nvmtl_surface_key cold[NVMTL_SURFACE_KEEP_N]; unsigned nc = 0;
        nvmtl_surface_key b = key(2); nvmtl_surface_keep_touch(k.get(), &b, 5 * S - 100 * MS);
        assert(nvmtl_surface_keep_sweep(k.get(), 5 * S, refs, out, cold, &nc, nullptr) == 0 && nc == 1 && cold[0].surface == 1);
        nvmtl_surface_key a = key(1);
        nvmtl_surface_keep_touch(k.get(), &a, 5 * S + MS);   // used between the listing and the drop
        assert(!nvmtl_surface_keep_drop_cold(k.get(), &a, 5 * S + 2 * MS));
        assert(nvmtl_surface_keep_drop_cold(k.get(), &b, 6 * S) == obj(2) && k->volatiles == 1 && k->count == 1);
        g_refs.clear();
    }
    {   // The ring holds the last 256 given-up keys and wraps; a key given up twice answers with its newest reason.
        auto k = table();
        for (uint32_t i = 1; i <= NVMTL_SURFACE_GONE_N + 1; ++i) {
            nvmtl_surface_key g = key(1000 + i); nvmtl_surface_keep_gone(k.get(), &g, NVMTL_SURFACE_GONE_IDLE); }
        assert(k->gone_n == NVMTL_SURFACE_GONE_N);
        nvmtl_surface_key oldest = key(1001), second = key(1002), newest = key(1000 + NVMTL_SURFACE_GONE_N + 1);
        assert(!nvmtl_surface_keep_was_gone(k.get(), &oldest));
        assert(nvmtl_surface_keep_was_gone(k.get(), &second) == NVMTL_SURFACE_GONE_IDLE);
        nvmtl_surface_keep_gone(k.get(), &newest, NVMTL_SURFACE_GONE_ORPHANED);
        assert(nvmtl_surface_keep_was_gone(k.get(), &newest) == NVMTL_SURFACE_GONE_ORPHANED);
    }
    {   // A different size or format under the same surface ID is a different entry; a new object under a kept key
        // replaces it and the old one is given up.
        auto k = table();
        nvmtl_surface_key a = key(5), bigger = key(5, 2560, 1600), other = key(5, 1920, 1080, 81);
        void *out[NVMTL_SURFACE_KEEP_N + 1];
        put(k.get(), 5, 0);
        assert(!nvmtl_surface_keep_touch(k.get(), &bigger, 1) && !nvmtl_surface_keep_touch(k.get(), &other, 1));
        assert(nvmtl_surface_keep_put(k.get(), &bigger, obj(2), owner(5), MB, 1, nullptr, out) == 0);
        assert(nvmtl_surface_keep_put(k.get(), &other, obj(3), owner(5), MB, 1, nullptr, out) == 0);
        assert(k->count == 3 && nvmtl_surface_keep_touch(k.get(), &a, 2) == obj(5));
        assert(nvmtl_surface_keep_put(k.get(), &a, obj(4), owner(5), 2 * MB, 3, nullptr, out) == 1 && out[0] == obj(5));
        assert(k->count == 3 && k->replaced == 1 && k->bytes == 4 * MB && nvmtl_surface_keep_touch(k.get(), &a, 4) == obj(4));
    }
    return 0;
}
