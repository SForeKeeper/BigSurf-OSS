// #920 (SM0) the pass timer's query-pool free list (plugin/nvmtl_pt_pool.h) and the `#428 frame stats gpu` lines'
// length budget (plugin/nvmtl_gpu_lines.h); #923 the account of the passes that start with one named fragment function
// (plugin/nvmtl_pt_fn.h), driven with pass records as nvmtl_pt_aggregate drives it with a timed buffer's passes.
// Build and run: xcrun clang -O1 -g -fsanitize=address,undefined -Wall -Wextra tests/GpuLinesPoolTests.c -o /tmp/glp && /tmp/glp
#include <assert.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <mach/mach.h>
#include "../plugin/nvmtl_vk.h"
#include "../plugin/nvmtl_pt_pool.h"
#include "../plugin/nvmtl_gpu_lines.h"

static unsigned made, destroyed;
static char pools[64];
static void *pool_get(nvmtl_pt_list *l) { void *p = nvmtl_pt_list_pop(l); if (!p) p = &pools[made++]; return p; }
static void pool_put(nvmtl_pt_list *l, void *p) { if (!nvmtl_pt_list_push(l, p)) destroyed++; }

// `peak` sampled parts in flight at once, `episodes` times: pools made is the peak, none destroyed or made again.
static void episodes(unsigned peak, unsigned episodes)
{
    nvmtl_pt_list l = { {0}, 0 }; made = destroyed = 0;
    void *held[NVMTL_PT_KEEP + 8];
    for (unsigned e = 0; e < episodes; e++) {
        const unsigned k = e % 2 ? peak : peak / 2;   // load varies between windows
        for (unsigned i = 0; i < k; i++) held[i] = pool_get(&l);
        for (unsigned i = 0; i < k; i++) pool_put(&l, held[i]);
    }
    assert(made == peak);
    assert(destroyed == 0);
}

int main(void)
{
    episodes(1, 50);
    episodes(9, 50);    // the Surface's boot 2: nine sampled parts in flight; the old 8-entry list destroyed one each peak
    episodes(16, 50);   // the default submit cap
    episodes(NVMTL_PT_KEEP, 50);
    {   // past the list: the extra pools are destroyed on return, the kept ones reused
        nvmtl_pt_list l = { {0}, 0 }; made = destroyed = 0; void *held[NVMTL_PT_KEEP + 4];
        for (unsigned i = 0; i < NVMTL_PT_KEEP + 4; i++) held[i] = pool_get(&l);
        for (unsigned i = 0; i < NVMTL_PT_KEEP + 4; i++) pool_put(&l, held[i]);
        assert(made == NVMTL_PT_KEEP + 4 && destroyed == 4 && l.n == NVMTL_PT_KEEP);
    }

    {   // #923: the function is known by its name and specialization; its hashes are watched, others are not
        assert(nvmtl_ptf_is("fixed_frag_lph_cph", "Xh"));
        assert(!nvmtl_ptf_is("fixed_frag_lph_cph", "TimgXh_Isrc") && !nvmtl_ptf_is("fixed_frag_lph_cph", "Xhn"));
        assert(!nvmtl_ptf_is("fixed_frag_lph_cph", NULL) && !nvmtl_ptf_is("fixed_frag_lph_cpy", "Xh") && !nvmtl_ptf_is(NULL, "Xh"));
        nvmtl_ptf_watch w = { {0}, 0 }; nvmtl_ptf_stats s; memset(&s, 0, sizeof s);
        const uint32_t xh = 0xa3e00867u, xh_other_route = 0xffa49d68u, img = 0x879438dau;
        nvmtl_ptf_add(&s, &w, xh, 1284000, 1312ull * 844);   // not watched yet: nothing
        for (unsigned z = 0; z < NVMTL_PTF_SIZES; z++) assert(!s.n[z] && !s.ns[z] && !s.px[z]);
        nvmtl_ptf_watch_add(&w, xh); nvmtl_ptf_watch_add(&w, xh); nvmtl_ptf_watch_add(&w, 0);
        assert(w.n == 1);
        // a window's passes as #923 recorded them: 1312x844 at 1.284 ms, 2400x1622 at 2.682 ms, full screen at 1.032 ms
        for (unsigned i = 0; i < 30; i++) nvmtl_ptf_add(&s, &w, xh, 1284000, 1312ull * 844);
        for (unsigned i = 0; i < 8; i++) nvmtl_ptf_add(&s, &w, xh, 2682000, 2400ull * 1622);
        for (unsigned i = 0; i < 100; i++) nvmtl_ptf_add(&s, &w, xh, 1032000, 2880ull * 1920);
        for (unsigned i = 0; i < 5; i++) nvmtl_ptf_add(&s, &w, xh, 11000, 300ull * 200);
        // passes that start with another function, with the function's other build before it is seen, with none
        for (unsigned i = 0; i < 40; i++) nvmtl_ptf_add(&s, &w, img, 900000, 1312ull * 844);
        nvmtl_ptf_add(&s, &w, xh_other_route, 1284000, 1312ull * 844);
        nvmtl_ptf_add(&s, &w, 0, 1284000, 1312ull * 844);
        assert(s.n[0] == 100 && s.ns[0] == 100ull * 1032000 && s.px[0] == 100ull * 2880 * 1920);
        assert(s.n[1] == 8 && s.ns[1] == 8ull * 2682000 && s.px[1] == 8ull * 2400 * 1622);
        assert(s.n[2] == 30 && s.ns[2] == 30ull * 1284000 && s.px[2] == 30ull * 1312 * 844);
        assert(s.n[3] == 5 && s.ns[3] == 5ull * 11000 && s.px[3] == 5ull * 300 * 200);
        const double per = (double)s.ns[2] / (double)s.px[2];   // ms per MP, #923's 1.16
        assert(per > 1.159 && per < 1.160);
        nvmtl_ptf_watch_add(&w, xh_other_route);   // the same function built by the other route: its passes count too
        nvmtl_ptf_add(&s, &w, xh_other_route, 1000000, 1312ull * 844);
        assert(w.n == 2 && s.n[2] == 31 && s.ns[2] == 30ull * 1284000 + 1000000);
        // area bounds: 1 MP, 2 MP and 4 MP open their class
        assert(nvmtl_ptf_size(999999) == 3 && nvmtl_ptf_size(1000000) == 2 && nvmtl_ptf_size(1999999) == 2);
        assert(nvmtl_ptf_size(2000000) == 1 && nvmtl_ptf_size(3999999) == 1 && nvmtl_ptf_size(4000000) == 0);
        for (uint32_t h = 1; h <= 2 * NVMTL_PTF_HASHES; h++) nvmtl_ptf_watch_add(&w, h);   // a full list keeps what it has
        assert(w.n == NVMTL_PTF_HASHES && nvmtl_ptf_watched(&w, xh) && nvmtl_ptf_watched(&w, xh_other_route));
    }

    // Line budget: a 10 s window's largest values with three 63-character function names (nvmtl_vk_pt_name keeps 63).
    nvmtl_pass_stats ps; memset(&ps, 0, sizeof ps);
    const uint64_t big = 9999999999ull, ns = 999999ull * 1000000ull;   // ten-digit counts, 999999 ms
    ps.buffers = ps.passes = ps.unread = ps.pools_made = ps.fs_other_n = big; ps.gpu_ns = ps.fs_other_ns = ns;
    for (unsigned k = 0; k < NVMTL_PTS_KINDS; k++)
        for (unsigned z = 0; z < NVMTL_PTS_SIZES; z++) { ps.n[k][z] = big; ps.ns[k][z] = ns; ps.px[k][z] = 999999ull * 1000000ull; }
    for (unsigned i = 0; i < NVMTL_PTS_FS; i++) { ps.fs[i] = 0xffffffffu - i; ps.fs_ns[i] = ns; ps.fs_n[i] = big; }
    for (unsigned z = 0; z < NVMTL_PTF_SIZES; z++) { ps.fn.n[z] = big; ps.fn.ns[z] = ns; ps.fn.px[z] = 999999ull * 1000000ull; }
    ps.since_ns = 99999989ull * 1000000000ull; ps.until_ns = 99999999ull * 1000000000ull;   // three years of uptime
    const unsigned top[3] = { 0, 1, 2 };
    char name[64]; memset(name, 'n', 63); name[63] = 0;
    const char *const names[3] = { name, name, name };
    char out[NVMTL_GPU_LINES][NVMTL_GPU_LINE_MAX];
    const int longest = nvmtl_gpu_lines(&ps, top, names, out);
    assert(longest < NVMTL_GPU_LINE_MAX);
    assert(strstr(out[0], "unread 9999999999") && strstr(out[0], "query pools made 9999999999"));
    const unsigned none[3] = { NVMTL_PTS_FS, NVMTL_PTS_FS, NVMTL_PTS_FS };
    const char *const nonames[3] = { NULL, NULL, NULL };
    assert(nvmtl_gpu_lines(&ps, none, nonames, out) < NVMTL_GPU_LINE_MAX);
    printf("GpuLinesPoolTests: ok (longest line %d of %d)\n", longest, NVMTL_GPU_LINE_MAX - 1);
    return 0;
}
