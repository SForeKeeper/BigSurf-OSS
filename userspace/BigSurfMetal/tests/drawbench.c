// drawbench (PLAN-drawpath section 4, #100 D4 DPb): the bundle's real Vulkan backend on real ANV, over the xe DRM shim
// on the Mac, driven through its exported nvmtl_vk_* entry points in CoreAnimation's draw pattern. It measures the
// draw path's CPU cost (descriptor sets, binds, ANV command emission) per draw and checks the operation budgets; it
// does not reach the Objective-C encoder. Absolute ns are the Mac's under Rosetta; the before/after ratio carries.
//
// Build (beside backend-probe):
//   xcrun clang -target x86_64-apple-macos14.4 -O2 -Wall -Wextra -Werror tests/drawbench.c -o drawbench -framework CoreFoundation
// Run over the xe noop shim (userspace/BigSurfXe/shim/build.py), the bundle's own ICD and no shader cache:
//   MESA_SHADER_CACHE_DISABLE=true INTEL_STUB_GPU_PLATFORM=lnl DYLD_INSERT_LIBRARIES=<shim>/libbsxe_xe_noop_drm_shim.dylib \
//   NVMTL_NO_POOL_REUSE=1 NVMTL_LOG_PATH=<dir>/nvmtl.log [NVMTL_OPT=0x1f] ./drawbench <bundle>/Contents/MacOS/BigSurfMTLDriver [cbs=1000] [draws=46] [--budget]
// NVMTL_NO_POOL_REUSE=1: the shim executes nothing, so the command-pool keep witness never lands and the backend
// would shut down at the first retire; without pool reuse no witness is recorded. Prints one JSON line; with
// --budget exits non-zero when a section 4 budget fails. The #123 framebuffer and fence budgets apply to the
// bigsurf-metal-opt bits that are on (NVMTL_OPT, nvmtl_opt.h; absent = all off).
//
// Shaders: glslangValidator -V --target-env vulkan1.1 of the GLSL below. The vertex stage reads the address table
// (binding 640) and one attribute from buffer 1; the fragment stages read texture 32 with sampler 160 and declare
// [[color(0)]] at binding 192, which is not a slot of the set layout (the upstream 0043 case).
//   #version 450
//   layout(location = 0) in vec4 pos;
//   layout(set = 0, binding = 640, std140) uniform Table { uvec4 t[96]; } tab;
//   void main() { gl_Position = pos + vec4(float(tab.t[0].x & 1u)); }
//
//   #version 450
//   layout(set = 1, binding = 32) uniform texture2D tex;
//   layout(set = 1, binding = 160) uniform sampler samp;
//   layout(set = 1, binding = 192) uniform texture2D colorFetch;
//   layout(location = 0) out vec4 o;
//   void main() { o = texture(sampler2D(tex, samp), vec2(0.5)); }
// db_b.frag: the same with texture(...vec2(0.25)) * 0.5
// db_heap.frag (#405 B2): texture 0 read through the bindless heap at the slot the table carries in entry 2 * 32 + 0,
// as a NIR-route function compiled with heap textures reads it; it declares no texture binding.
//   #version 450
//   #extension GL_EXT_nonuniform_qualifier : require
//   layout(set = 1, binding = 640, std140) uniform Table { uvec4 t[96]; } tab;
//   layout(set = 2, binding = 0) uniform texture2D heap[];
//   layout(set = 1, binding = 160) uniform sampler samp;
//   layout(location = 0) out vec4 o;
//   void main() { o = texture(sampler2D(heap[tab.t[32].x], samp), vec2(0.5)); }
// db_tab.frag: reads the table, texture 32 and sampler 160, and no heap (its mask covers the heap reader's).
//   #version 450
//   layout(set = 1, binding = 640, std140) uniform Table { uvec4 t[96]; } tab;
//   layout(set = 1, binding = 32) uniform texture2D tex;
//   layout(set = 1, binding = 160) uniform sampler samp;
//   layout(location = 0) out vec4 o;
//   void main() { o = texture(sampler2D(tex, samp), vec2(0.5)) * float(tab.t[0].x & 1u); }
#include <CoreFoundation/CoreFoundation.h>
#include <dlfcn.h>
#include <mach/mach.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <time.h>
#include <utime.h>
#include "../plugin/nvmtl_vk.h"

#include "drawbench_spv.h"

// Each entry point shadows its declaration in nvmtl_vk.h with a pointer of the same type from the bundle.
#define SYM(name) __typeof__(name) *name = dlsym(bundle, #name); if (!name) { fprintf(stderr, "missing %s\n", #name); return 3; }

typedef const void *(*NSDataRef_get)(CFStringRef path, uint32_t info[4], int *source);   // nvmtl_lowered_get

static uint64_t now_ns(void) { return clock_gettime_nsec_np(CLOCK_UPTIME_RAW); }

int main(int argc, char **argv)
{
    if (argc < 2) { fprintf(stderr, "usage: drawbench <BigSurfMTLDriver> [command buffers] [draws] [--budget]\n"); return 2; }
    const unsigned ncb = argc > 2 ? (unsigned)atoi(argv[2]) : 1000, ndraw = argc > 3 ? (unsigned)atoi(argv[3]) : 46;
    const int budget = argc > 4 && !strcmp(argv[4], "--budget");
    void *bundle = dlopen(argv[1], RTLD_NOW | RTLD_LOCAL);
    if (!bundle) { fprintf(stderr, "dlopen: %s\n", dlerror()); return 3; }
    SYM(nvmtl_vk_init)
    SYM(nvmtl_vk_buffer_create)
    SYM(nvmtl_vk_image_create)
    SYM(nvmtl_vk_image_create_fmt)
    SYM(nvmtl_vk_sampler_create)
    SYM(nvmtl_vk_pipeline_create_rt)
    SYM(nvmtl_vk_queue_create)
    SYM(nvmtl_vk_cmd_begin)
    SYM(nvmtl_vk_cmd_begin_pass)
    SYM(nvmtl_vk_bind_buffer)
    SYM(nvmtl_vk_bind_buffer_offset)
    SYM(nvmtl_vk_bind_texture_view)
    SYM(nvmtl_vk_bind_sampler)
    SYM(nvmtl_vk_cmd_bind_pipeline)
    SYM(nvmtl_vk_cmd_bind_set)
    SYM(nvmtl_vk_cmd_set_topology)
    SYM(nvmtl_vk_cmd_vertex_inputs)
    SYM(nvmtl_vk_cmd_draw_indexed)
    SYM(nvmtl_vk_cmd_end_render)
    SYM(nvmtl_vk_submit_wait_at)
    SYM(nvmtl_vk_image_create_typed)
    SYM(nvmtl_vk_cmd_attachment_view_n)
    SYM(nvmtl_vk_image_read)
    SYM(nvmtl_vk_image_destroy)
    SYM(nvmtl_vk_depth_create_usage)
    SYM(nvmtl_vk_tex_park_take)
    SYM(nvmtl_vk_tex_park_put)
    SYM(nvmtl_vk_tex_park_use)
    SYM(nvmtl_vk_desc_pools)
    SYM(nvmtl_vk_op_counts)
    SYM(nvmtl_vk_fb_cached)
    SYM(nvmtl_vk_opt)
    SYM(nvmtl_vk_cmd_set_scissor)
    SYM(nvmtl_vk_inflight_new)
    SYM(nvmtl_vk_inflight_free)
    SYM(nvmtl_vk_submit_begin_at)
    SYM(nvmtl_vk_submit_finish)
    SYM(nvmtl_vk_heap_census)
    SYM(nvmtl_vk_cmd_empty_pass)
    SYM(nvmtl_vk_cmd_clear_image)
    SYM(nvmtl_vk_image_create_ms)

    // Step 1 (PLAN-drawpath section 4): the backend and one pipeline come up under the DRM shim.
    if (nvmtl_vk_init()) { fprintf(stderr, "nvmtl_vk_init failed\n"); return 4; }
    nvk_image target = {0}, tex[4] = {{0}};
    if (nvmtl_vk_image_create(256, 256, &target)) { fprintf(stderr, "target image failed\n"); return 5; }
    for (int k = 0; k < 4; k++) if (nvmtl_vk_image_create(64, 64, &tex[k])) { fprintf(stderr, "texture %d failed\n", k); return 5; }
    nvk_rt rt; memset(&rt, 0, sizeof rt);
    rt.ncol = 1; rt.cfmt[0] = target.fmt;
    rt.blend[0] = (nvk_blend_state){ 1, 1, 7, 0, 1, 7, 0, 0xf };   // premultiplied over: ONE, ONE_MINUS_SRC_ALPHA, ADD
    nvk_vertex_input vin; memset(&vin, 0, sizeof vin);
    vin.nattr = 1; vin.attr[0].location = 0; vin.attr[0].buffer = 1; vin.attr[0].mtlfmt = 31 /* MTLVertexFormatFloat4 */;
    vin.layout[1].stride = 16; vin.layout[1].step = 1 /* per vertex */; vin.layout[1].rate = 1;
    nvk_pipeline pipe[2]; memset(pipe, 0, sizeof pipe);
    if (nvmtl_vk_pipeline_create_rt(spv_db_vert, sizeof spv_db_vert, spv_db_a_frag, sizeof spv_db_a_frag, &rt, &vin, 1, NULL, &pipe[0]) ||
        nvmtl_vk_pipeline_create_rt(spv_db_vert, sizeof spv_db_vert, spv_db_b_frag, sizeof spv_db_b_frag, &rt, &vin, 1, NULL, &pipe[1])) {
        fprintf(stderr, "pipeline creation failed\n"); return 6;
    }
    nvk_buffer stream = {0}, verts = {0}, index = {0};
    if (nvmtl_vk_buffer_create(1u << 20, 1, &stream) || nvmtl_vk_buffer_create(4096, 1, &verts) || nvmtl_vk_buffer_create(4096, 1, &index)) {
        fprintf(stderr, "buffer creation failed\n"); return 5;
    }
    memset(verts.map, 0, 4096);
    uint16_t *ix = (uint16_t *)index.map; const uint16_t quad[6] = { 0, 1, 2, 2, 1, 3 }; memcpy(ix, quad, sizeof quad);
    nvk_sampler samp = {0};
    if (nvmtl_vk_sampler_create(1, 0, &samp)) { fprintf(stderr, "sampler failed\n"); return 5; }
    nvk_queue q = {0};
    if (nvmtl_vk_queue_create(&q)) { fprintf(stderr, "queue failed\n"); return 5; }
    nvk_pass ps; memset(&ps, 0, sizeof ps);
    ps.col[0] = &target; ps.colview[0] = target.view; ps.colw[0] = ps.w = 256; ps.colh[0] = ps.h = 256; ps.load = NVMTL_LOAD_ALL;

    // CoreAnimation's pattern: per command buffer one pass of ndraw draws; per draw the vertex stream advances, one
    // fragment texture out of four, one sampler, the pipeline changes every eight draws.
    uint64_t draw_ns = 0, cb_ns = 0, sets = 0, recycled = 0, reuse = 0, writes = 0, later_fresh = 0, later_writes = 0, draws = 0;
    uint64_t visits = 0, copies = 0, upds = 0, binds = 0, bskips = 0, tbytes = 0;   // #405 B1
    for (unsigned n = 0; n < ncb; n++) {
        nvk_cmdbuf c; memset(&c, 0, sizeof c);
        const uint64_t t0 = now_ns();
        if (nvmtl_vk_cmd_begin(&q, &c)) { fprintf(stderr, "cmd_begin failed at %u\n", n); return 7; }
        if (nvmtl_vk_cmd_begin_pass(&c, &ps, &pipe[0])) { fprintf(stderr, "begin_pass failed at %u\n", n); return 7; }
        nvmtl_vk_bind_buffer(&c, 0, 0, &stream, 0);
        nvmtl_vk_bind_buffer(&c, 0, 1, &verts, 0);
        const uint64_t t1 = now_ns();
        for (unsigned d = 0; d < ndraw; d++) {
            nvk_pipeline *p = &pipe[(d / 8) & 1];
            nvmtl_vk_bind_buffer_offset(&c, 0, 0, (size_t)d * 256);
            nvmtl_vk_bind_texture_view(&c, 1, 0, tex[d & 3].view);
            nvmtl_vk_bind_sampler(&c, 1, 0, &samp);
            nvmtl_vk_cmd_bind_pipeline(&c, p);
            nvmtl_vk_cmd_bind_set(&c, p);
            if (nvmtl_vk_cmd_set_topology(&c, 3) || nvmtl_vk_cmd_vertex_inputs(&c, p, NULL, 0)) { fprintf(stderr, "draw setup failed\n"); return 8; }
            nvmtl_vk_cmd_draw_indexed(&c, &index, 0, 6, 0, 1, 0, 0);
        }
        const uint64_t t2 = now_ns();
        nvmtl_vk_cmd_end_render(&c);
        if (c.skipped) { fprintf(stderr, "%u draws skipped in command buffer %u\n", c.skipped, n); return 9; }
        const unsigned taken = c.set_taken;
        const unsigned rec = c.set_recycled, wr = c.set_writes, ru = c.set_reuse;
        visits += c.slot_visits; copies += c.set_copies; upds += c.upd_calls; binds += c.bind_calls; bskips += c.bind_skips; tbytes += c.table_bytes;
        if (nvmtl_vk_submit_wait_at(&c, "drawbench")) { fprintf(stderr, "submit failed at %u\n", n); return 10; }
        const uint64_t t3 = now_ns();
        draw_ns += t2 - t1; cb_ns += t3 - t0; draws += ndraw;
        sets += taken; recycled += rec; reuse += ru; writes += wr;
        if (n) { later_fresh += taken - rec; later_writes += wr; }
        if (!n) { uint64_t drop[NVMTL_OC_N]; nvmtl_vk_op_counts(drop); }   // #123: count from the second command buffer on
    }
    uint64_t oc[NVMTL_OC_N]; nvmtl_vk_op_counts(oc);
    // #123 fix 2: a Clear attachment larger than the render area. On: the render pass is widened to the attachment
    // (no image clear, the Metal area kept for scissors), bigsurf-metal-opt bit 0x02; without it the whole-image clear
    // between barriers. With bit 0x01 a destroyed view takes its cached framebuffers along.
    int passfix = 1;
    {
        const int on = (nvmtl_vk_opt() & 0x02) != 0, cache = (nvmtl_vk_opt() & 0x01) != 0;
        nvk_pass wp = ps; wp.w = wp.h = 128; wp.load = 0;
        nvk_cmdbuf c; memset(&c, 0, sizeof c);
        uint64_t o[NVMTL_OC_N];
        if (nvmtl_vk_cmd_begin(&q, &c) || nvmtl_vk_cmd_begin_pass(&c, &wp, &pipe[0])) { fprintf(stderr, "pass: widened pass failed\n"); return 15; }
        nvmtl_vk_op_counts(o);
        if (on ? (o[NVMTL_OC_CLEAR_RP] != 1 || o[NVMTL_OC_CLEAR_IMG] || c.clip_w != 128 || c.clip_h != 128)
               : (o[NVMTL_OC_CLEAR_RP] || o[NVMTL_OC_CLEAR_IMG] != 1 || c.clip_w)) passfix = 0;
        nvmtl_vk_cmd_set_scissor(&c, 100, 100, 1000, 1000);
        nvmtl_vk_cmd_end_render(&c);
        if (c.clip_w) passfix = 0;
        if (nvmtl_vk_submit_wait_at(&c, "drawbench pass")) { fprintf(stderr, "pass: submit failed\n"); return 15; }
        nvk_image x; memset(&x, 0, sizeof x);
        if (nvmtl_vk_image_create(256, 256, &x)) { fprintf(stderr, "pass: image failed\n"); return 15; }
        nvk_pass xp = ps; xp.col[0] = &x; xp.colview[0] = x.view;
        for (int k = 0; k < 2; k++) {   // opened by pipe[0], then by pipe[1]: same attachment shape, a render pass each
            memset(&c, 0, sizeof c);
            if (nvmtl_vk_cmd_begin(&q, &c) || nvmtl_vk_cmd_begin_pass(&c, &xp, &pipe[k])) { fprintf(stderr, "pass: pass on a new view failed\n"); return 15; }
            nvmtl_vk_cmd_end_render(&c);
            if (nvmtl_vk_submit_wait_at(&c, "drawbench pass")) { fprintf(stderr, "pass: submit failed\n"); return 15; }
        }
        nvmtl_vk_op_counts(o);
        if (cache ? (o[NVMTL_OC_FB_NEW] != 1 || o[NVMTL_OC_FB_HIT] != 1) : o[NVMTL_OC_FB_NEW] != 2) passfix = 0;   // made once, then found
        const unsigned held = nvmtl_vk_fb_cached();
        nvmtl_vk_image_destroy(&x);
        if (cache && nvmtl_vk_fb_cached() != held - 1) passfix = 0;                    // gone with its view
        // A B8G8R8A8_UNORM target is a coverage-feedback attachment, as every WindowServer pass: widened too.
        nvk_image bg; memset(&bg, 0, sizeof bg); nvk_rt brt = rt; nvk_pipeline bp; memset(&bp, 0, sizeof bp);
        if (nvmtl_vk_image_create_fmt(256, 256, 1, &bg)) { fprintf(stderr, "pass: BGRA image failed\n"); return 15; }
        brt.cfmt[0] = bg.fmt;
        if (nvmtl_vk_pipeline_create_rt(spv_db_vert, sizeof spv_db_vert, spv_db_a_frag, sizeof spv_db_a_frag, &brt, &vin, 1, NULL, &bp)) {
            fprintf(stderr, "pass: BGRA pipeline failed\n"); return 15; }
        nvk_pass bpp = wp; bpp.col[0] = &bg; bpp.colview[0] = bg.view; bpp.colw[0] = bg.w; bpp.colh[0] = bg.h;
        memset(&c, 0, sizeof c);
        if (nvmtl_vk_cmd_begin(&q, &c) || nvmtl_vk_cmd_begin_pass(&c, &bpp, &bp)) { fprintf(stderr, "pass: BGRA widened pass failed\n"); return 15; }
        uint64_t ob[NVMTL_OC_N]; nvmtl_vk_op_counts(ob);
        const int bgra_ok = on ? (ob[NVMTL_OC_CLEAR_RP] == 1 && !ob[NVMTL_OC_CLEAR_IMG] && c.clip_w == 128)
                               : (!ob[NVMTL_OC_CLEAR_RP] && ob[NVMTL_OC_CLEAR_IMG] == 1 && !c.clip_w);
        const unsigned bclip = c.clip_w;
        nvmtl_vk_cmd_end_render(&c);
        if (nvmtl_vk_submit_wait_at(&c, "drawbench pass")) { fprintf(stderr, "pass: BGRA submit failed\n"); return 15; }
        nvmtl_vk_image_destroy(&bg);
        if (!bgra_ok) { passfix = 0; fprintf(stderr, "pass: BGRA (feedback) target: clear_rp %llu clear_img %llu clip %u\n",
                                             (unsigned long long)ob[NVMTL_OC_CLEAR_RP], (unsigned long long)ob[NVMTL_OC_CLEAR_IMG], bclip); }
        // A pass on level 1 of a mipmapped target, in two command buffers (WindowServer's per-frame passes on a
        // level or slice): with bit 0x01 its view is kept with the image, so the second pass finds the view and the
        // framebuffer; without it each pass makes a view, retired with its command buffer, and a framebuffer.
        {
            nvk_image mip; memset(&mip, 0, sizeof mip);
            if (nvmtl_vk_image_create_typed(256, 256, target.fmt, 4, 0, 4, 0, 2, 1, &mip)) { fprintf(stderr, "pass: mip image failed\n"); return 15; }
            uint64_t om[NVMTL_OC_N]; nvmtl_vk_op_counts(om);
            void *lv[2] = { NULL, NULL };
            for (int k = 0; k < 2; k++) {
                nvk_pass mp = ps; uint32_t mw = 0, mh = 0;
                memset(&c, 0, sizeof c);
                if (nvmtl_vk_cmd_begin(&q, &c) || nvmtl_vk_cmd_attachment_view_n(&c, &mip, 0, 1, 0, 1, 0, 0, &mp.colview[0], &mw, &mh)) {
                    fprintf(stderr, "pass: level-1 view failed\n"); return 15; }
                mp.col[0] = &mip; mp.colw[0] = mw; mp.colh[0] = mh; mp.w = mw; mp.h = mh; mp.load = 0; lv[k] = mp.colview[0];
                if (nvmtl_vk_cmd_begin_pass(&c, &mp, &pipe[k])) { fprintf(stderr, "pass: level-1 pass failed\n"); return 15; }
                nvmtl_vk_cmd_end_render(&c);
                if (nvmtl_vk_submit_wait_at(&c, "drawbench pass")) { fprintf(stderr, "pass: submit failed\n"); return 15; }
            }
            nvmtl_vk_op_counts(om);
            const int mipok = cache ? (om[NVMTL_OC_FB_NEW] == 1 && om[NVMTL_OC_FB_HIT] == 1 && om[NVMTL_OC_AV_NEW] == 1 && om[NVMTL_OC_AV_KEPT] == 1 &&
                                       lv[0] == lv[1] && om[NVMTL_OC_FB_MISS_VIEWS] == 1)
                                    : (om[NVMTL_OC_FB_NEW] == 2 && om[NVMTL_OC_AV_NEW] == 2 && !om[NVMTL_OC_AV_KEPT]);
            const unsigned long long made = om[NVMTL_OC_AV_NEW], kept = om[NVMTL_OC_AV_KEPT];
            const unsigned mheld = nvmtl_vk_fb_cached();
            nvmtl_vk_image_destroy(&mip);
            nvmtl_vk_op_counts(om);
            const int mipgone = cache ? nvmtl_vk_fb_cached() == mheld - 1 && om[NVMTL_OC_FB_DROP] == 1 : 1;   // the kept view goes with its image
            if (!mipok || !mipgone) { passfix = 0; fprintf(stderr, "pass: level-1 target: views made %llu kept %llu, gone %d\n",
                made, kept, mipgone); }
        }
        if (!passfix) fprintf(stderr, "pass: #123 pass check FAILED (fb_new %llu hit %llu, cached %u)\n",
                              (unsigned long long)o[NVMTL_OC_FB_NEW], (unsigned long long)o[NVMTL_OC_FB_HIT], held);
    }
    // R2-P1 (PLAN-rest): the first pool holds 256 sets outside WindowServer. One command buffer of 200 draws, each
    // rebinding a fragment texture (a new set per draw), fits in it with the main loop's sets; one of 300 outgrows it:
    // a second pool opens and every draw gets its set.
    for (unsigned round = 0; round < 2; round++) {
        const unsigned nd = round ? 300 : 200, want_pools = round ? 2 : 1, want_sets = round ? 256 + 2048 : 256;
        nvk_cmdbuf c; memset(&c, 0, sizeof c);
        if (nvmtl_vk_cmd_begin(&q, &c) || nvmtl_vk_cmd_begin_pass(&c, &ps, &pipe[0])) { fprintf(stderr, "pools: begin failed\n"); return 13; }
        nvmtl_vk_bind_buffer(&c, 0, 0, &stream, 0);
        nvmtl_vk_bind_buffer(&c, 0, 1, &verts, 0);
        for (unsigned d = 0; d < nd; d++) {
            nvmtl_vk_bind_buffer_offset(&c, 0, 0, (size_t)d * 256);
            nvmtl_vk_bind_texture_view(&c, 1, 0, tex[d & 3].view);
            nvmtl_vk_bind_sampler(&c, 1, 0, &samp);
            nvmtl_vk_cmd_bind_pipeline(&c, &pipe[0]);
            nvmtl_vk_cmd_bind_set(&c, &pipe[0]);
            if (nvmtl_vk_cmd_set_topology(&c, 3) || nvmtl_vk_cmd_vertex_inputs(&c, &pipe[0], NULL, 0)) { fprintf(stderr, "pools: draw setup failed\n"); return 13; }
            nvmtl_vk_cmd_draw_indexed(&c, &index, 0, 6, 0, 1, 0, 0);
        }
        nvmtl_vk_cmd_end_render(&c);
        unsigned pool_sets = 0;
        const unsigned pools = nvmtl_vk_desc_pools(&pool_sets);
        if (c.skipped || c.set_taken < nd || pools != want_pools || pool_sets != want_sets) {
            fprintf(stderr, "pools: %u draws: %u skipped, %u sets, %u pools of %u sets\n", nd, c.skipped, c.set_taken, pools, pool_sets); return 13; }
        if (nvmtl_vk_submit_wait_at(&c, "drawbench pools")) { fprintf(stderr, "pools: submit failed\n"); return 13; }
    }
    // R6 texture park (PLAN-rest): a render target cleared to one, released and made again with the same key gets the
    // same image back, marked; a Load pass makes it read zero and drops the mark. A taken image first used inside an
    // open pass is cleared in that command buffer's prologue. Not timed. On the noop shim nothing executes, so the
    // read-back zero is checked for real only on hardware; the handles, marks and prologue queue are checked here.
    int park = 1;
    {
        nvk_image a; memset(&a, 0, sizeof a);
        const nvmtl_tex_park_key k = { 64, 64, target.fmt, 1, 1, 1, 2 /* MTLTextureType2D */, 0, 0, 0x5 /* ShaderRead | RenderTarget */ };
        nvmtl_tex_park_key other = k; other.usage = 0x1;
        if (nvmtl_vk_image_create_typed(64, 64, target.fmt, 4, 0, 1, 0, 2, 1, &a)) { fprintf(stderr, "park: image failed\n"); return 12; }
        nvk_pass pp; memset(&pp, 0, sizeof pp);
        pp.col[0] = &a; pp.colview[0] = a.view; pp.colw[0] = pp.w = 64; pp.colh[0] = pp.h = 64; pp.load = 0;
        for (int ch = 0; ch < 4; ch++) pp.clear[0][ch] = 1.0f;
        nvk_cmdbuf c; memset(&c, 0, sizeof c);
        if (nvmtl_vk_cmd_begin(&q, &c) || nvmtl_vk_cmd_begin_pass(&c, &pp, &pipe[0])) { fprintf(stderr, "park: first pass failed\n"); return 12; }
        nvmtl_vk_cmd_end_render(&c);
        if (nvmtl_vk_submit_wait_at(&c, "drawbench park")) { fprintf(stderr, "park: first submit failed\n"); return 12; }
        void *const handle = a.img;
        nvk_image b; memset(&b, 0, sizeof b);
        if (nvmtl_vk_tex_park_put(&k, &a) || a.img) park = 0;                          // parked, and the texture's copy cleared
        if (!nvmtl_vk_tex_park_take(&other, &b)) park = 0;                              // another key misses
        if (nvmtl_vk_tex_park_take(&k, &b) || b.img != handle || !b.park_dirty) park = 0;   // the same image, marked
        pp.col[0] = &b; pp.colview[0] = b.view; pp.load = NVMTL_LOAD_ALL;
        memset(&c, 0, sizeof c);
        if (nvmtl_vk_cmd_begin(&q, &c) || nvmtl_vk_cmd_begin_pass(&c, &pp, &pipe[0])) { fprintf(stderr, "park: Load pass failed\n"); return 12; }
        nvmtl_vk_cmd_end_render(&c);
        if (b.park_dirty) park = 0;                                                     // the pass loaded it as cleared
        if (nvmtl_vk_submit_wait_at(&c, "drawbench park")) { fprintf(stderr, "park: Load submit failed\n"); return 12; }
        uint8_t px[64 * 64 * 4]; memset(px, 0xa5, sizeof px);
        if (nvmtl_vk_image_read(&q, &b, px, 64 * 4)) park = 0;
        for (size_t at = 0; at < sizeof px; at++) if (px[at]) { park = 0; break; }     // it reads zero
        // Parked again and taken, then first used inside an open pass: the clear waits for the prologue.
        if (nvmtl_vk_tex_park_put(&k, &b) || nvmtl_vk_tex_park_take(&k, &b) || !b.park_dirty) park = 0;
        pp.col[0] = &target; pp.colview[0] = target.view; pp.colw[0] = pp.colh[0] = pp.w = pp.h = 256;
        memset(&c, 0, sizeof c);
        if (nvmtl_vk_cmd_begin(&q, &c) || nvmtl_vk_cmd_begin_pass(&c, &pp, &pipe[0])) { fprintf(stderr, "park: sampling pass failed\n"); return 12; }
        nvmtl_vk_tex_park_use(&c, &b);
        if (b.park_dirty || c.npclr != 1) park = 0;
        nvmtl_vk_cmd_end_render(&c);
        if (nvmtl_vk_submit_wait_at(&c, "drawbench park")) { fprintf(stderr, "park: sampling submit failed\n"); return 12; }
        nvmtl_vk_image_destroy(&b);
        if (!park) fprintf(stderr, "park: texture park check FAILED\n");
    }
    // #123 early submit (PLAN-early-submit stage 3): K passes recorded into one recording, and the same passes split
    // after K/2 into two recordings as a seal at an early point does, the first submitted before the rest is recorded
    // (mode 3). The split makes the same framebuffers and clears, clears each park image first used in a pass in the
    // prologue of the recording that uses it, leaves the same layouts and costs at most one more descriptor set.
    int split = 1;
    {
        enum { K = 8 };
        const nvmtl_tex_park_key pk_key = { 64, 64, target.fmt, 1, 1, 1, 2, 0, 0, 0x5 };
        uint64_t o[2][NVMTL_OC_N]; unsigned clears[2] = { 0, 0 }, setn[2] = { 0, 0 }, skipped = 0; uint32_t lay[2][3];
        for (int mode = 0; mode < 2 && split; mode++) {
            nvk_image pk[2]; memset(pk, 0, sizeof pk);
            for (int i = 0; i < 2; i++) if (nvmtl_vk_image_create_typed(64, 64, target.fmt, 4, 0, 1, 0, 2, 1, &pk[i])) { fprintf(stderr, "split: image failed\n"); return 16; }
            for (int i = 0; i < 2; i++) {   // drawn once (its memory is bound at first use), as the park check does
                nvk_pass pp; memset(&pp, 0, sizeof pp);
                pp.col[0] = &pk[i]; pp.colview[0] = pk[i].view; pp.colw[0] = pp.w = 64; pp.colh[0] = pp.h = 64;
                nvk_cmdbuf c0; memset(&c0, 0, sizeof c0);
                if (nvmtl_vk_cmd_begin(&q, &c0) || nvmtl_vk_cmd_begin_pass(&c0, &pp, &pipe[0])) { fprintf(stderr, "split: first pass failed\n"); return 16; }
                nvmtl_vk_cmd_end_render(&c0);
                if (nvmtl_vk_submit_wait_at(&c0, "drawbench split")) { fprintf(stderr, "split: first submit failed\n"); return 16; }
            }
            for (int i = 0; i < 2; i++)   // parked and taken back: marked for a clear before its first use
                if (nvmtl_vk_tex_park_put(&pk_key, &pk[i]) || nvmtl_vk_tex_park_take(&pk_key, &pk[i]) || !pk[i].park_dirty) split = 0;
            if (!split) { fprintf(stderr, "split: park put/take failed\n"); break; }
            uint64_t drop[NVMTL_OC_N]; nvmtl_vk_op_counts(drop);
            nvk_cmdbuf c[2]; memset(c, 0, sizeof c);
            nvmtl_inflight *f[2] = { NULL, NULL };
            int cur = 0;
            if (nvmtl_vk_cmd_begin(&q, &c[0])) { fprintf(stderr, "split: begin failed\n"); return 16; }
            for (unsigned k = 0; k < K; k++) {
                if (mode && k == K / 2) {   // the seal: the first recording goes, a new one begins
                    clears[mode] += c[0].npclr; setn[mode] += c[0].set_taken; skipped += c[0].skipped;
                    f[0] = nvmtl_vk_inflight_new();
                    if (!f[0] || nvmtl_vk_submit_begin_at(&c[0], f[0], "drawbench split")) { fprintf(stderr, "split: early submit failed\n"); return 16; }
                    if (nvmtl_vk_cmd_begin(&q, &c[1])) { fprintf(stderr, "split: second begin failed\n"); return 16; }
                    cur = 1;
                }
                nvk_cmdbuf *cc = &c[cur];
                if (nvmtl_vk_cmd_begin_pass(cc, &ps, &pipe[0])) { fprintf(stderr, "split: pass failed\n"); return 16; }
                nvmtl_vk_bind_buffer(cc, 0, 0, &stream, 0);
                nvmtl_vk_bind_buffer(cc, 0, 1, &verts, 0);
                if (k == 1) nvmtl_vk_tex_park_use(cc, &pk[0]);
                if (k == K / 2 + 1) nvmtl_vk_tex_park_use(cc, &pk[1]);
                for (unsigned d = 0; d < 4; d++) {
                    nvk_pipeline *p = &pipe[d & 1];
                    nvmtl_vk_bind_buffer_offset(cc, 0, 0, (size_t)d * 256);
                    nvmtl_vk_bind_texture_view(cc, 1, 0, tex[(k + d) & 3].view);
                    nvmtl_vk_bind_sampler(cc, 1, 0, &samp);
                    nvmtl_vk_cmd_bind_pipeline(cc, p);
                    nvmtl_vk_cmd_bind_set(cc, p);
                    if (nvmtl_vk_cmd_set_topology(cc, 3) || nvmtl_vk_cmd_vertex_inputs(cc, p, NULL, 0)) { fprintf(stderr, "split: draw setup failed\n"); return 16; }
                    nvmtl_vk_cmd_draw_indexed(cc, &index, 0, 6, 0, 1, 0, 0);
                }
                nvmtl_vk_cmd_end_render(cc);
            }
            clears[mode] += c[cur].npclr; setn[mode] += c[cur].set_taken; skipped += c[cur].skipped;
            f[cur] = nvmtl_vk_inflight_new();
            if (!f[cur] || nvmtl_vk_submit_begin_at(&c[cur], f[cur], "drawbench split")) { fprintf(stderr, "split: submit failed\n"); return 16; }
            for (int i = 0; i <= cur; i++) { if (nvmtl_vk_submit_finish(f[i])) { fprintf(stderr, "split: finish failed\n"); return 16; } nvmtl_vk_inflight_free(f[i]); }
            nvmtl_vk_op_counts(o[mode]);
            lay[mode][0] = target.layout; lay[mode][1] = pk[0].layout; lay[mode][2] = pk[1].layout;
            for (int i = 0; i < 2; i++) nvmtl_vk_image_destroy(&pk[i]);
        }
        if (split && (skipped || clears[0] != 2 || clears[1] != 2 || setn[1] > setn[0] + 1 || memcmp(lay[0], lay[1], sizeof lay[0]) ||
                      o[0][NVMTL_OC_FB_NEW] != o[1][NVMTL_OC_FB_NEW] || o[0][NVMTL_OC_FB_HIT] != o[1][NVMTL_OC_FB_HIT] ||
                      o[0][NVMTL_OC_CLEAR_IMG] != o[1][NVMTL_OC_CLEAR_IMG] || o[0][NVMTL_OC_CLEAR_RP] != o[1][NVMTL_OC_CLEAR_RP])) split = 0;
        if (!split) fprintf(stderr, "split: #123 early-submit split check FAILED (clears %u/%u, sets %u/%u, skipped %u, fb_hit %llu/%llu)\n",
                            clears[0], clears[1], setn[0], setn[1], skipped, (unsigned long long)o[0][NVMTL_OC_FB_HIT], (unsigned long long)o[1][NVMTL_OC_FB_HIT]);
    }
    // #123 per-draw descriptors (measurement): draws binding texture 0, 1, 0 with everything else equal. The third
    // draw's fragment set equals the first's, made earlier in the same recording: one repeat (set_dup).
    int dupok = 1; unsigned dups = 0;
    {
        nvk_cmdbuf c; memset(&c, 0, sizeof c);
        if (nvmtl_vk_cmd_begin(&q, &c) || nvmtl_vk_cmd_begin_pass(&c, &ps, &pipe[0])) { fprintf(stderr, "dup: begin failed\n"); return 17; }
        nvmtl_vk_bind_buffer(&c, 0, 0, &stream, 0);
        nvmtl_vk_bind_buffer(&c, 0, 1, &verts, 0);
        for (unsigned d = 0; d < 3; d++) {
            nvmtl_vk_bind_texture_view(&c, 1, 0, tex[d == 1].view);
            nvmtl_vk_bind_sampler(&c, 1, 0, &samp);
            nvmtl_vk_cmd_bind_pipeline(&c, &pipe[0]);
            nvmtl_vk_cmd_bind_set(&c, &pipe[0]);
            if (nvmtl_vk_cmd_set_topology(&c, 3) || nvmtl_vk_cmd_vertex_inputs(&c, &pipe[0], NULL, 0)) { fprintf(stderr, "dup: draw setup failed\n"); return 17; }
            nvmtl_vk_cmd_draw_indexed(&c, &index, 0, 6, 0, 1, 0, 0);
        }
        nvmtl_vk_cmd_end_render(&c);
        dups = c.set_dup;
        // #405 B1: with bigsurf-metal-opt 0x40 the key is kept only under NVMTL_ENC78_CENSUS
        const unsigned want = (nvmtl_vk_opt() & 0x40) && !getenv("NVMTL_ENC78_CENSUS") ? 0 : 1;
        if (dups != want || c.skipped) dupok = 0;
        if (nvmtl_vk_submit_wait_at(&c, "drawbench dup")) { fprintf(stderr, "dup: submit failed\n"); return 17; }
        if (!dupok) fprintf(stderr, "dup: #123 repeated-set count FAILED (%u; %u sets)\n", dups, c.set_taken);
    }
    // #405 B1: eight draws that rebind nothing after the first. With bigsurf-metal-opt 0x40 the sets and offsets of
    // draws 2-8 equal the first draw's, so one vkCmdBindDescriptorSets; without it one per draw. A pipeline change to
    // the other pipeline (same layout class) keeps the bind; a rebound texture costs one.
    int skipok = 1; unsigned skip_binds = 0, skip_skips = 0;
    {
        nvk_cmdbuf c; memset(&c, 0, sizeof c);
        if (nvmtl_vk_cmd_begin(&q, &c) || nvmtl_vk_cmd_begin_pass(&c, &ps, &pipe[0])) { fprintf(stderr, "skip: begin failed\n"); return 19; }
        nvmtl_vk_bind_buffer(&c, 0, 0, &stream, 0);
        nvmtl_vk_bind_buffer(&c, 0, 1, &verts, 0);
        nvmtl_vk_bind_texture_view(&c, 1, 0, tex[0].view);
        nvmtl_vk_bind_sampler(&c, 1, 0, &samp);
        for (unsigned d = 0; d < 10; d++) {
            nvk_pipeline *p = &pipe[d == 4];
            if (d == 8) nvmtl_vk_bind_texture_view(&c, 1, 0, tex[1].view);
            nvmtl_vk_cmd_bind_pipeline(&c, p);
            nvmtl_vk_cmd_bind_set(&c, p);
            if (nvmtl_vk_cmd_set_topology(&c, 3) || nvmtl_vk_cmd_vertex_inputs(&c, p, NULL, 0)) { fprintf(stderr, "skip: draw setup failed\n"); return 19; }
            nvmtl_vk_cmd_draw_indexed(&c, &index, 0, 6, 0, 1, 0, 0);
        }
        nvmtl_vk_cmd_end_render(&c);
        skip_binds = c.bind_calls; skip_skips = c.bind_skips;
        const int lean = (nvmtl_vk_opt() & 0x40) != 0;
        if (c.skipped || skip_binds + skip_skips != 10 || skip_binds != (lean ? 2u : 10u)) skipok = 0;
        if (nvmtl_vk_submit_wait_at(&c, "drawbench skip")) { fprintf(stderr, "skip: submit failed\n"); return 19; }
        if (!skipok) fprintf(stderr, "skip: #405 B1 bind count FAILED (%u binds, %u left out, want %u)\n", skip_binds, skip_skips, lean ? 2u : 10u);
    }
    // #405 B2: CoreAnimation's pattern with a fragment texture rebound on every draw, once through a pipeline that
    // samples texture binding 32 and once through one that reads the texture from the heap. The heap reader keeps
    // both sets for the whole encoder (a set per stage at the first draw, then a new table per changed stage), its
    // texture's heap slot is the one the table carries, and no bound texture lacks a slot (heap_miss 0).
    int heapok = 1; unsigned heap_sets[2] = { 0, 0 }, heap_upd[2] = { 0, 0 }, heap_tables[2] = { 0, 0 }, heap_miss = 0;
    uint64_t heap_ns[2] = { 0, 0 }, heap_tbytes[2] = { 0, 0 };
    {
        nvk_pipeline hp; memset(&hp, 0, sizeof hp);
        if (nvmtl_vk_pipeline_create_rt(spv_db_vert, sizeof spv_db_vert, spv_db_heap_frag, sizeof spv_db_heap_frag, &rt, &vin, 1, NULL, &hp)) {
            fprintf(stderr, "heap: heap-reading pipeline failed\n"); return 20; }
        for (int k = 0; k < 2; k++) {
            nvk_pipeline *p = k ? &hp : &pipe[0];
            nvk_cmdbuf c; memset(&c, 0, sizeof c);
            if (nvmtl_vk_cmd_begin(&q, &c) || nvmtl_vk_cmd_begin_pass(&c, &ps, p)) { fprintf(stderr, "heap: begin failed\n"); return 20; }
            nvmtl_vk_bind_buffer(&c, 0, 1, &verts, 0);
            nvmtl_vk_bind_sampler(&c, 1, 0, &samp);
            const uint64_t h0 = now_ns();
            for (unsigned d = 0; d < ndraw; d++) {
                nvmtl_vk_bind_buffer(&c, 0, 0, &stream, (size_t)d * 256);
                nvmtl_vk_bind_texture_view(&c, 1, 0, tex[d & 3].view);
                nvmtl_vk_cmd_bind_pipeline(&c, p);
                nvmtl_vk_cmd_bind_set(&c, p);
                if (nvmtl_vk_cmd_set_topology(&c, 3) || nvmtl_vk_cmd_vertex_inputs(&c, p, NULL, 0)) { fprintf(stderr, "heap: draw setup failed\n"); return 20; }
                nvmtl_vk_cmd_draw_indexed(&c, &index, 0, 6, 0, 1, 0, 0);
            }
            heap_ns[k] = now_ns() - h0; heap_tbytes[k] = c.table_bytes;
            nvmtl_vk_cmd_end_render(&c);
            heap_sets[k] = c.set_taken; heap_upd[k] = c.upd_calls; heap_tables[k] = c.address_count; heap_miss += c.heap_miss;
            if (c.skipped) heapok = 0;
            if (nvmtl_vk_submit_wait_at(&c, "drawbench heap")) { fprintf(stderr, "heap: submit failed\n"); return 20; }
        }
        uint32_t hc[3]; nvmtl_vk_heap_census(hc);
        // The texture pipeline makes a fragment set per draw; the heap reader one set per stage per encoder and one
        // table per stage per draw (the vertex stream moves, the texture slot changes).
        if (heap_sets[0] < ndraw || heap_sets[1] > 2 || heap_upd[1] > 2 || heap_tables[1] > 2 * ndraw || heap_miss || hc[0] < 4) heapok = 0;
        if (!heapok) fprintf(stderr, "heap: #405 B2 FAILED (sets %u/%u, updates %u/%u, tables %u/%u, heap_miss %u, live slots %u)\n",
                             heap_sets[0], heap_sets[1], heap_upd[0], heap_upd[1], heap_tables[0], heap_tables[1], heap_miss, hc[0]);
    }
    // #405 B1 (0x40) leaves the texture heap slots out of a table written for a stage that reads no heap. A heap reader
    // drawn after such a stage with nothing rebound must get a new table, not keep the one without its slots: ten
    // draws alternating a fragment stage that reads no heap (texture 0 rebound first, so it makes a set whose table
    // lacks the slots) and a heap reader whose mask that set covers.
    int stale_ok = 1; unsigned stale_new = 0;
    {
        nvk_pipeline tp, hp; memset(&tp, 0, sizeof tp); memset(&hp, 0, sizeof hp);
        if (nvmtl_vk_pipeline_create_rt(spv_db_vert, sizeof spv_db_vert, spv_db_tab_frag, sizeof spv_db_tab_frag, &rt, &vin, 1, NULL, &tp) ||
            nvmtl_vk_pipeline_create_rt(spv_db_vert, sizeof spv_db_vert, spv_db_heap_frag, sizeof spv_db_heap_frag, &rt, &vin, 1, NULL, &hp)) {
            fprintf(stderr, "stale: pipelines failed\n"); return 22; }
        nvk_cmdbuf c; memset(&c, 0, sizeof c);
        if (nvmtl_vk_cmd_begin(&q, &c) || nvmtl_vk_cmd_begin_pass(&c, &ps, &tp)) { fprintf(stderr, "stale: begin failed\n"); return 22; }
        nvmtl_vk_bind_buffer(&c, 0, 0, &stream, 0);
        nvmtl_vk_bind_buffer(&c, 0, 1, &verts, 0);
        nvmtl_vk_bind_buffer(&c, 1, 0, &stream, 0);
        nvmtl_vk_bind_texture_view(&c, 1, 0, tex[0].view);
        nvmtl_vk_bind_sampler(&c, 1, 0, &samp);
        for (unsigned d = 0; d < 10; d++) {
            nvk_pipeline *p = d & 1 ? &hp : &tp;
            if (!(d & 1)) nvmtl_vk_bind_texture_view(&c, 1, 0, tex[(d >> 1) & 1].view);
            const unsigned tables = c.address_count;
            nvmtl_vk_cmd_bind_pipeline(&c, p);
            nvmtl_vk_cmd_bind_set(&c, p);
            if (nvmtl_vk_cmd_set_topology(&c, 3) || nvmtl_vk_cmd_vertex_inputs(&c, p, NULL, 0)) { fprintf(stderr, "stale: draw setup failed\n"); return 22; }
            nvmtl_vk_cmd_draw_indexed(&c, &index, 0, 6, 0, 1, 0, 0);
            if (d & 1) { if (c.address_count > tables) stale_new++; else if (nvmtl_vk_opt() & 0x40) stale_ok = 0; }
        }
        nvmtl_vk_cmd_end_render(&c);
        if (c.skipped || c.heap_miss) stale_ok = 0;
        if (nvmtl_vk_submit_wait_at(&c, "drawbench stale")) { fprintf(stderr, "stale: submit failed\n"); return 22; }
        if (!stale_ok) fprintf(stderr, "stale: #405 B1 heap-slot table FAILED (%u of 5 heap draws got a new table)\n", stale_new);
    }
    // #124: a depth target a shader samples (made with SAMPLED usage) ends each pass in SHADER_READ_ONLY_OPTIMAL (5), so ANV resolves the HiZ
    // fast clear into the surface the sampler reads; one nothing samples stays in DEPTH_STENCIL_ATTACHMENT_OPTIMAL (3).
    // Per target: a clear-only depth pass, then a pass that loads it (the sampled one is brought back to 3 first).
    int depthok = 1;
    {
        nvk_rt drt = rt; drt.dfmt = 126;   // VK_FORMAT_D32_SFLOAT
        nvk_pipeline dp; memset(&dp, 0, sizeof dp);
        if (nvmtl_vk_pipeline_create_rt(spv_db_vert, sizeof spv_db_vert, spv_db_a_frag, sizeof spv_db_a_frag, &drt, &vin, 1, NULL, &dp)) {
            fprintf(stderr, "depth: pipeline failed\n"); return 18; }
        nvk_image dz[2]; memset(dz, 0, sizeof dz);
        for (int k = 0; k < 2; k++) if (nvmtl_vk_depth_create_usage(256, 256, 126, 2 /* DEPTH */, 1, 2, 1, 1, !k, &dz[k])) {
            fprintf(stderr, "depth: image failed\n"); return 18; }
        // Only the sampled one has VK_IMAGE_USAGE_SAMPLED_BIT (4): ANV keeps HiZ for the other (Mesa 9007)
        if (!dz[0].ds_sampled || dz[1].ds_sampled || !(dz[0].usage & 4u) || (dz[1].usage & 4u)) {
            depthok = 0; fprintf(stderr, "depth: usage 0x%x / 0x%x, ds_sampled %u / %u\n", dz[0].usage, dz[1].usage, dz[0].ds_sampled, dz[1].ds_sampled); }
        for (int k = 0; k < 2; k++) for (int load = 0; load < 2; load++) {
            nvk_pass dps = ps; dps.ds = &dz[k]; dps.dsview = dz[k].view; dps.clear_depth = 1.0f;
            dps.load = load ? NVMTL_LOAD_ALL : NVMTL_LOAD_COLOUR(0);
            const uint32_t before = dz[k].layout;
            nvk_cmdbuf c; memset(&c, 0, sizeof c);
            if (nvmtl_vk_cmd_begin(&q, &c) || nvmtl_vk_cmd_begin_pass(&c, &dps, &dp)) { fprintf(stderr, "depth: pass failed\n"); return 18; }
            const uint32_t open = dz[k].layout;
            nvmtl_vk_cmd_end_render(&c);
            if (nvmtl_vk_submit_wait_at(&c, "drawbench depth")) { fprintf(stderr, "depth: submit failed\n"); return 18; }
            const uint32_t want = k ? 3u : 5u;
            if (open != 3u || dz[k].layout != want) {
                depthok = 0;
                fprintf(stderr, "depth: %s target, %s pass: layout %u before, %u open, %u after (want 3 open, %u after)\n",
                        k ? "unsampled" : "sampled", load ? "Load" : "clear-only", before, open, dz[k].layout, want);
            }
        }
        for (int k = 0; k < 2; k++) nvmtl_vk_image_destroy(&dz[k]);
        if (!depthok) fprintf(stderr, "depth: #124 sampled-depth layout check FAILED\n");
    }
    // A colour attachment rests in SHADER_READ_ONLY_OPTIMAL (5), the layout the heap descriptor of its view names, so a
    // later pass samples it in the layout its descriptor says (#455). Every way a pass leaves an attachment is run on
    // the backend: a pass that clears, a pass that loads, a Load pass on an image a readback left in
    // TRANSFER_SRC_OPTIMAL (6), the clear of a pass with no draws, and a 4-sample pass that resolves.
    int colourok = 1;
    {
        nvk_image ct = {0}, ms = {0}, rs = {0};
        if (nvmtl_vk_image_create(256, 256, &ct) || nvmtl_vk_image_create(256, 256, &rs) ||
            nvmtl_vk_image_create_ms(256, 256, target.fmt, 4, 4, &ms)) { fprintf(stderr, "colour: image failed\n"); return 23; }
        static const char *const step[4] = { "clear pass", "Load pass", "Load pass after a readback", "clear with no draws" };
        static uint8_t px[256 * 256 * 4];
        for (int s = 0; s < 4; s++) {
            nvk_pass cps = ps; cps.col[0] = &ct; cps.colview[0] = ct.view; cps.load = s ? NVMTL_LOAD_ALL : 0;
            // The readback is the transfer that leaves the image somewhere else: the Load pass has to bring it back.
            if (s == 2 && (nvmtl_vk_image_read(&q, &ct, px, 256 * 4) || ct.layout != 6u)) {
                colourok = 0; fprintf(stderr, "colour: readback failed or left layout %u (want 6)\n", ct.layout); }
            const uint32_t before = ct.layout;
            nvk_cmdbuf c; memset(&c, 0, sizeof c);
            const float black[4] = { 0, 0, 0, 1 };
            if (nvmtl_vk_cmd_begin(&q, &c) ||
                (s == 3 ? nvmtl_vk_cmd_clear_image(&c, &ct, black) : nvmtl_vk_cmd_begin_pass(&c, &cps, &pipe[0]))) {
                fprintf(stderr, "colour: %s failed\n", step[s]); return 23; }
            const uint32_t open = ct.layout;   // what the tracker says while the pass is recorded
            if (s != 3) nvmtl_vk_cmd_end_render(&c);
            if (nvmtl_vk_submit_wait_at(&c, "drawbench colour")) { fprintf(stderr, "colour: submit failed\n"); return 23; }
            if (open != 5u || ct.layout != 5u) {
                colourok = 0;
                fprintf(stderr, "colour: %s: layout %u before, %u open, %u after (want 5)\n", step[s], before, open, ct.layout);
            }
        }
        nvk_pass mps; memset(&mps, 0, sizeof mps);
        mps.col[0] = &ms; mps.colview[0] = ms.view; mps.colw[0] = mps.w = 256; mps.colh[0] = mps.h = 256;
        mps.res[0] = &rs; mps.resview[0] = rs.view; mps.resw[0] = 256; mps.resh[0] = 256;
        nvk_cmdbuf c; memset(&c, 0, sizeof c);
        if (nvmtl_vk_cmd_begin(&q, &c) || nvmtl_vk_cmd_empty_pass(&c, &mps) || nvmtl_vk_submit_wait_at(&c, "drawbench colour resolve")) {
            fprintf(stderr, "colour: resolving pass failed\n"); return 23; }
        if (ms.layout != 5u || rs.layout != 5u) {
            colourok = 0; fprintf(stderr, "colour: resolving pass: 4-sample target %u, resolve target %u (want 5)\n", ms.layout, rs.layout); }
        nvmtl_vk_image_destroy(&ct); nvmtl_vk_image_destroy(&ms); nvmtl_vk_image_destroy(&rs);
        if (!colourok) fprintf(stderr, "colour: #455 colour attachment resting-layout check FAILED\n");
    }
    // R2-W (PLAN-rest): a hit on the process's own al2 file advances its mtime (the trimmer's and the warm's order).
    {
        NSDataRef_get lowered_get = (NSDataRef_get)dlsym(bundle, "nvmtl_lowered_get");
        if (!lowered_get) { fprintf(stderr, "missing nvmtl_lowered_get\n"); return 3; }
        char file[PATH_MAX]; const char *tmp = getenv("TMPDIR");
        snprintf(file, sizeof file, "%s/drawbench-%d.al2.c3.spv", tmp && *tmp ? tmp : "/tmp", (int)getpid());
        const uint32_t body[9] = { 0x07230203, 0x00010300, 0, 1, 0, 11, 12, 13, 14 };   // 20 bytes of module, 16 of info
        FILE *f = fopen(file, "wb");
        if (!f || fwrite(body, 1, sizeof body, f) != sizeof body) { fprintf(stderr, "al2: write failed\n"); return 14; }
        fclose(f);
        const time_t old = time(NULL) - 86400; struct utimbuf ut = { old, old }; struct stat st;
        CFStringRef p = CFStringCreateWithCString(NULL, file, kCFStringEncodingUTF8);
        uint32_t info[4] = { 0 }; int source = 0;
        const int ok = !utime(file, &ut) && lowered_get(p, info, &source) && source == 1 && info[0] == 11 && !stat(file, &st) &&
                       st.st_mtime > old + 3600;
        CFRelease(p); unlink(file);
        if (!ok) { fprintf(stderr, "al2: own hit did not advance the file's mtime (source %d)\n", source); return 14; }
    }
    const double dd = (double)draws;
    printf("{\"command_buffers\":%u,\"draws_per_cb\":%u,\"ns_per_draw\":%.0f,\"ns_per_cb\":%.0f,"
           "\"sets_per_draw\":%.3f,\"recycled_per_draw\":%.3f,\"reused_per_draw\":%.3f,\"writes_per_draw\":%.2f,"
           "\"fresh_sets_after_first_cb\":%llu,\"park_reuse_ok\":%d,\"fb_new_after_first_cb\":%llu,"
           "\"fence_new_after_first_cb\":%llu,\"pass_ok\":%d,\"split_ok\":%d,\"set_dup_ok\":%d,\"depth_layout_ok\":%d,\"colour_layout_ok\":%d,"
           "\"visits_per_set\":%.1f,\"copies_per_draw\":%.2f,\"updates_per_draw\":%.3f,\"binds_per_draw\":%.3f,"
           "\"binds_left_out_per_draw\":%.3f,\"table_bytes_per_draw\":%.0f,\"skip_ok\":%d,"
           "\"rebind_sets_tex\":%u,\"rebind_sets_heap\":%u,\"rebind_updates_heap\":%u,\"rebind_tables_heap\":%u,"
           "\"rebind_table_bytes_tex\":%llu,\"rebind_table_bytes_heap\":%llu,\"rebind_ns_per_draw_tex\":%.0f,\"rebind_ns_per_draw_heap\":%.0f,"
           "\"heap_miss\":%u,\"heap_ok\":%d,\"stale_new_tables\":%u,\"stale_ok\":%d}\n",
           ncb, ndraw, (double)draw_ns / dd, (double)cb_ns / ncb, (double)sets / dd, (double)recycled / dd,
           (double)reuse / dd, (double)writes / dd, (unsigned long long)later_fresh, park,
           (unsigned long long)oc[NVMTL_OC_FB_NEW], (unsigned long long)oc[NVMTL_OC_FENCE_NEW], passfix, split, dupok, depthok, colourok,
           sets ? (double)visits / (double)sets : 0.0, (double)copies / dd, (double)upds / dd, (double)binds / dd, (double)bskips / dd,
           (double)tbytes / dd, skipok, heap_sets[0], heap_sets[1], heap_upd[1], heap_tables[1],
           (unsigned long long)heap_tbytes[0], (unsigned long long)heap_tbytes[1], (double)heap_ns[0] / ndraw, (double)heap_ns[1] / ndraw, heap_miss, heapok, stale_new, stale_ok);
    if (!park) return 12;
    if (!split) return 16;
    if (!dupok) return 17;
    if (!passfix) return 15;
    if (!depthok) return 18;
    if (!colourok) return 23;
    if (!skipok) return 19;
    if (!heapok) return 20;
    if (!stale_ok) return 22;
    if (budget) {
        // Section 4 budgets: after the first command buffer no set is allocated, at most 16 writes per draw.
        const double later_draws = (double)(draws - ndraw);
        int bad = 0;
        if (later_fresh) { fprintf(stderr, "budget: %llu sets allocated after the first command buffer\n", (unsigned long long)later_fresh); bad = 1; }
        if (later_draws > 0 && later_writes / later_draws > 16.0) { fprintf(stderr, "budget: %.1f writes per draw\n", later_writes / later_draws); bad = 1; }
        // #123: after the first command buffer the same pass makes no framebuffer (fix 2) and its submit no fence (fix 4)
        if ((nvmtl_vk_opt() & 0x01) && oc[NVMTL_OC_FB_NEW]) { fprintf(stderr, "budget: %llu framebuffers made after the first command buffer\n", (unsigned long long)oc[NVMTL_OC_FB_NEW]); bad = 1; }
        if ((nvmtl_vk_opt() & 0x04) && oc[NVMTL_OC_FENCE_NEW]) { fprintf(stderr, "budget: %llu fences made after the first command buffer\n", (unsigned long long)oc[NVMTL_OC_FENCE_NEW]); bad = 1; }
        return bad ? 11 : 0;
    }
    return 0;
}
