// The texture park's logic (plugin/nvmtl_tex_park.h).
// Build: xcrun clang++ -std=c++17 -O1 -Wall -Wextra tests/TexParkTests.cpp -o /tmp/TexParkTests && /tmp/TexParkTests
#include <cassert>
#include <cstdint>
#include <cstring>
#include <vector>
static unsigned long g_steps;   // chain and eviction steps (#970 budgets)
#define NVMTL_TEX_PARK_STEP() (++g_steps)
#include "../plugin/nvmtl_tex_park.h"

static nvmtl_tex_park_key key(uint32_t w = 256, uint32_t h = 128) {
    // BGRA8 (VK_FORMAT_B8G8R8A8_UNORM 44), one level and layer, 2D, ShaderRead | RenderTarget.
    return nvmtl_tex_park_key{ w, h, 44, 1, 1, 1, 2, 0, 0, 0x1 | 0x4 };
}

int main() {
    uint64_t out[NVMTL_TEX_PARK_OUT];
    static nvmtl_tex_park p;
    {   // An equal key hits and the take removes the entry; every differing field misses.
        nvmtl_tex_park_init(&p, 1u << 30);
        const nvmtl_tex_park_key k = key();
        assert(nvmtl_tex_park_put(&p, &k, 7, 1000, 1, out) == 0 && p.n == 1 && p.bytes == 1000);
        for (int f = 0; f < 10; f++) {
            static_assert(sizeof(nvmtl_tex_park_key) == 10 * sizeof(uint32_t), "ten uint32_t fields");
            uint32_t a[10]; memcpy(a, &k, sizeof a); a[f] += 1;
            nvmtl_tex_park_key d; memcpy(&d, a, sizeof d);
            uint64_t got = 0;
            assert(!nvmtl_tex_park_take(&p, &d, &got) && p.n == 1);
        }
        uint64_t got = 0;
        assert(nvmtl_tex_park_take(&p, &k, &got) == 1 && got == 7 && p.n == 0 && p.bytes == 0);
        assert(!nvmtl_tex_park_take(&p, &k, &got));
    }
    {   // The newest entry of a key is taken first; other keys stay.
        nvmtl_tex_park_init(&p, 1u << 30);
        const nvmtl_tex_park_key a = key(), b = key(512, 512);
        nvmtl_tex_park_put(&p, &a, 1, 10, 1, out); nvmtl_tex_park_put(&p, &b, 2, 10, 2, out); nvmtl_tex_park_put(&p, &a, 3, 10, 3, out);
        uint64_t got = 0;
        assert(nvmtl_tex_park_take(&p, &a, &got) && got == 3);
        assert(nvmtl_tex_park_take(&p, &a, &got) && got == 1);
        assert(p.n == 1 && nvmtl_tex_park_take(&p, &b, &got) && got == 2);
    }
    {   // The byte cap evicts oldest first; an item over the cap alone is refused and nothing is evicted.
        nvmtl_tex_park_init(&p, 300);
        const nvmtl_tex_park_key k = key();
        assert(nvmtl_tex_park_put(&p, &k, 1, 100, 1, out) == 0);
        assert(nvmtl_tex_park_put(&p, &k, 2, 100, 2, out) == 0);
        assert(nvmtl_tex_park_put(&p, &k, 3, 100, 3, out) == 0 && p.bytes == 300);
        assert(nvmtl_tex_park_put(&p, &k, 4, 150, 4, out) == 2 && out[0] == 1 && out[1] == 2 && p.n == 2 && p.bytes == 250);
        assert(nvmtl_tex_park_put(&p, &k, 5, 301, 5, out) == -1 && p.n == 2 && p.bytes == 250);
    }
    {   // The entry count is capped too, oldest first: R2-T2, #970: the 4097th entry evicts the oldest.
        nvmtl_tex_park_init(&p, 1u << 30);
        const nvmtl_tex_park_key k = key();
        for (uint64_t i = 0; i < NVMTL_TEX_PARK_N; i++) assert(nvmtl_tex_park_put(&p, &k, 10000 + i, 1, i, out) == 0);
        assert(p.n == NVMTL_TEX_PARK_N);
        assert(nvmtl_tex_park_put(&p, &k, 99, 1, 5000, out) == 1 && out[0] == 10000 && p.n == NVMTL_TEX_PARK_N);
        uint64_t got = 0;   // the slot the eviction freed is reused, and the key still hands out its newest first
        assert(nvmtl_tex_park_take(&p, &k, &got) && got == 99);
        assert(nvmtl_tex_park_take(&p, &k, &got) && got == 10000 + NVMTL_TEX_PARK_N - 1);
    }
    {   // R2-T2: the byte cap still evicts before the entry count does.
        nvmtl_tex_park_init(&p, 100);
        const nvmtl_tex_park_key k = key();
        for (uint64_t i = 0; i < 100; i++) assert(nvmtl_tex_park_put(&p, &k, i, 1, i, out) == 0);
        assert(nvmtl_tex_park_put(&p, &k, 100, 1, 100, out) == 1 && out[0] == 0 && p.n == 100 && p.bytes == 100);
    }
    {   // Expiry drops entries older than 30 s and keeps the rest (R2-T2); drain empties the park.
        nvmtl_tex_park_init(&p, 1u << 30);
        const nvmtl_tex_park_key k = key(), j = key(64, 64);
        const uint64_t s = 1000000000ull;
        nvmtl_tex_park_put(&p, &k, 1, 10, 1 * s, out); nvmtl_tex_park_put(&p, &k, 2, 10, 3 * s, out); nvmtl_tex_park_put(&p, &k, 3, 10, 7 * s, out);
        nvmtl_tex_park_put(&p, &j, 4, 10, 10 * s, out);
        uint64_t got = 0;
        assert(nvmtl_tex_park_expire(&p, 30 * s, out) == 0 && nvmtl_tex_park_take(&p, &j, &got) && got == 4);   // parked 20 s ago: taken
        assert(nvmtl_tex_park_expire(&p, 31 * s, out) == 0 && p.n == 3);   // exactly 30 s old: kept
        assert(nvmtl_tex_park_expire(&p, 32 * s, out) == 1 && out[0] == 1 && p.n == 2);   // 31 s old: expired
        assert(nvmtl_tex_park_expire(&p, 33 * s + 1, out) == 1 && out[0] == 2 && p.n == 1 && p.bytes == 10);
        assert(nvmtl_tex_park_drain(&p, out) == 1 && out[0] == 3 && p.n == 0 && p.bytes == 0);
        assert(nvmtl_tex_park_drain(&p, out) == 0);
    }
    {   // First render pass on a taken image: a whole single-level image that loads is loaded as cleared, one the pass
        // clears needs nothing; levels, layers, 3D, or an attachment larger than the render area are cleared first.
        assert(nvmtl_tex_park_pass_rule(1, 1, 2, 256, 128, 256, 128, 1) == NVMTL_TEX_PARK_PASS_LOAD_AS_CLEAR);
        assert(nvmtl_tex_park_pass_rule(1, 1, 2, 256, 128, 256, 128, 0) == NVMTL_TEX_PARK_PASS_NOTHING);
        assert(nvmtl_tex_park_pass_rule(1, 1, 4, 256, 128, 300, 200, 1) == NVMTL_TEX_PARK_PASS_LOAD_AS_CLEAR);
        assert(nvmtl_tex_park_pass_rule(2, 1, 2, 256, 128, 256, 128, 0) == NVMTL_TEX_PARK_PASS_CLEAR_FIRST);
        assert(nvmtl_tex_park_pass_rule(1, 2, 3, 256, 128, 256, 128, 1) == NVMTL_TEX_PARK_PASS_CLEAR_FIRST);
        assert(nvmtl_tex_park_pass_rule(1, 1, 7, 256, 128, 256, 128, 1) == NVMTL_TEX_PARK_PASS_CLEAR_FIRST);
        assert(nvmtl_tex_park_pass_rule(1, 1, 2, 256, 128, 255, 128, 0) == NVMTL_TEX_PARK_PASS_CLEAR_FIRST);
        assert(nvmtl_tex_park_pass_rule(1, 1, 2, 256, 128, 256, 127, 1) == NVMTL_TEX_PARK_PASS_CLEAR_FIRST);
    }
    {   // #922 SM2: the size bucket is iris's bucket_for_size: 4 KB, powers of two to 4 MB, 6 MB, 8 MB, then quarters of
        // each power of two to 64 MB; never below the size; nothing above 64 MB.
        const uint64_t K = 1024, M = 1024 * 1024;
        assert(nvmtl_tex_park_bucket(0) == 0 && nvmtl_tex_park_bucket(1) == 4 * K && nvmtl_tex_park_bucket(4 * K) == 4 * K);
        assert(nvmtl_tex_park_bucket(4 * K + 1) == 8 * K && nvmtl_tex_park_bucket(160 * K) == 256 * K);
        assert(nvmtl_tex_park_bucket(4 * M) == 4 * M && nvmtl_tex_park_bucket(4 * M + 1) == 6 * M && nvmtl_tex_park_bucket(6 * M + 1) == 8 * M);
        assert(nvmtl_tex_park_bucket(8 * M + 1) == 10 * M && nvmtl_tex_park_bucket(10 * M) == 10 * M && nvmtl_tex_park_bucket(14 * M + 1) == 16 * M);
        assert(nvmtl_tex_park_bucket(22 * M) == 24 * M && nvmtl_tex_park_bucket(56 * M + 1) == 64 * M && nvmtl_tex_park_bucket(64 * M) == 64 * M);
        assert(nvmtl_tex_park_bucket(64 * M + 1) == 0);
        uint64_t prev = 0;   // monotonic, never below the size, and above 8 MB at most a quarter over it
        for (uint64_t s = 1; s <= 64 * M; s += 4093) {
            const uint64_t b = nvmtl_tex_park_bucket(s);
            assert(b >= s && b >= prev && (s <= 8 * M || b * 4 <= s * 5 + 4));
            prev = b;
        }
    }
    {   // #922 SM2: a request takes a parked item of exactly its bucket and memory type, oldest first; never one of a
        // smaller or larger bucket, another memory type, or memory that is not bucket-sized (mtype1 0).
        nvmtl_tex_park_init(&p, 1u << 30);
        const nvmtl_tex_park_key a = key(), b = key(512, 512), c = key(64, 64);
        const uint64_t M = 1024 * 1024;
        assert(nvmtl_tex_park_put_typed(&p, &a, 1, 4 * M, 1, 1, out) == 0);    // bucket 4 MB, type 0
        assert(nvmtl_tex_park_put_typed(&p, &b, 2, 6 * M, 1, 2, out) == 0);    // bucket 6 MB, type 0
        assert(nvmtl_tex_park_put_typed(&p, &c, 3, 6 * M, 2, 3, out) == 0);    // bucket 6 MB, type 1
        assert(nvmtl_tex_park_put(&p, &a, 4, 6 * M, 4, out) == 0);             // not bucket-sized
        assert(nvmtl_tex_park_put_typed(&p, &a, 5, 6 * M, 1, 5, out) == 0);    // bucket 6 MB, type 0, newer
        uint64_t got = 0;
        assert(!nvmtl_tex_park_take_bucket(&p, 8 * M, 1, &got));               // nothing in 8 MB: never a smaller bucket
        assert(!nvmtl_tex_park_take_bucket(&p, 2 * M, 1, &got));               // nor a larger one
        assert(!nvmtl_tex_park_take_bucket(&p, 6 * M, 3, &got));               // nor another memory type
        assert(!nvmtl_tex_park_take_bucket(&p, 6 * M, 0, &got));
        assert(nvmtl_tex_park_take_bucket(&p, 6 * M, 1, &got) && got == 2 && p.n == 4 && p.bytes == 22 * M);   // oldest first
        assert(nvmtl_tex_park_take_bucket(&p, 6 * M, 1, &got) && got == 5);
        assert(!nvmtl_tex_park_take_bucket(&p, 6 * M, 1, &got));              // item 4 is not bucket-sized
        assert(nvmtl_tex_park_take_bucket(&p, 6 * M, 2, &got) && got == 3);
        assert(nvmtl_tex_park_take(&p, &a, &got) && got == 4);                // its own key still takes it
        assert(nvmtl_tex_park_take_bucket(&p, 4 * M, 1, &got) && got == 1 && p.n == 0 && p.bytes == 0);
    }
    {   // #922 SM2: typed entries obey the same byte cap and age as the rest, and expire with their type.
        nvmtl_tex_park_init(&p, 10);
        const nvmtl_tex_park_key k = key();
        assert(nvmtl_tex_park_put_typed(&p, &k, 1, 4, 1, 1, out) == 0);
        assert(nvmtl_tex_park_put_typed(&p, &k, 2, 4, 1, 2, out) == 0);
        assert(nvmtl_tex_park_put_typed(&p, &k, 3, 4, 1, 3, out) == 1 && out[0] == 1);   // the cap evicts the oldest
        uint64_t got = 0;
        assert(nvmtl_tex_park_expire(&p, 2 + NVMTL_TEX_PARK_AGE_NS + 1, out) == 1 && out[0] == 2);
        assert(nvmtl_tex_park_take_bucket(&p, 4, 1, &got) && got == 3 && p.n == 0);
    }
    {   // #970: a window scene's 290 targets of distinct sizes stay parked for the next scene, which takes every one
        // by key; nothing is evicted (run 1121h: 128 entries dropped 162 of them per scene).
        nvmtl_tex_park_init(&p, 1ull << 30);
        unsigned evicted = 0, taken = 0;
        for (unsigned s = 0; s < 8; s++) {
            const uint32_t h = 64 + (s & 1) * 16;   // two alternating scenes
            for (uint32_t k = 0; k < 290; k++) {
                const nvmtl_tex_park_key kk = key(64 + 4 * k, h);
                uint64_t got = 0;
                taken += (unsigned)nvmtl_tex_park_take(&p, &kk, &got);
            }
            for (uint32_t k = 0; k < 290; k++) {
                const nvmtl_tex_park_key kk = key(64 + 4 * k, h);
                const int r = nvmtl_tex_park_put(&p, &kk, s * 1000 + k, (64 + 4 * k) * h * 4, s, out);
                assert(r >= 0); evicted += (unsigned)r;
            }
        }
        assert(evicted == 0 && taken == 6 * 290 && p.n == 2 * 290);
    }
    {   // #970: removal goes NVMTL_TEX_PARK_OUT at a time. put returns -2 with OUT oldest entries evicted and parks
        // nothing until the item fits; expire and drain return OUT while more remain.
        nvmtl_tex_park_init(&p, 100);
        const nvmtl_tex_park_key k = key();
        for (uint64_t i = 0; i < 100; i++) assert(nvmtl_tex_park_put(&p, &k, i, 1, i, out) == 0);
        assert(nvmtl_tex_park_put(&p, &k, 500, 50, 200, out) == -2 && out[0] == 0 && out[31] == 31 && p.n == 68 && p.bytes == 68);
        assert(nvmtl_tex_park_put(&p, &k, 500, 50, 200, out) == 18 && out[0] == 32 && out[17] == 49 && p.n == 51 && p.bytes == 100);
        uint64_t got = 0;
        assert(nvmtl_tex_park_take(&p, &k, &got) && got == 500 && p.bytes == 50);
        nvmtl_tex_park_init(&p, 1u << 30);
        for (uint64_t i = 0; i < 70; i++) assert(nvmtl_tex_park_put(&p, &k, i, 1, i, out) == 0);
        const uint64_t late = 68 + NVMTL_TEX_PARK_AGE_NS + 1;   // all but the newest are over age
        assert(nvmtl_tex_park_expire(&p, late, out) == NVMTL_TEX_PARK_OUT && out[0] == 0);
        assert(nvmtl_tex_park_expire(&p, late, out) == NVMTL_TEX_PARK_OUT && out[0] == 32);
        assert(nvmtl_tex_park_expire(&p, late, out) == 5 && out[4] == 68 && p.n == 1);
        assert(nvmtl_tex_park_drain(&p, out) == 1 && out[0] == 69 && p.n == 0 && p.bytes == 0);
    }
    {   // #970: against a linear model (the array the park was before), random puts, takes, bucket takes, expiries
        // and drains hand out the same items in the same order, with the same counts and bytes.
        struct M { nvmtl_tex_park_key k; uint64_t bytes, at; uint32_t mtype1; uint64_t item; };
        std::vector<M> m;
        nvmtl_tex_park_init(&p, 6000);
        uint64_t rng = 12345, now = 0, item = 1;
        auto rnd = [&rng](uint64_t n) { rng = rng * 6364136223846793005ull + 1442695040888963407ull; return (rng >> 33) % n; };
        for (unsigned op = 0; op < 200000; op++) {
            now += rnd(3) * 100000000ull;   // up to 0.2 s a step
            const nvmtl_tex_park_key kk = key(16 + (uint32_t)rnd(40), 16);
            const uint64_t r = rnd(100);
            if (r < 50) {
                const uint64_t bytes = 1 + rnd(8) * 16; const uint32_t mt = (uint32_t)rnd(3);
                int want = 0; uint64_t mb = 0; for (auto &x : m) mb += x.bytes;
                std::vector<uint64_t> ev;
                if (bytes > p.cap) want = -1;
                else while (!m.empty() && (m.size() >= NVMTL_TEX_PARK_N || mb + bytes > p.cap)) { ev.push_back(m[0].item); mb -= m[0].bytes; m.erase(m.begin()); }
                if (want == 0) { want = (int)ev.size(); m.push_back(M{ kk, bytes, now, mt, item }); }
                const int got = nvmtl_tex_park_put_typed(&p, &kk, item, bytes, mt, now, out);
                assert(got == want);
                for (int i = 0; i < got; i++) assert(out[i] == ev[i]);
                item++;
            } else if (r < 80) {
                uint64_t want = 0, got = 0;
                for (size_t i = m.size(); i-- > 0; ) if (nvmtl_tex_park_key_eq(&m[i].k, &kk)) { want = m[i].item; m.erase(m.begin() + i); break; }
                assert(nvmtl_tex_park_take(&p, &kk, &got) == (want != 0) && (!want || got == want));
            } else if (r < 97) {
                const uint64_t b = 1 + rnd(8) * 16; const uint32_t mt = (uint32_t)rnd(3);
                uint64_t want = 0, got = 0;
                if (mt) for (size_t i = 0; i < m.size(); i++) if (m[i].mtype1 == mt && m[i].bytes == b) { want = m[i].item; m.erase(m.begin() + i); break; }
                assert(nvmtl_tex_park_take_bucket(&p, b, mt, &got) == (want != 0) && (!want || got == want));
            } else if (r < 99) {
                unsigned want = 0, got;
                while (!m.empty() && now - m[0].at > NVMTL_TEX_PARK_AGE_NS) { m.erase(m.begin()); want++; }
                unsigned all = 0; do { got = nvmtl_tex_park_expire(&p, now, out); all += got; } while (got == NVMTL_TEX_PARK_OUT);
                assert(all == want);
            } else if (rnd(50) == 0) {
                unsigned got, all = 0; do { got = nvmtl_tex_park_drain(&p, out); all += got; } while (got == NVMTL_TEX_PARK_OUT);
                assert(all == m.size()); m.clear();
            }
            uint64_t mb = 0; for (auto &x : m) mb += x.bytes;
            assert(p.n == m.size() && p.bytes == mb);
        }
    }
    {   // #970 budget: at 4000 entries of 1000 keys in 40 (bucket, memory type) lists, a take walks at most 8 key nodes
        // and 2 on average, a bucket take one step, and a put into a full park of 4096 keys one eviction plus its key
        // slot's walk: at most 8 steps, 3 on average. The 128-entry array before scanned all its entries for each.
        nvmtl_tex_park_init(&p, 1ull << 40);
        const unsigned N = 4000;
        for (unsigned i = 0; i < N; i++) {
            const nvmtl_tex_park_key kk = key(100 + i % 1000, 100);
            assert(nvmtl_tex_park_put_typed(&p, &kk, i + 1, 4096u << (i % 40 / 4), 1 + i % 4, i, out) == 0);
        }
        unsigned long most = 0, all = 0;
        for (unsigned i = 0; i < 1000; i++) {
            const nvmtl_tex_park_key kk = key(100 + i, 100);
            uint64_t got = 0; g_steps = 0;
            assert(nvmtl_tex_park_take(&p, &kk, &got) && got == 3000 + i + 1);   // the newest of its key
            most = g_steps > most ? g_steps : most; all += g_steps;
        }
        assert(most <= 8 && all <= 2 * 1000);
        g_steps = 0;
        const nvmtl_tex_park_key miss = key(99, 99); uint64_t got = 0;
        assert(!nvmtl_tex_park_take(&p, &miss, &got) && g_steps <= 8);
        most = 0;
        for (unsigned i = 0; i < 1000; i++) {
            g_steps = 0;
            assert(nvmtl_tex_park_take_bucket(&p, 4096u << (i % 10), 1 + i % 4, &got));
            most = g_steps > most ? g_steps : most;
        }
        assert(most == 1 && p.n == 2000);   // its own list: the oldest entry is always the match
        for (unsigned i = 0; p.n < NVMTL_TEX_PARK_N; i++) {   // full by count: each put evicts the oldest, one step
            const nvmtl_tex_park_key kk = key(5000 + i, 100);
            assert(nvmtl_tex_park_put(&p, &kk, 80000 + i, 1, N + i, out) == 0);
        }
        most = 0; all = 0;
        for (unsigned i = 0; i < 1000; i++) {   // a new key each: one eviction and the walk of its key slot
            const nvmtl_tex_park_key kk = key(9000 + i, 100);
            g_steps = 0;
            assert(nvmtl_tex_park_put(&p, &kk, 90000 + i, 1, 2 * N + i, out) == 1);
            most = g_steps > most ? g_steps : most; all += g_steps;
        }
        assert(most <= 8 && all <= 3 * 1000);
    }
    {   // #978 memory pressure: trim drops the oldest until at most `keep` bytes are left, NVMTL_TEX_PARK_OUT a call
        // and one step an entry; nothing to drop costs no step. The keys and bucket lists of the rest stay right.
        nvmtl_tex_park_init(&p, 1ull << 40);
        for (unsigned i = 0; i < 100; i++) {
            const nvmtl_tex_park_key kk = key(300 + i, 100);
            assert(nvmtl_tex_park_put_typed(&p, &kk, i + 1, 4096, 1, i, out) == 0);
        }
        g_steps = 0;
        assert(nvmtl_tex_park_trim(&p, 50 * 4096, out) == NVMTL_TEX_PARK_OUT && out[0] == 1 && out[31] == 32);
        assert(nvmtl_tex_park_trim(&p, 50 * 4096, out) == 18 && out[0] == 33 && out[17] == 50);   // half the bytes, the older half
        assert(p.n == 50 && p.bytes == 50 * 4096 && g_steps == 50);
        assert(nvmtl_tex_park_trim(&p, 50 * 4096, out) == 0 && g_steps == 50);
        uint64_t got = 0;
        const nvmtl_tex_park_key gone = key(300 + 49, 100), kept = key(300 + 99, 100);
        assert(!nvmtl_tex_park_take(&p, &gone, &got));
        assert(nvmtl_tex_park_take(&p, &kept, &got) && got == 100);
        assert(nvmtl_tex_park_take_bucket(&p, 4096, 1, &got) && got == 51);   // the oldest left
        assert(nvmtl_tex_park_trim(&p, 48 * 4096 - 1, out) == 1 && out[0] == 52);   // one byte over: one entry goes
        g_steps = 0;
        assert(nvmtl_tex_park_trim(&p, 0, out) == NVMTL_TEX_PARK_OUT && nvmtl_tex_park_trim(&p, 0, out) == 15);   // 0 empties it
        assert(p.n == 0 && p.bytes == 0 && p.oldest == 0 && p.newest == 0 && g_steps == 47);
        assert(nvmtl_tex_park_put_typed(&p, &kept, 7, 4096, 1, 500, out) == 0 && nvmtl_tex_park_take(&p, &kept, &got) && got == 7);
    }
    {   // #978 age: expire_age takes the caller's age; a caller that never calls it (the compositor) is served an entry
        // of any age, and the caps still evict there.
        nvmtl_tex_park_init(&p, 3000);
        const nvmtl_tex_park_key a = key(1, 1), b = key(2, 1), c = key(3, 1), d = key(4, 1);
        assert(nvmtl_tex_park_put(&p, &a, 1, 1000, 0, out) == 0 && nvmtl_tex_park_put(&p, &b, 2, 1000, 5, out) == 0);
        assert(nvmtl_tex_park_expire_age(&p, 10, 9, out) == 1 && out[0] == 1);    // 10 old with age 9: gone; 5 old: kept
        assert(nvmtl_tex_park_expire_age(&p, 10, 4, out) == 1 && out[0] == 2 && p.n == 0);
        assert(nvmtl_tex_park_put(&p, &a, 1, 1000, 0, out) == 0 && nvmtl_tex_park_put(&p, &b, 2, 1000, 0, out) == 0);
        const uint64_t late = 1000 * NVMTL_TEX_PARK_AGE_NS;
        assert(nvmtl_tex_park_put(&p, &c, 3, 1000, late, out) == 0 && p.n == 3);   // no expire call: all three stay
        assert(nvmtl_tex_park_put(&p, &d, 4, 1000, late, out) == 1 && out[0] == 1 && p.bytes == 3000);   // the byte cap evicts
        uint64_t got = 0;
        assert(nvmtl_tex_park_take(&p, &b, &got) && got == 2);                     // and the old entry is served
    }
    return 0;
}
