// #105 N6.5 route counters (nvmtl_route_stats.h): nothing under spirv, the writer's once-a-second clock with a trailing
// write, the first N distinct fallback reasons, the file name, the atomic replace, and bigsurf-shaderfill's spool
// intake leaving the file alone.
// Build: xcrun clang -fsanitize=address,undefined -Wall -Wextra -Werror tests/RouteStatsTests.c -o RouteStatsTests && ./RouteStatsTests
#include <assert.h>
#include <stdlib.h>
#include <sys/stat.h>
#include <time.h>
#include "../plugin/nvmtl_route_stats.h"
#include "../plugin/nvmtl_shader_route.h"
#include "../plugin/nvmtl_recipe.h"

static char *slurp(const char *path)
{
    FILE *f = fopen(path, "r"); if (!f) return NULL;
    char *b = calloc(1, 65536); fread(b, 1, 65535, f); fclose(f); return b;
}
static int entries(const char *dir)
{
    DIR *d = opendir(dir); int n = 0;
    for (struct dirent *e; (e = readdir(d)); ) n += strcmp(e->d_name, ".") && strcmp(e->d_name, "..");
    closedir(d); return n;
}
static int may_yes(const char *dir) { (void)dir; return 1; }
static int may_no(const char *dir) { (void)dir; return 0; }

int main(void)
{
    // Only the nir routes count and write.
    assert(!nvmtl_route_stats_enabled(NVMTL_ROUTE_SPIRV));
    assert(nvmtl_route_stats_enabled(NVMTL_ROUTE_NIR) && nvmtl_route_stats_enabled(NVMTL_ROUTE_NIR_FALLBACK));
    assert(nvmtl_route_decide("a=1 bigsurf_shader_compiler=nir-fallback", NULL, 1).route == NVMTL_ROUTE_NIR_FALLBACK);
    assert(!nvmtl_route_stats_enabled(nvmtl_route_decide("a=1", NULL, 1).route));

    // #691: successful pipelines that consume source1 count beyond the recent/log
    // caps. A declared secondary output with no enabled SRC1 blend has mask zero.
    nvmtl_route_stats source1 = {0};
    assert(!nvmtl_route_stats_source1_built(&source1, 0) && source1.render_source1 == 0);
    assert(nvmtl_route_stats_source1_built(&source1, 1) && source1.render_source1 == 1);
    unsigned firsts = 1;
    for (unsigned i = 1; i < 1000; i++) firsts += nvmtl_route_stats_source1_built(&source1, 1);
    assert(firsts == 1 && source1.render_source1 == 1000);
    assert(!nvmtl_route_stats_source1_built(&source1, 0) && source1.render_source1 == 1000);
    assert(!source1.render_nir && !source1.render_spirv && !source1.compute_nir && !source1.compute_spirv);

    // Clock: the first change writes at once; changes within the period make one write at last + period; a change
    // while a write is scheduled schedules nothing; after the period a change writes at once again.
    const uint64_t P = NVMTL_ROUTE_STATS_PERIOD_NS, T = 5000000000ull;
    nvmtl_route_stats_clock c = { 0 };
    assert(nvmtl_route_stats_mark(&c, T, P) == 0);
    assert(nvmtl_route_stats_mark(&c, T + 10, P) == -1);
    nvmtl_route_stats_fired(&c, T + 20);
    assert(nvmtl_route_stats_mark(&c, T + 100000000ull, P) == (int64_t)(P + 20 - 100000000ull));
    assert(nvmtl_route_stats_mark(&c, T + 200000000ull, P) == -1);
    assert(nvmtl_route_stats_mark(&c, T + 900000000ull, P) == -1);
    nvmtl_route_stats_fired(&c, T + 20 + P);
    assert(nvmtl_route_stats_mark(&c, T + 20 + 2 * P, P) == 0);
    nvmtl_route_stats_fired(&c, T + 20 + 2 * P);
    // At most one write per period over a burst: 1000 changes 1 ms apart give 2 writes in the first second.
    nvmtl_route_stats_clock b = { 0 }; int writes = 0; int64_t due = -1; uint64_t at = 0;
    for (uint64_t t = 0; t < 1000000000ull; t += 1000000ull) {
        if (due >= 0 && t >= at) { nvmtl_route_stats_fired(&b, t); writes++; due = -1; }
        const int64_t d = nvmtl_route_stats_mark(&b, t, P);
        if (d >= 0) { due = d; at = t + (uint64_t)d; }
    }
    assert(writes == 1 && due >= 0 && at == P + 1000000ull);   // the trailing write, one period after the first, is pending

    // Reasons: distinct by reason, first name kept, counted; beyond N new reasons only count as other.
    nvmtl_route_stats *s = calloc(1, sizeof *s);
    nvmtl_route_stats_reason(s, "v / f (fragment f)", "bsn_compile 3: no\tway\n");
    nvmtl_route_stats_reason(s, "v / g (fragment g)", "bsn_compile 3: no\tway\n");
    assert(s->n_reasons == 1 && s->reasons[0].count == 2 && !strcmp(s->reasons[0].what, "v / f (fragment f)"));
    assert(!strchr(s->reasons[0].why, '\t') && !strchr(s->reasons[0].why, '\n'));
    for (int i = 0; i < NVMTL_ROUTE_STATS_REASONS + 3; i++) { char w[32]; snprintf(w, sizeof w, "reason %d", i); nvmtl_route_stats_reason(s, "k", w); }
    assert(s->n_reasons == NVMTL_ROUTE_STATS_REASONS && s->reasons_other == 4);
    nvmtl_route_stats_compile(s, "a", 3000000); nvmtl_route_stats_compile(s, "fixed_frag_lph_cph", 9500000000ull); nvmtl_route_stats_compile(s, "b", 1000);
    assert(s->compile_ns_total == 9503001000ull && !strcmp(s->compile_max_fn, "fixed_frag_lph_cph"));
    s->render_nir = 140; s->fallbacks = 2; s->seq = 7;
    // #711: every hit counts once in the total and once in the layer that answered it; the three sum to the total.
    nvmtl_route_stats_hit(s, NVMTL_NIR_CACHE_HIT_MEMO);
    nvmtl_route_stats_hit(s, NVMTL_NIR_CACHE_HIT_OWN);
    nvmtl_route_stats_hit(s, NVMTL_NIR_CACHE_HIT_OWN);
    nvmtl_route_stats_hit(s, NVMTL_NIR_CACHE_HIT_SHARED);
    assert(s->nc_hit == 4 && s->nc_hit_memo == 1 && s->nc_hit_own == 2 && s->nc_hit_shared == 1);
    assert(s->nc_hit_memo + s->nc_hit_own + s->nc_hit_shared == s->nc_hit);

    char text[NVMTL_ROUTE_STATS_TEXT];
    const int n = nvmtl_route_stats_format(s, "route=nir-fallback", "FFDE24DB-0378-3EE9-AC11-839217ECE111", "WindowServer", 224,
                                           "/var/folders/zz/x/C/WindowServer/nvmtl/nircache", 1763000000, text, sizeof text);
    assert(n > 0 && (size_t)n == strlen(text));
    const char *head = "nvmtl-route-stats 1\nroute=nir-fallback\nplugin=FFDE24DB-0378-3EE9-AC11-839217ECE111\nprogram=WindowServer\npid=224\n";
    assert(!strncmp(text, head, strlen(head)) && strstr(text, "\nnircache=/var/folders/zz/x/C/WindowServer/nvmtl/nircache\n"));
    assert(strstr(text, "\npipelines.render.nir=140\n") && strstr(text, "\nfallbacks=2\n") && strstr(text, "\ncompile.ms.max=9500.0\n"));
    assert(strstr(text, "\ncompile.ms.total=9503.0\n") && strstr(text, "\nfallback.other=4\n"));
    assert(strstr(text, "\nnircache.hit=4\n") && strstr(text, "\nnircache.hit.memo=1\nnircache.hit.own=2\nnircache.hit.shared=1\n"));
    assert(strstr(text, "\nfallback=2\tv / f (fragment f)\tbsn_compile 3: no way \n"));
    char small[64]; assert(nvmtl_route_stats_format(s, "route=nir", "u", "p", 1, NULL, 0, small, sizeof small) == -1);

    // #105 N4: functions, pipelines and lost devices. No line before the first one is noted.
    assert(strstr(text, "\nfunctions.recent=0\n") && strstr(text, "\npipelines.recent=0\n") && !strstr(text, "fn=") && !strstr(text, "device.lost"));
    uint8_t lib[32], bc[32]; for (int i = 0; i < 32; i++) { lib[i] = (uint8_t)(0xa0 + i); bc[i] = (uint8_t)i; }
    nvmtl_route_stats_fn(s, "fragment", "fixed_frag\tlph", lib, bc, 1);
    nvmtl_route_stats_fn(s, "vertex", "fixed_vert", NULL, bc, 0);
    nvmtl_route_stats_fn(s, "fragment", "fixed_frag\tlph", lib, bc, 1);   // seen again: moves to the end, not twice
    nvmtl_route_stats_pl(s, 0, "fixed_vert", "fixed_frag", 1, 1);
    nvmtl_route_stats_pl(s, 1, "ignored", "blur_kernel", 0, 0);
    nvmtl_route_stats_pl(s, 0, "v", NULL, 1, 0);
    nvmtl_route_stats_lost(s, 1763000123.25, "vk: fence wait -> -4 after 2000 ms\n");
    char *big = malloc(NVMTL_ROUTE_STATS_TEXT);
    int m = nvmtl_route_stats_format(s, "route=nir", "u", "WindowServer", 224, NULL, 1763000124, big, NVMTL_ROUTE_STATS_TEXT);
    assert(m > 0 && (size_t)m == strlen(big));
    const char *fns = "\nfunctions.recent=2\nfunctions.recent.dropped=0\n"
                      "fn=vertex\tfixed_vert\t-\t000102030405\tspirv\n"
                      "fn=fragment\tfixed_frag lph\ta0a1a2a3a4a5\t000102030405\tnir\n";
    const char *pls = "\npipelines.recent=3\npipelines.recent.dropped=0\n"
                      "pl=render\tfixed_vert\tfixed_frag\tnir\tyes\n"
                      "pl=compute\t-\tblur_kernel\tspirv\tno\n"
                      "pl=render\tv\t-\tnir\tno\n";
    assert(strstr(big, fns) && strstr(big, pls));
    assert(strstr(big, "\ndevice.lost.other=0\ndevice.lost=1763000123.250\tvk: fence wait -> -4 after 2000 ms \n"));
    // Bounded: the most recent 64 distinct, oldest dropped; the file still fits its buffer with every field full.
    char e[200];
    for (int i = 0; i < NVMTL_ROUTE_STATS_RECENT + 10; i++) {
        snprintf(e, sizeof e, "f%03d_%0150d", i, 0); nvmtl_route_stats_fn(s, "fragment", e, lib, bc, 1);
        nvmtl_route_stats_pl(s, 0, e, e, 1, i & 1);
    }
    for (int i = 0; i < NVMTL_ROUTE_STATS_LOST + 2; i++) nvmtl_route_stats_lost(s, i, "vk: queue submit -> -4");
    assert(s->fns.n == NVMTL_ROUTE_STATS_RECENT && s->fns.dropped == 12 && s->pls.dropped == 13 && s->lost_other == 3);
    snprintf(e, sizeof e, "f%03d_%0150d", NVMTL_ROUTE_STATS_RECENT + 9, 0);
    assert(strstr(s->fns.line[NVMTL_ROUTE_STATS_RECENT - 1], e) && !strstr(s->fns.line[0], "f009_"));
    m = nvmtl_route_stats_format(s, "route=nir", "u", "WindowServer", 224, NULL, 1763000124, big, NVMTL_ROUTE_STATS_TEXT);
    assert(m > 0 && strstr(big, "\nfunctions.recent=64\nfunctions.recent.dropped=12\n") && strstr(big, "\ndevice.lost.other=3\n"));

    // #619: override uses, distinct by stage, entry and AIR, each counted; past N distinct only the total and other.
    assert(!strstr(big, "\noverride="));
    uint8_t a1[32] = { 0xab, 0xcd, 0xef, 1, 2, 3, 4 }, a2[32] = { 0xab, 0xcd, 0xef, 1, 2, 9 };
    nvmtl_route_stats_override(s, "fragment", "blur", a1, 3);
    nvmtl_route_stats_override(s, "fragment", "blur", a1, 3);
    nvmtl_route_stats_override(s, "fragment", "blur", a2, 3);
    nvmtl_route_stats_override(s, "vertex", "blur", NULL, 4);
    assert(s->overrides == 4 && s->n_overrides == 3 && s->ov[0].count == 2 && s->fallbacks == 2);   // not fallbacks
    for (int i = 0; i < NVMTL_ROUTE_STATS_REASONS; i++) { snprintf(e, sizeof e, "k%d", i); nvmtl_route_stats_override(s, "kernel", e, NULL, 9); }
    assert(s->overrides == 4 + NVMTL_ROUTE_STATS_REASONS && s->n_overrides == NVMTL_ROUTE_STATS_REASONS && s->overrides_other == 3);
    s->pipelines_override = 5;
    m = nvmtl_route_stats_format(s, "route=nir", "u", "WindowServer", 224, NULL, 1763000124, big, NVMTL_ROUTE_STATS_TEXT);
    assert(m > 0 && strstr(big, "\noverrides=20\npipelines.override=5\noverride.functions=16\noverride.other=3\n"));
    assert(strstr(big, "\noverride=2\tfragment\tblur\tabcdef010203\tline 3\n") && strstr(big, "\noverride=1\tvertex\tblur\t-\tline 4\n"));
    free(big);

    // Names.
    char name[160];
    assert(!nvmtl_route_stats_name("WindowServer", 88, name, sizeof name) && !strcmp(name, ".nvmtl-route.WindowServer.88"));
    assert(!nvmtl_route_stats_name("a b/../c", 0, name, sizeof name) && !strcmp(name, ".nvmtl-route.a_b_.._c.0"));
    assert(!nvmtl_route_stats_name(NULL, 501, name, sizeof name) && !strcmp(name, ".nvmtl-route.unknown.501"));

    // Atomic replace: the second write replaces the file (new inode, by rename), no temp file is left, mode 0644.
    char root[] = "/tmp/route-stats-XXXXXX"; assert(mkdtemp(root));
    char spool[256], recipes[256], file[512]; snprintf(spool, sizeof spool, "%s/spool", root); snprintf(recipes, sizeof recipes, "%s/recipes", root);
    assert(!mkdir(spool, 01733) && !chmod(spool, 01733) && !mkdir(recipes, 0755));
    nvmtl_route_stats_name("WindowServer", 88, name, sizeof name);
    snprintf(file, sizeof file, "%s/%s", spool, name);
    const mode_t old = umask(077);
    assert(!nvmtl_route_stats_write(spool, name, "first\n", 6));
    struct stat a, z; assert(!stat(file, &a) && (a.st_mode & 0777) == 0644);
    umask(old);
    assert(!nvmtl_route_stats_write(spool, name, text, (size_t)n));
    assert(!stat(file, &z) && a.st_ino != z.st_ino && z.st_size == n);
    char *back = slurp(file); assert(back && !strcmp(back, text)); free(back);
    assert(entries(spool) == 1);
    // A link where the folder should be is refused.
    char link[256]; snprintf(link, sizeof link, "%s/link", root);
    assert(!symlink(spool, link) && nvmtl_route_stats_write(link, name, "x", 1) == -1);
    // A missing folder (no kit installed): an error, nothing created.
    char gone[256]; snprintf(gone, sizeof gone, "%s/none", root);
    assert(nvmtl_route_stats_write(gone, name, "x", 1) == -1 && errno == ENOENT);
    // A sandboxed process's fallback: the folder its nvmtl.log is in, and the file there under the same name.
    char own[256], log[300]; snprintf(log, sizeof log, "%s/nvmtl.log", root);
    assert(!nvmtl_route_stats_own_dir(log, own, sizeof own) && !strcmp(own, root));
    assert(!nvmtl_route_stats_write(own, name, text, (size_t)n));
    char ownFile[600]; snprintf(ownFile, sizeof ownFile, "%s/%s", own, name);
    back = slurp(ownFile); assert(back && !strcmp(back, text)); free(back); unlink(ownFile);
    assert(nvmtl_route_stats_own_dir("nvmtl.log", own, sizeof own) == -1 && nvmtl_route_stats_own_dir("/nvmtl.log", own, sizeof own) == -1);
    assert(nvmtl_route_stats_own_dir(log, own, 4) == -1);
    // #623: the folders in order; a sandbox that refuses the spool leaves only the own folder, so no write is tried
    // there; an own folder that is the spool is not listed twice.
    const char *dirs[2];
    assert(nvmtl_route_stats_dirs(spool, may_yes, log, own, sizeof own, dirs) == 2 && dirs[0] == spool && !strcmp(dirs[1], root));
    assert(nvmtl_route_stats_dirs(spool, may_no, log, own, sizeof own, dirs) == 1 && !strcmp(dirs[0], root));
    char inSpool[300]; snprintf(inSpool, sizeof inSpool, "%s/nvmtl.log", spool);
    assert(nvmtl_route_stats_dirs(spool, may_yes, inSpool, own, sizeof own, dirs) == 1 && dirs[0] == spool);
    assert(nvmtl_route_stats_dirs(spool, may_no, inSpool, own, sizeof own, dirs) == 0);
    assert(nvmtl_route_stats_dirs(spool, may_no, "nvmtl.log", own, sizeof own, dirs) == 0);
    // The real check in an unsandboxed process: the spool is listed first.
    assert(nvmtl_route_stats_dirs(spool, nvmtl_sandbox_may_create, log, own, sizeof own, dirs) == 2 && dirs[0] == spool);

    // bigsurf-shaderfill's intake (old enough to be past the grace period) neither moves nor deletes it.
    nvmtl_spool_counts sc;
    assert(!nvmtl_spool_intake(spool, recipes, time(NULL) + NVMTL_RECIPE_SPOOL_GRACE_S + 3600, &sc));
    assert(sc.moved == 0 && sc.rejected == 0 && sc.waiting == 0 && sc.duplicate == 0);
    assert(!stat(file, &z) && entries(recipes) == 0);

    unlink(file); unlink(link); rmdir(spool); rmdir(recipes); rmdir(root); free(s);
    puts("RouteStatsTests: ok");
    return 0;
}
