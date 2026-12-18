// #105 N6.3 shader route (nvmtl_shader_route.h): the bigsurf_shader_compiler setting, the blob kinds, the per-pipeline
// route decision, the nircache names and acceptors, and the sidecar facts pipeline creation reads.
// Build: xcrun clang -fblocks -fsanitize=address,undefined -Wall -Wextra -Werror tests/ShaderRouteTests.c -o ShaderRouteTests && ./ShaderRouteTests
#include <assert.h>
#include <stdlib.h>
#include "../plugin/nvmtl_shader_route.h"
#include "../plugin/nvmtl_shader_store.h"
#include "../plugin/nvmtl_cache_io.h"
#include "../plugin/nvmtl_fill_plan.h"
#include "../plugin/nvmtl_dual_source.h"

static void expect(const char *boot, const char *env, int ws, int route, int invalid)
{
    const nvmtl_route_cfg c = nvmtl_route_decide(boot, env, ws);
    if (c.route != route || c.invalid != invalid) {
        fprintf(stderr, "boot \"%s\" env \"%s\" ws %d: route %d invalid %d, expected %d %d\n", boot ? boot : "(null)",
                env ? env : "(null)", ws, c.route, c.invalid, route, invalid);
        abort();
    }
}
// A minimal container of one stage: header, empty NIR blob, sidecar (+ n samplers).
static uint8_t *container(uint32_t stage, const char *build_id, uint32_t nsamp, size_t *len)
{
    const size_t so = (sizeof(bsn_container_header) + 7) & ~(size_t)7;
    const size_t sz = sizeof(bsn_sidecar) + nsamp * sizeof(bsn_sampler);
    uint8_t *b = calloc(1, so + sz);
    bsn_container_header *h = (bsn_container_header *)b;
    h->magic = BSN_CONTAINER_MAGIC; h->version = BSN_CONTAINER_VERSION; h->header_size = sizeof *h; h->stage = stage;
    snprintf(h->mesa_build_id, sizeof h->mesa_build_id, "%s", build_id);
    h->nir_offset = sizeof *h; h->nir_size = 0; h->sidecar_offset = so; h->sidecar_size = sz;
    bsn_sidecar *s = (bsn_sidecar *)(b + so);
    s->version = BSN_SIDECAR_VERSION; s->size = sizeof *s; s->stage = stage; s->set = stage == BSN_STAGE_FRAGMENT;
    snprintf(s->entry, sizeof s->entry, "main0");
    if (nsamp) { s->n_samplers = nsamp; s->samplers_offset = sizeof *s; }
    *len = so + sz;
    return b;
}

static int accept_current(const void *p, size_t n) { return nvmtl_nircache_accept(p, n, "current-build"); }
static void shared_nir_cache(void)
{
    char tmp[] = "/tmp/nvmtl-711.XXXXXX"; assert(mkdtemp(tmp));
    char own[PATH_MAX], shared[PATH_MAX], name[256], user[PATH_MAX], stored[PATH_MAX], old[PATH_MAX], spv[PATH_MAX];
    snprintf(own, sizeof own, "%s/own", tmp); snprintf(shared, sizeof shared, "%s/shared", tmp);
    assert(!mkdir(own, 0755) && !mkdir(shared, 0755));
    uint8_t key[32] = { 7 }; assert(!nvmtl_nircache_name(key, "fragment", "current-tag", name, sizeof name));
    snprintf(user, sizeof user, "%s/%s", own, name); snprintf(stored, sizeof stored, "%s/%s", shared, name);
    assert(!nvmtl_nircache_name(key, "fragment", "old-tag", name, sizeof name));
    snprintf(old, sizeof old, "%s/%s", shared, name); snprintf(spv, sizeof spv, "%s/keep.old-tag.c3.spv", shared);
    size_t n, stale_n, got = 0; void *bytes = NULL;
    uint8_t *current = container(BSN_STAGE_FRAGMENT, "current-build", 0, &n);
    uint8_t *stale = container(BSN_STAGE_FRAGMENT, "old-build", 0, &stale_n);
    assert(!nvmtl_cache_io_lookup(user, shared, accept_current, &bytes, &got) && !bytes);
    assert(!nvmtl_cache_io_write_now(old, current, n));
    assert(!nvmtl_cache_io_lookup(user, shared, accept_current, &bytes, &got)); // tag invalidation is in the name
    assert(!nvmtl_cache_io_write_now(stored, stale, stale_n));
    assert(!nvmtl_cache_io_lookup(user, shared, accept_current, &bytes, &got)); // build id also checked in the bytes
    assert(!nvmtl_cache_io_write_now(stored, current, n)); // live publication, no process restart
    assert(nvmtl_cache_io_lookup(user, shared, accept_current, &bytes, &got) == 2 && got == n);
    assert(!memcmp(bytes, current, n)); free(bytes); assert(access(user, F_OK)); // shared reads never populate own
    assert(!nvmtl_cache_io_write_now(user, stale, stale_n));
    assert(nvmtl_cache_io_lookup(user, shared, accept_current, &bytes, &got) == 2); free(bytes); // stale own cannot mask shared
    assert(!nvmtl_cache_io_write_now(user, current, n));
    assert(nvmtl_cache_io_lookup(user, shared, accept_current, &bytes, &got) == 1); free(bytes);
    assert(!unlink(stored)); // per-process fallback remains usable without the shared store
    assert(nvmtl_cache_io_lookup(user, shared, accept_current, &bytes, &got) == 1); free(bytes);
    const uint32_t spirv[5] = { 0x07230203u, 0, 0, 0, 0 };
    assert(!nvmtl_cache_io_write_now(user, spirv, sizeof spirv));
    assert(!nvmtl_cache_io_lookup(user, shared, accept_current, &bytes, &got));
    assert(!nvmtl_cache_io_write_now(stored, current, n - 1)); // truncated BSN refused
    assert(!nvmtl_cache_io_lookup(user, shared, accept_current, &bytes, &got));
    assert(!nvmtl_cache_io_write_now(stored, current, n));
    assert(nvmtl_cache_io_lookup(stored, NULL, accept_current, &bytes, &got) == 1); free(bytes); // no writable own cache
    assert(!nvmtl_cache_io_write_now(spv, spirv, sizeof spirv));
    assert(nvmtl_store_sweep_layer(shared, "current-tag", NVMTL_NIRCACHE_SUFFIX) == 1);
    assert(access(old, F_OK) && !access(stored, F_OK) && !access(spv, F_OK)); // NIR sweep preserves revert SPIR-V
    assert(!unlink(user) && !unlink(stored) && !unlink(spv));
    assert(!rmdir(own) && !rmdir(shared) && !rmdir(tmp)); free(current); free(stale);
}
typedef struct { uint64_t now; size_t seen[4], count; } fill_test;
static uint64_t fill_clock(void *v) { return ((fill_test *)v)->now; }
static int fill_one(void *v, size_t i) { fill_test *t = v; t->seen[t->count++] = i; t->now += 20; return 1; }
static void nir_fill_planning(void)
{
    assert(strcmp(nvmtl_route_fill_state(NVMTL_ROUTE_NIR), nvmtl_route_fill_state(NVMTL_ROUTE_SPIRV)));
    assert(!strcmp(nvmtl_route_fill_state(NVMTL_ROUTE_SPIRV), "state.json"));
    const char *libraries[] = { "/System/Library/Video.metallib", "/System/Library/PrivateFrameworks/RenderBox.framework/Resources/default.metallib",
        "/System/Library/Frameworks/QuartzCore.framework/Resources/default.metallib", "/System/Library/PrivateFrameworks/CoreDisplay.framework/Resources/default.metallib" };
    nvmtl_fill_entry entries[4] = { { "a", 1 }, { "b", 2 }, { "c", 3 }, { "d", 4 } };
    unsigned char priority[4]; size_t scratch[4];
    for (size_t i = 0; i < 4; ++i) priority[i] = (unsigned char)nvmtl_route_fill_priority(libraries[i]);
    assert(priority[0] == 1 && !priority[1] && !priority[2] && !priority[3]);
    assert(!nvmtl_route_fill_priority("/System/Library/PrivateFrameworks/SkyLight.framework/Resources/default.metallib"));
    nvmtl_fill_stamp stamp = { .plugin_uuid = "plugin", .translator_tag = "nir-tag", .os_build = "os", .recipe_version = 1 };
    nvmtl_fill_plan plan;
    assert(!nvmtl_fill_plan_make(&stamp, NULL, NULL, entries, 4, NULL, 0, &plan) && plan.reset_done && plan.n_replay == 4);
    nvmtl_route_fill_prioritize(plan.replay, plan.n_replay, priority, scratch);
    assert(plan.replay[0] == 1 && plan.replay[1] == 2 && plan.replay[2] == 3 && plan.replay[3] == 0);
    unsigned char doneNow[4] = { 0 }; nvmtl_fill_result result; fill_test t = { 0 };
    nvmtl_fill_run(&plan, 21, fill_clock, fill_one, &t, doneNow, &result);
    assert(!result.complete && result.replayed == 2 && doneNow[1] && doneNow[2] && !doneNow[0] && !doneNow[3]);
    nvmtl_fill_plan_free(&plan);
    char done[2][65] = { "b", "c" };
    assert(!nvmtl_fill_plan_make(&stamp, &stamp, "nir-tag", entries, 4, done, 2, &plan) && !plan.reset_done && plan.n_replay == 2);
    nvmtl_route_fill_prioritize(plan.replay, plan.n_replay, priority, scratch);
    assert(plan.replay[0] == 3 && plan.replay[1] == 0); // continuation filters done without losing compositor priority
    memset(&t, 0, sizeof t);
    nvmtl_fill_run(&plan, 100, fill_clock, fill_one, &t, doneNow, &result);
    assert(result.complete && result.replayed == 2); nvmtl_fill_plan_free(&plan);
    nvmtl_fill_stamp changed = stamp; snprintf(changed.translator_tag, sizeof changed.translator_tag, "new-nir-tag");
    assert(!nvmtl_fill_plan_make(&changed, &stamp, "nir-tag", entries, 4, done, 2, &plan) && plan.reset_done && plan.n_replay == 4 && plan.sweep_tags);
    nvmtl_fill_plan_free(&plan);
}

int main(void)
{
    shared_nir_cache();
    nir_fill_planning();
    // #691: the shared production gate covers both shader ingress routes, all
    // four Source1 factors, disabled blending, unsupported devices and MRT.
    for (unsigned factor = 0; factor < 20; factor++)
        assert(nvmtl_is_src1_factor(factor) == (factor >= 15 && factor <= 18));
    assert(nvmtl_dual_source_check(1, 1, 1, 1) == NVMTL_DUAL_OK);
    assert(nvmtl_dual_source_check(1, 1, 1, 0) == NVMTL_DUAL_OK);
    assert(nvmtl_dual_source_check(0, 0, 1, 0) == NVMTL_DUAL_OK);
    assert(nvmtl_dual_source_check(0, 1, 1, 0) == NVMTL_DUAL_UNSUPPORTED);
    assert(nvmtl_dual_source_check(0, 1, 1, 1) == NVMTL_DUAL_UNSUPPORTED);
    assert(nvmtl_dual_source_check(0, 0, 1, 1) == NVMTL_DUAL_UNSUPPORTED);
    assert(nvmtl_dual_source_check(1, 0, 1, 1) == NVMTL_DUAL_OUTPUT);
    assert(nvmtl_dual_source_check(1, 1, 2, 1) == NVMTL_DUAL_ATTACHMENT);
    assert(nvmtl_dual_source_check(1, 1, 2, 2) == NVMTL_DUAL_ATTACHMENT);
    assert(nvmtl_dual_source_check(1, 1, 2, 3) == NVMTL_DUAL_ATTACHMENT);
    // ---- the setting: absent, each value, invalid, token boundaries, the override
    expect(NULL, NULL, 0, NVMTL_ROUTE_SPIRV, 0);
    expect("", NULL, 0, NVMTL_ROUTE_SPIRV, 0);
    expect("keepsyms=1 bigsurf-metal-opt=0x1f", NULL, 0, NVMTL_ROUTE_SPIRV, 0);
    expect("bigsurf_shader_compiler=spirv", NULL, 0, NVMTL_ROUTE_SPIRV, 0);
    expect("bigsurf_shader_compiler=nir", NULL, 0, NVMTL_ROUTE_NIR, 0);
    expect("bigsurf_shader_compiler=nir-fallback", NULL, 0, NVMTL_ROUTE_NIR_FALLBACK, 0);
    expect("keepsyms=1 bigsurf_shader_compiler=nir-fallback debug=0x100", NULL, 0, NVMTL_ROUTE_NIR_FALLBACK, 0);
    expect("a=1\tbigsurf_shader_compiler=nir\tb=2", NULL, 0, NVMTL_ROUTE_NIR, 0);
    expect("bigsurf_shader_compiler=nir\n", NULL, 0, NVMTL_ROUTE_NIR, 0);
    const char *bad[] = { "bigsurf_shader_compiler=", "bigsurf_shader_compiler=NIR", "bigsurf_shader_compiler=nirx",
                          "bigsurf_shader_compiler=nir-fallbackx", "bigsurf_shader_compiler=nir_fallback",
                          "bigsurf_shader_compiler=fallback", "bigsurf_shader_compiler=spirv2", "bigsurf_shader_compiler= nir",
                          "bigsurf_shader_compiler=nir,spirv" };
    for (unsigned i = 0; i < sizeof bad / sizeof bad[0]; i++) expect(bad[i], NULL, 0, NVMTL_ROUTE_SPIRV, 1);
    // Not whole tokens: another key that ends in the name, or the hyphenated spelling, is absent.
    expect("xbigsurf_shader_compiler=nir", NULL, 0, NVMTL_ROUTE_SPIRV, 0);
    expect("my-bigsurf_shader_compiler=nir", NULL, 0, NVMTL_ROUTE_SPIRV, 0);
    expect("bigsurf-shader-compiler=nir", NULL, 0, NVMTL_ROUTE_SPIRV, 0);
    // The first whole token counts.
    expect("bigsurf_shader_compiler=nir bigsurf_shader_compiler=spirv", NULL, 0, NVMTL_ROUTE_NIR, 0);
    // NVMTL_SHADER_COMPILER wins in a test process, in both directions, and an invalid one is spirv.
    expect("bigsurf_shader_compiler=nir", "spirv", 0, NVMTL_ROUTE_SPIRV, 0);
    expect(NULL, "nir-fallback", 0, NVMTL_ROUTE_NIR_FALLBACK, 0);
    expect("bigsurf_shader_compiler=nir", "bogus", 0, NVMTL_ROUTE_SPIRV, 1);
    expect(NULL, "", 0, NVMTL_ROUTE_SPIRV, 1);
    { const nvmtl_route_cfg c = nvmtl_route_decide(NULL, "nir", 0); assert(c.from_env && !c.env_ignored); }
    // WindowServer ignores it: the boot's route stands.
    expect(NULL, "nir", 1, NVMTL_ROUTE_SPIRV, 0);
    expect("bigsurf_shader_compiler=nir-fallback", "spirv", 1, NVMTL_ROUTE_NIR_FALLBACK, 0);
    expect("bigsurf_shader_compiler=nir", "bogus", 1, NVMTL_ROUTE_NIR, 0);
    { const nvmtl_route_cfg c = nvmtl_route_decide(NULL, "nir", 1); assert(!c.from_env && c.env_ignored); }

    // ---- blob kinds
    const uint32_t spv[5] = { 0x07230203u, 0x00010000u, 0, 1, 0 };
    size_t cn = 0; uint8_t *vc = container(BSN_STAGE_VERTEX, "abc+def", 0, &cn);
    assert(nvmtl_blob_kind(spv, sizeof spv) == NVMTL_BLOB_SPIRV);
    assert(nvmtl_blob_kind(vc, cn) == NVMTL_BLOB_CONTAINER);
    assert(nvmtl_blob_kind("\xde\xc0\x17\x0b", 4) == NVMTL_BLOB_OTHER);
    assert(nvmtl_blob_kind(NULL, 0) == NVMTL_BLOB_NONE && nvmtl_blob_kind(spv, 3) == NVMTL_BLOB_NONE);

    // ---- one pipeline's route. spirv never looks at kinds; nir needs every non-stub stage a container; nir-fallback
    // builds anything else whole from SPIR-V. Exhaustive over two stages, four kinds, stub or not.
    for (int a = 0; a < 4; a++) for (int b = 0; b < 4; b++) for (unsigned stub = 0; stub < 2; stub++) {
        const int k[2] = { a, b };
        const int all = a == NVMTL_BLOB_CONTAINER && (stub || b == NVMTL_BLOB_CONTAINER);
        assert(nvmtl_route_pipeline(NVMTL_ROUTE_SPIRV, k, 2, stub ? 2u : 0u) == NVMTL_PIPE_SPIRV);
        assert(nvmtl_route_pipeline(NVMTL_ROUTE_NIR, k, 2, stub ? 2u : 0u) == (all ? NVMTL_PIPE_NIR : NVMTL_PIPE_REFUSE));
        assert(nvmtl_route_pipeline(NVMTL_ROUTE_NIR_FALLBACK, k, 2, stub ? 2u : 0u) == (all ? NVMTL_PIPE_NIR : NVMTL_PIPE_FALLBACK));
    }
    { const int k = NVMTL_BLOB_SPIRV; assert(nvmtl_route_pipeline(NVMTL_ROUTE_NIR, &k, 1, 0) == NVMTL_PIPE_REFUSE); }
    // #619: with stages on the override list. A pipeline whose every non-container, non-stub stage is overridden is an
    // override pipeline (built whole from SPIR-V) under both nir routes; any other SPIR-V stage keeps the rule above,
    // and spirv ignores the list. Exhaustive over two stages, four kinds, stub or not, and every override mask.
    for (int a = 0; a < 4; a++) for (int b = 0; b < 4; b++) for (unsigned stub = 0; stub < 2; stub++) for (unsigned ov = 0; ov < 4; ov++) {
        const int k[2] = { a, b }; const unsigned sm = stub ? 2u : 0u;
        const int other0 = a != NVMTL_BLOB_CONTAINER, other1 = !stub && b != NVMTL_BLOB_CONTAINER;
        const int all = !other0 && !other1;
        const int byOv = (other0 || other1) && (!other0 || (ov & 1u)) && (!other1 || (ov & 2u));
        assert(nvmtl_route_pipeline_ov(NVMTL_ROUTE_SPIRV, k, 2, sm, ov) == NVMTL_PIPE_SPIRV);
        assert(nvmtl_route_pipeline_ov(NVMTL_ROUTE_NIR, k, 2, sm, ov) == (all ? NVMTL_PIPE_NIR : byOv ? NVMTL_PIPE_OVERRIDE : NVMTL_PIPE_REFUSE));
        assert(nvmtl_route_pipeline_ov(NVMTL_ROUTE_NIR_FALLBACK, k, 2, sm, ov) == (all ? NVMTL_PIPE_NIR : byOv ? NVMTL_PIPE_OVERRIDE : NVMTL_PIPE_FALLBACK));
    }
    { const int k = NVMTL_BLOB_SPIRV;   // an overridden kernel
      assert(nvmtl_route_pipeline_ov(NVMTL_ROUTE_NIR, &k, 1, 0, 1) == NVMTL_PIPE_OVERRIDE);
      assert(nvmtl_route_pipeline_ov(NVMTL_ROUTE_NIR_FALLBACK, &k, 1, 0, 1) == NVMTL_PIPE_OVERRIDE); }
    // A listed function moves only under a nir route; twins of container stages are made under nir only for an
    // override pipeline.
    assert(!nvmtl_route_fn_override(NVMTL_ROUTE_SPIRV, 0) && !nvmtl_route_fn_override(NVMTL_ROUTE_NIR, -1) && !nvmtl_route_fn_override(NVMTL_ROUTE_NIR, -2));
    assert(nvmtl_route_fn_override(NVMTL_ROUTE_NIR, 0) && nvmtl_route_fn_override(NVMTL_ROUTE_NIR_FALLBACK, 3));
    assert(nvmtl_route_twin_allowed(NVMTL_ROUTE_NIR_FALLBACK, 0) && !nvmtl_route_twin_allowed(NVMTL_ROUTE_NIR, 0));
    assert(nvmtl_route_twin_allowed(NVMTL_ROUTE_NIR, 1) && !nvmtl_route_twin_allowed(NVMTL_ROUTE_SPIRV, 1));
    // An ICD refusal: only nir-fallback rebuilds from SPIR-V.
    assert(!nvmtl_route_retry_spirv(NVMTL_ROUTE_NIR) && nvmtl_route_retry_spirv(NVMTL_ROUTE_NIR_FALLBACK));
    // ---- cache isolation: names, and each layer's acceptor refuses the other's bytes
    uint8_t key[32]; for (int i = 0; i < 32; i++) key[i] = (uint8_t)i;
    char name[256];
    assert(!nvmtl_nircache_name(key, "fragment", "sha256-ab", name, sizeof name));
    assert(!strcmp(name, "000102030405060708090a0b0c0d0e0f101112131415161718191a1b1c1d1e1f.fragment.sha256-ab.n1.bsn"));
    assert(!strstr(name, ".spv") && !strstr(name, ".c3."));
    assert(nvmtl_nircache_name(key, "fragment", "sha256-ab", name, 40) == -1);
    assert(nvmtl_store_accept_container(vc, cn) && !nvmtl_store_accept_container(spv, sizeof spv));
    assert(!nvmtl_store_accept_spirv(vc, cn) && nvmtl_store_accept_spirv(spv, sizeof spv));
    { uint8_t *t = malloc(cn); memcpy(t, vc, cn); ((bsn_container_header *)t)->sidecar_size = cn;   // past the end
      assert(!nvmtl_store_accept_container(t, cn)); free(t); }

    // ---- sidecar facts: build id, stage, declared (rule R8), samplers (rule R6)
    nvmtl_bsn_facts f;
    assert(nvmtl_bsn_facts_of(vc, cn, "abc+def", BSN_STAGE_VERTEX, &f) == BSN_OK && !strcmp(f.entry, "main0"));
    assert(nvmtl_bsn_facts_of(vc, cn, "abc+xyz", BSN_STAGE_VERTEX, &f) == BSN_E_BUILD_ID);
    assert(nvmtl_bsn_facts_of(vc, cn, NULL, BSN_STAGE_FRAGMENT, &f) == BSN_E_CONTAINER);
    size_t fnl = 0; uint8_t *fc = container(BSN_STAGE_FRAGMENT, "abc+def", 2, &fnl);
    bsn_sidecar *fs = (bsn_sidecar *)(fc + ((bsn_container_header *)fc)->sidecar_offset);
    fs->declared[1][0] = 1ull << 32; fs->declared[0][1] = 5; fs->slot_mask[0] = 1ull << 32; fs->stex_hi = 3;
    fs->flags = BSN_SC_INDEX1; fs->caps = BSN_CAP_FLOAT16;
    ((bsn_sampler *)((char *)fs + fs->samplers_offset))[1].slot = 4;
    assert(nvmtl_bsn_facts_of(fc, fnl, "abc+def", BSN_STAGE_FRAGMENT, &f) == BSN_OK);
    assert(f.declared[0][0] == 1ull << 32 && f.declared[1][1] == 5 && f.slot_mask[0] == 1ull << 32 && f.stex_hi == 3 && f.index1 && !f.heap);
    uint32_t ns = 0; const bsn_sampler *smp = nvmtl_bsn_samplers(fc, fnl, &ns);
    assert(ns == 2 && smp[1].slot == 4);
    fs->n_samplers = 3; assert(!nvmtl_bsn_samplers(fc, fnl, &ns) && ns == 0);   // past the sidecar
    assert(!nvmtl_bsn_samplers(vc, cn, &ns) && !nvmtl_bsn_samplers(spv, sizeof spv, &ns));
    // Rule R4: the first capability the device lacks.
    const nvmtl_bsn_device all = { 1, 1, 1, 1, 1, 1, 1 }, nohalf = { 0, 1, 1, 1, 1, 1, 0 };
    assert(!nvmtl_bsn_caps_missing(BSN_CAP_FLOAT16 | BSN_CAP_INT64_ATOMICS, &all));
    assert(nvmtl_bsn_caps_missing(BSN_CAP_FLOAT16, &nohalf) == BSN_CAP_FLOAT16);
    assert(nvmtl_bsn_caps_missing(BSN_CAP_STORAGE16 | BSN_CAP_INT64_ATOMICS, &nohalf) == BSN_CAP_INT64_ATOMICS);
    assert(!nvmtl_bsn_caps_missing(0, &nohalf));

    // ---- options: render stages SAFE (R5); kernels one local size, 32 lengths, SAFE on request (R7)
    bsn_options o; const uint32_t l8[3] = { 8, 4, 1 }, lens[32] = { 16, 0, 64 };
    nvmtl_bsn_options_for(BSN_STAGE_FRAGMENT, NULL, NULL, 0, 0, &o);
    assert(o.size == sizeof o && o.flags == BSN_OPT_SAFE_ALIGN && !o.local_size[0] && !o.n_threadgroup_lengths);
    nvmtl_bsn_options_for(BSN_STAGE_KERNEL, l8, lens, 32, 0, &o);
    assert(!o.flags && o.local_size[0] == 8 && o.local_size[1] == 4 && o.local_size[2] == 1 && o.n_threadgroup_lengths == 32 && o.threadgroup_lengths[2] == 64);
    nvmtl_bsn_options_for(BSN_STAGE_KERNEL, NULL, NULL, 40, 1, &o);
    assert(o.flags == BSN_OPT_SAFE_ALIGN && o.local_size[2] == 1 && o.n_threadgroup_lengths == 32 && !o.threadgroup_lengths[31]);
    assert(nvmtl_bsn_stage_of("vertex") == BSN_STAGE_VERTEX && nvmtl_bsn_stage_of("kernel") == BSN_STAGE_KERNEL &&
           nvmtl_bsn_stage_of("mesh") < 0 && nvmtl_bsn_stage_of("visible") < 0 && nvmtl_bsn_stage_of(NULL) < 0);
    free(vc); free(fc);
    // ---- #105 N4: a pixel-coordinate sampler state (BigSurfMTLSamplerState _pixelState names) into bsn_options
    {
        bsn_options o; nvmtl_bsn_options_for(BSN_STAGE_FRAGMENT, NULL, NULL, 0, 0, &o);
        const char *edge[3] = { "ClampToEdge", "ClampToZero", "Repeat" };
        assert(!nvmtl_bsn_pixel_sampler(&o, 2, "Linear", "Linear", "None", edge, "OpaqueWhite", "None", 1, 0, 3.4e38f));
        const bsn_sampler *p = &o.pixel_samplers[2];
        assert(o.pixel_sampler_mask == 4u && p->slot == 2 && p->pixel_coords && p->min_linear && p->mag_linear && !p->mip_filter);
        assert(p->address[0] == 1 && p->address[1] == 0 && p->address[2] == 2 && p->compare == 8 && p->anisotropy == 1);
        assert(p->border == 0);   // no axis clamps to the border: the colour is not part of the state
        const char *border[3] = { "ClampToBorder", "MirrorClampToEdge", "MirroredRepeat" };
        assert(!nvmtl_bsn_pixel_sampler(&o, 15, "Nearest", "Nearest", "Nearest", border, "OpaqueWhite", "Less", 4, 0, 1));
        p = &o.pixel_samplers[15];
        assert(o.pixel_sampler_mask == (4u | 0x8000u) && p->address[0] == 0 && p->address[1] == 4 && p->address[2] == 3);
        assert(p->border == 2 && p->compare == 1 && p->anisotropy == 4 && p->mip_filter == 1 && !p->min_linear);
        const char *bad[3] = { "ClampToEdge", "Wrap", "ClampToEdge" };
        assert(nvmtl_bsn_pixel_sampler(&o, 3, "Linear", "Linear", "None", bad, "TransparentBlack", "None", 1, 0, 1) == -1);
        assert(nvmtl_bsn_pixel_sampler(&o, 16, "Linear", "Linear", "None", edge, "TransparentBlack", "None", 1, 0, 1) == -1);
        assert(nvmtl_bsn_pixel_sampler(&o, 3, "Cubic", "Linear", "None", edge, "TransparentBlack", "None", 1, 0, 1) == -1);
        assert(o.pixel_sampler_mask == (4u | 0x8000u));
    }
    puts("ShaderRouteTests: ok");
    return 0;
}
