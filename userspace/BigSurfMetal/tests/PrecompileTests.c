// Host tests for shader recipes, the shader store lookup and the fill plan (PLAN-precompile stage 2).
// Built and run by tools/tests/test_bigsurfmetal_precompile.py.
#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <time.h>
#include <utime.h>
#include "../plugin/nvmtl_recipe.h"
#include "../plugin/nvmtl_fill_plan.h"
#include "../plugin/nvmtl_shader_store.h"
#include "../plugin/nvmtl_log_open.h"
#include "../plugin/nvmtl_cache_io.h"
#include "../plugin/nvmtl_xlate_tag.h"
#include "../plugin/nvmtl_cache_warm.h"
#include <pthread.h>

static char base[PATH_MAX];
static void path(char *out, const char *rel) { snprintf(out, PATH_MAX, "%s/%s", base, rel); }
static void mkd(const char *rel) { char p[PATH_MAX]; path(p, rel); assert(!mkdir(p, 0755)); }
static void put(const char *rel, const void *b, size_t n) {
    char p[PATH_MAX]; path(p, rel); FILE *f = fopen(p, "wb"); assert(f); assert(fwrite(b, 1, n, f) == n); fclose(f);
}
static int exists(const char *rel) { char p[PATH_MAX]; struct stat st; path(p, rel); return !stat(p, &st); }
static int count(const char *rel) {
    char p[PATH_MAX]; path(p, rel); DIR *d = opendir(p); assert(d); int n = 0;
    for (struct dirent *e; (e = readdir(d)); ) n += e->d_name[0] != '.';
    closedir(d); return n;
}
static void age(const char *rel, long seconds) {
    char p[PATH_MAX]; path(p, rel); struct utimbuf t = { time(NULL) - seconds, time(NULL) - seconds }; assert(!utime(p, &t));
}

static nvmtl_recipe *sample(void) {
    nvmtl_recipe *r = calloc(1, sizeof *r);
    r->kind = NVMTL_RECIPE_FC;
    strcpy(r->library, "/System/Library/Frameworks/QuartzCore.framework/Versions/A/Resources/default.metallib");
    memset(r->library_sha, 0x11, 32); memset(r->bitcode_sha, 0x22, 32);
    strcpy(r->stage, "fragment"); strcpy(r->entry, "fixed_frag_lph_cph");
    r->n_constants = 3;
    r->constants[0] = (nvmtl_recipe_constant){ 7, 53, 1, { 1 } };
    r->constants[1] = (nvmtl_recipe_constant){ 2, 29, 4, { 1, 2, 3, 4 } };
    r->constants[2] = (nvmtl_recipe_constant){ 40, 33, 4, { 9, 0, 0, 0 } };
    assert(!nvmtl_recipe_canonical(r));
    return r;
}
static void id_of(const nvmtl_recipe *r, uint8_t id[32]) { nvmtl_recipe_id(r, id); }
// #722: RenderBox's custom_effect_fragment linked with an IconRendering function under the symbol its references use.
static void add_linked(nvmtl_recipe *r, const char *function, uint8_t bitcode) {
    nvmtl_recipe_linked *l = &r->linked[r->n_linked++];
    strcpy(l->symbol, "custom_fn"); strcpy(l->function, function);
    strcpy(l->library, "/System/Library/PrivateFrameworks/IconRendering.framework/Versions/A/Resources/default.metallib");
    memset(l->library_sha, 0x44, 32); memset(l->bitcode_sha, bitcode, 32);
}

static void test_recipe_id(void) {
    nvmtl_recipe *a = sample(), *b = sample(); uint8_t ia[32], ib[32];
    // Reordered constants give the same id once canonical.
    nvmtl_recipe_constant x = b->constants[0]; b->constants[0] = b->constants[2]; b->constants[2] = x;
    assert(!nvmtl_recipe_canonical(b));
    id_of(a, ia); id_of(b, ib); assert(!memcmp(ia, ib, 32));
    // Library path and digest locate the function; they do not name the inputs.
    strcpy(b->library, "/System/Library/Other/default.metallib"); memset(b->library_sha, 0x33, 32);
    id_of(b, ib); assert(!memcmp(ia, ib, 32));
    // Any changed input changes the id.
    for (int field = 0; field < 8; ++field) {
        nvmtl_recipe *c = sample();
        switch (field) {
        case 0: c->bitcode_sha[31] ^= 1; break;
        case 1: strcpy(c->stage, "vertex"); break;
        case 2: strcpy(c->entry, "fixed_frag_lph_cpX"); break;
        case 3: c->constants[1].index = 3; break;
        case 4: c->constants[1].type = 30; break;
        case 5: c->constants[2].bytes[0] ^= 1; break;
        case 6: c->constants[1].length = 3; break;
        case 7: c->kind = NVMTL_RECIPE_VARIANT; strcpy(c->state, "{\"samplers\":{},\"threadgroup\":{\"0\":256}}"); c->state_len = (uint32_t)strlen(c->state); break;
        }
        uint8_t ic[32]; id_of(c, ic); assert(memcmp(ia, ic, 32)); free(c);
    }
    // #722: linked functions name inputs (one constant set with another callee is another recipe); their library does not.
    nvmtl_recipe *l = sample(), *m = sample(); uint8_t il[32], im[32];
    add_linked(l, "glow_v1", 0x55); id_of(l, il); assert(memcmp(ia, il, 32));
    add_linked(m, "glassHighlight_v1", 0x66); id_of(m, im); assert(memcmp(il, im, 32));
    memset(m->linked[0].bitcode_sha, 0x55, 32); id_of(m, im); assert(memcmp(il, im, 32));   // function name differs
    strcpy(m->linked[0].function, "glow_v1"); id_of(m, im); assert(!memcmp(il, im, 32));
    strcpy(m->linked[0].symbol, "other_fn"); id_of(m, im); assert(memcmp(il, im, 32));
    strcpy(m->linked[0].symbol, "custom_fn"); strcpy(m->linked[0].library, "/System/Library/Other/default.metallib");
    memset(m->linked[0].library_sha, 0x77, 32); id_of(m, im); assert(!memcmp(il, im, 32));
    add_linked(m, "clampToEdges_v1", 0x88); id_of(m, im); assert(memcmp(il, im, 32));
    free(l); free(m);
    // A repeated index is refused.
    b = sample(); b->constants[2].index = 7; assert(nvmtl_recipe_canonical(b));
    free(a); free(b);
}

static void test_recipe_valid(void) {
    nvmtl_recipe *r = sample();
    assert(nvmtl_recipe_valid(r));
    strcpy(r->library, "/Library/GPUBundles/x.metallib"); assert(!nvmtl_recipe_valid(r));
    strcpy(r->library, "/System/Library/../../tmp/x.metallib"); assert(!nvmtl_recipe_valid(r));
    strcpy(r->library, "/System/Library/"); assert(!nvmtl_recipe_valid(r));
    free(r); r = sample();
    memset(r->entry, 'a', sizeof r->entry); assert(!nvmtl_recipe_valid(r));          // no terminator inside the cap
    free(r); r = sample();
    r->constants[0].length = NVMTL_RECIPE_CONSTANT_BYTES + 1; assert(!nvmtl_recipe_valid(r));
    free(r); r = sample();
    r->n_constants = 0; assert(!nvmtl_recipe_valid(r));                               // FC without constants
    r->kind = NVMTL_RECIPE_ENTRY; assert(nvmtl_recipe_valid(r));                       // an entry has none (#620)
    r->n_constants = 1; assert(!nvmtl_recipe_valid(r));
    r->n_constants = 0; r->state_len = 3; memcpy(r->state, "{x}", 3); assert(!nvmtl_recipe_valid(r));
    r->kind = 4; r->state_len = 0; assert(!nvmtl_recipe_valid(r));
    free(r); r = sample();
    r->state_len = 3; memcpy(r->state, "{x}", 3); assert(!nvmtl_recipe_valid(r));    // FC with a state
    r->kind = NVMTL_RECIPE_VARIANT; assert(nvmtl_recipe_valid(r));
    r->state_len = NVMTL_RECIPE_STATE_MAX; assert(!nvmtl_recipe_valid(r));
    free(r); r = sample();
    for (int i = 0; i < NVMTL_RECIPE_LINKED_MAX; ++i) add_linked(r, "glow_v1", 0x55);
    assert(nvmtl_recipe_valid(r));
    r->n_linked++; assert(!nvmtl_recipe_valid(r));
    r->n_linked--; strcpy(r->linked[3].library, "/Users/x/lib.metallib"); assert(!nvmtl_recipe_valid(r));   // as the entry's
    strcpy(r->linked[3].library, r->linked[2].library); r->linked[3].symbol[0] = 0; assert(!nvmtl_recipe_valid(r));
    strcpy(r->linked[3].symbol, "custom\"fn"); assert(!nvmtl_recipe_valid(r));
    free(r);
}

static void test_encode_decode(void) {
    nvmtl_recipe *r = sample(), *d = calloc(1, sizeof *d); char text[NVMTL_RECIPE_FILE_MAX];
    r->kind = NVMTL_RECIPE_VARIANT; strcpy(r->state, "{\"samplers\":{\"0\":{\"min\":1}},\"threadgroup\":{}}"); r->state_len = (uint32_t)strlen(r->state);
    const int n = nvmtl_recipe_encode(r, text, sizeof text);
    assert(n > 0 && !nvmtl_recipe_decode(text, (size_t)n, d) && nvmtl_recipe_valid(d));
    uint8_t a[32], b[32]; id_of(r, a); id_of(d, b); assert(!memcmp(a, b, 32));
    assert(!strcmp(d->library, r->library) && !memcmp(d->library_sha, r->library_sha, 32) && d->state_len == r->state_len);
    for (int cut = 0; cut < n; cut += 7) assert(nvmtl_recipe_decode(text, (size_t)cut, d));   // every truncation is refused
    free(r); r = sample(); memset(d, 0, sizeof *d);
    r->kind = NVMTL_RECIPE_ENTRY; r->n_constants = 0;                                 // #620: an entry recipe round-trips
    const int m = nvmtl_recipe_encode(r, text, sizeof text);
    assert(m > 0 && !nvmtl_recipe_decode(text, (size_t)m, d) && nvmtl_recipe_valid(d) && d->kind == NVMTL_RECIPE_ENTRY && !d->n_constants);
    id_of(r, a); id_of(d, b); assert(!memcmp(a, b, 32));
    // #722: a link-time recipe round-trips with its linked functions in order; "linked" is absent without them.
    assert(!strstr(text, "\"linked\""));
    free(r); r = sample(); memset(d, 0, sizeof *d);
    add_linked(r, "glow_v1", 0x55); add_linked(r, "clampToEdges_v1", 0x88);
    const int k = nvmtl_recipe_encode(r, text, sizeof text);
    assert(k > 0 && !nvmtl_recipe_decode(text, (size_t)k, d) && nvmtl_recipe_valid(d) && d->n_linked == 2 &&
           !memcmp(d->linked, r->linked, sizeof r->linked[0] * 2));
    id_of(r, a); id_of(d, b); assert(!memcmp(a, b, 32));
    for (int cut = 0; cut < k; cut += 5) assert(nvmtl_recipe_decode(text, (size_t)cut, d));
    const char *emptied = "],\"state\":\"\",\"linked\":[]}\n";                       // an empty list is not written
    char *at = strstr(text, "],\"state\":\""); assert(at); strcpy(at, emptied);
    assert(nvmtl_recipe_decode(text, strlen(text), d));
    // #725: every field at its cap still encodes within the file limit, which every reader takes.
    free(r); r = sample(); memset(d, 0, sizeof *d);
    r->kind = NVMTL_RECIPE_VARIANT;
    memset(r->library, 'l', sizeof r->library - 1); memcpy(r->library, "/System/Library/", 16); r->library[sizeof r->library - 1] = 0;
    memset(r->stage, 0, sizeof r->stage); strcpy(r->stage, "fragment");
    memset(r->entry, 'e', sizeof r->entry - 1); r->entry[sizeof r->entry - 1] = 0;
    r->n_constants = NVMTL_RECIPE_CONSTANTS_MAX;
    for (uint32_t i = 0; i < r->n_constants; ++i)
        r->constants[i] = (nvmtl_recipe_constant){ UINT32_MAX - NVMTL_RECIPE_CONSTANTS_MAX + i, UINT32_MAX, NVMTL_RECIPE_CONSTANT_BYTES, { 0xff } };
    r->state_len = NVMTL_RECIPE_STATE_MAX - 1; memset(r->state, '~', r->state_len);
    for (int i = 0; i < NVMTL_RECIPE_LINKED_MAX; ++i) {
        add_linked(r, "f", 0x55); nvmtl_recipe_linked *l = &r->linked[i];
        memset(l->symbol, 's', sizeof l->symbol - 1); memset(l->function, 'f', sizeof l->function - 1);
        memcpy(l->library, r->library, sizeof l->library);
    }
    assert(nvmtl_recipe_valid(r));
    const int big = nvmtl_recipe_encode(r, text, sizeof text);
    printf("largest recipe: %d of %d bytes\n", big, NVMTL_RECIPE_FILE_MAX);
    assert(big > 0 && big <= NVMTL_RECIPE_FILE_MAX && !nvmtl_recipe_decode(text, (size_t)big, d) && nvmtl_recipe_valid(d));
    id_of(r, a); id_of(d, b); assert(!memcmp(a, b, 32));
    mkd("big"); char dir[PATH_MAX], name[80], hex[65]; path(dir, "big");
    assert(!nvmtl_recipe_drop(dir, r)); nvmtl_recipe_hex(a, 32, hex); snprintf(name, sizeof name, "%s.json", hex);
    const int fd = open(dir, O_RDONLY | O_DIRECTORY); struct stat st; memset(d, 0, sizeof *d);
    assert(fd >= 0 && !nvmtl_recipe_load(fd, name, d, &st) && st.st_size == big && d->n_linked == NVMTL_RECIPE_LINKED_MAX); close(fd);
    free(r); free(d);
}

static void test_spool(void) {
    mkd("spool"); mkd("recipes");
    char spool[PATH_MAX], recipes[PATH_MAX]; path(spool, "spool"); path(recipes, "recipes");
    nvmtl_recipe *r = sample(); uint8_t id[32]; char name[80], hex[65];
    assert(!nvmtl_recipe_drop(spool, r) && !nvmtl_recipe_drop(spool, r));   // an existing name is success
    id_of(r, id); nvmtl_recipe_hex(id, 32, hex); snprintf(name, sizeof name, "spool/%s.json", hex);
    assert(exists(name) && count("spool") == 1);
    nvmtl_recipe *bad = sample(); strcpy(bad->library, "/Users/x/lib.metallib");
    assert(nvmtl_recipe_drop(spool, bad) && count("spool") == 1);
    // A truncated file waits while it may still be written, and goes after the grace period.
    char text[NVMTL_RECIPE_FILE_MAX]; nvmtl_recipe *t = sample(); t->constants[0].bytes[0] = 5;
    const int n = nvmtl_recipe_encode(t, text, sizeof text); uint8_t tid[32]; char tname[80], thex[65];
    id_of(t, tid); nvmtl_recipe_hex(tid, 32, thex); snprintf(tname, sizeof tname, "spool/%s.json", thex);
    put(tname, text, (size_t)n / 2);
    put("spool/0000000000000000000000000000000000000000000000000000000000000000.json", text, (size_t)n);   // name is not its id
    age("spool/0000000000000000000000000000000000000000000000000000000000000000.json", 3600);
    age(name, 120);   // recorded two minutes ago: the recipe keeps that arrival time
    nvmtl_spool_counts c;
    assert(!nvmtl_spool_intake(spool, recipes, time(NULL), &c));
    assert(c.moved == 1 && c.waiting == 1 && c.rejected == 1 && c.duplicate == 0);
    snprintf(name, sizeof name, "recipes/%s.json", hex);
    assert(exists(name) && exists(tname) && count("recipes") == 1 && count("spool") == 1);
    { char rp[PATH_MAX]; struct stat rs; path(rp, name); assert(!stat(rp, &rs) && rs.st_mtime <= time(NULL) - 119); }
    assert(!nvmtl_spool_intake(spool, recipes, time(NULL) + NVMTL_RECIPE_SPOOL_GRACE_S + 1, &c));
    assert(c.rejected == 1 && !exists(tname) && count("spool") == 0);
    // A recipe already known is dropped from the spool.
    assert(!nvmtl_recipe_drop(spool, r) && !nvmtl_spool_intake(spool, recipes, time(NULL), &c) && c.duplicate == 1 && count("spool") == 0);
    // The scan lists recipes/ as fill entries; the moved file decodes to the same recipe.
    nvmtl_fill_entry *e = NULL; put("recipes/notes.txt", "x", 1);
    assert(nvmtl_fill_scan(recipes, &e) == 1 && !strcmp(e[0].id, hex));
    snprintf(name, sizeof name, "recipes/%s.json", hex); struct stat at; char ap[PATH_MAX]; path(ap, name); assert(!stat(ap, &at));
    assert(e[0].seq == (int64_t)at.st_mtimespec.tv_sec * 1000000000 + at.st_mtimespec.tv_nsec);
    int dfd = open(recipes, O_RDONLY | O_DIRECTORY); struct stat st; nvmtl_recipe *back = calloc(1, sizeof *back);
    snprintf(name, sizeof name, "%s.json", hex); assert(!nvmtl_recipe_load(dfd, name, back, &st)); close(dfd);
    free(e); free(back); free(r); free(bad); free(t);
}

static nvmtl_fill_stamp stamp(const char *tag, const char *os, const char *anv) {
    nvmtl_fill_stamp s; memset(&s, 0, sizeof s);
    strcpy(s.plugin_uuid, "0123456789abcdef0123456789abcdef"); strcpy(s.translator_tag, tag); strcpy(s.os_build, os);
    strcpy(s.anv_uuid, anv); s.recipe_version = NVMTL_RECIPE_VERSION; return s;
}
static void entries(nvmtl_fill_entry *e, size_t n) {
    for (size_t i = 0; i < n; ++i) { memset(e[i].id, 'a' + (int)((n - 1 - i) % 26), 64); e[i].id[64] = 0; e[i].seq = (int64_t)(100 - i / 2); }
}
typedef struct { uint64_t t, per; size_t calls; size_t order[16]; int stop_at; } fake;
static uint64_t fake_clock(void *ctx) { return ((fake *)ctx)->t; }
static int fake_replay(void *ctx, size_t i) {
    fake *f = ctx;
    if (f->stop_at >= 0 && f->calls == (size_t)f->stop_at) return -1;
    f->order[f->calls++] = i; f->t += f->per; return i != 3;
}

static void test_plan(void) {
    nvmtl_fill_entry e[6]; entries(e, 6);
    nvmtl_fill_stamp now = stamp("sha256-aa-u2", "25G241", "u1"), last = now;
    char done[6][65]; for (size_t i = 0; i < 6; ++i) memcpy(done[i], e[i].id, 65);
    nvmtl_fill_plan p;
    // Same stamp, every recipe done, swept: nothing.
    assert(!nvmtl_fill_plan_make(&now, &last, "sha256-aa-u2", e, 6, done, 6, &p));
    assert(!p.n_replay && !p.reset_done && !p.clear_air && !p.sweep_tags); nvmtl_fill_plan_free(&p);
    // Replay order: oldest arrival first, then id.
    for (size_t i = 1; i < 6; ++i) assert(nvmtl_fill_entry_order(&e[i - 1], &e[i]) <= 0);
    // Translator change: every recipe again, other tags swept once complete.
    nvmtl_fill_stamp moved = stamp("sha256-bb-u2", "25G241", "u1");
    assert(!nvmtl_fill_plan_make(&moved, &last, "sha256-aa-u2", e, 6, done, 6, &p));
    assert(p.n_replay == 6 && p.reset_done && p.sweep_tags && !p.clear_air);
    for (size_t i = 0; i < 6; ++i) assert(p.replay[i] == i); nvmtl_fill_plan_free(&p);
    // OS build change: every recipe, the store's AIR text first.
    nvmtl_fill_stamp os = stamp("sha256-aa-u2", "25G300", "u1");
    assert(!nvmtl_fill_plan_make(&os, &last, "sha256-aa-u2", e, 6, done, 6, &p));
    assert(p.n_replay == 6 && p.clear_air && !p.sweep_tags); nvmtl_fill_plan_free(&p);
    // ANV change alone: function recipes do not depend on it.
    nvmtl_fill_stamp icd = stamp("sha256-aa-u2", "25G241", "u2");
    assert(!nvmtl_fill_plan_make(&icd, &last, "sha256-aa-u2", e, 6, done, 6, &p) && !p.n_replay); nvmtl_fill_plan_free(&p);
    // Partial done: the rest, in order. No state: everything.
    char some[2][65]; memcpy(some[0], e[4].id, 65); memcpy(some[1], e[1].id, 65);
    assert(!nvmtl_fill_plan_make(&now, &last, "sha256-aa-u2", e, 6, some, 2, &p));
    assert(p.n_replay == 4 && p.replay[0] == 0 && p.replay[1] == 2 && p.replay[2] == 3 && p.replay[3] == 5); nvmtl_fill_plan_free(&p);
    assert(!nvmtl_fill_plan_make(&now, NULL, NULL, e, 6, done, 0, &p) && p.n_replay == 6 && p.reset_done && p.sweep_tags);

    // Budget: the check comes before each recipe, so 3 of 6 fit 25 units at 10 each; complete=false.
    unsigned char got[6] = {0}; nvmtl_fill_result r; fake f = { 0, 10, 0, {0}, -1 };
    nvmtl_fill_run(&p, 25, fake_clock, fake_replay, &f, got, &r);
    assert(f.calls == 3 && !r.complete && !r.stopped && r.replayed == 3 && r.ns == 30);
    // Resume: the next run starts from the done set and completes; recipe 3 fails for good and counts as done.
    char done2[6][65]; size_t nd = 0;
    for (size_t i = 0; i < 6; ++i) if (got[i]) memcpy(done2[nd++], e[i].id, 65);
    nvmtl_fill_plan_free(&p);
    assert(!nvmtl_fill_plan_make(&now, &now, NULL, e, 6, done2, nd, &p) && p.n_replay == 3 && p.replay[0] == 3);
    fake g = { 0, 10, 0, {0}, -1 }; unsigned char got2[6] = {0};
    nvmtl_fill_run(&p, 1000, fake_clock, fake_replay, &g, got2, &r);
    assert(r.complete && r.replayed == 2 && r.failed == 1 && got2[3] && got2[5] && !got2[0]);
    // A stop (battery) leaves the recipe not done.
    fake h = { 0, 10, 0, {0}, 1 }; unsigned char got3[6] = {0};
    nvmtl_fill_run(&p, 1000, fake_clock, fake_replay, &h, got3, &r);
    assert(r.stopped && !r.complete && got3[3] && !got3[4]);
    nvmtl_fill_plan_free(&p);
}

static void test_lookup_and_sweep(void) {
    mkd("user"); mkd("store");
    const uint32_t spv[6] = { 0x07230203u, 0x10000, 0, 8, 0, 1 }, other[6] = { 0x07230203u, 0x10000, 0, 9, 0, 2 };
    const char *name = "abcd.fc1.sha256-aa-u2.c3.spv";
    char user[PATH_MAX], store[PATH_MAX], file[PATH_MAX]; path(user, "user"); path(store, "store");
    snprintf(file, sizeof file, "%s/%s", user, name);
    void *b; size_t n;
    // Miss in both: nothing is written anywhere.
    assert(nvmtl_store_lookup(file, store, nvmtl_store_accept_spirv, &b, &n) == 0 && !b && count("store") == 0 && count("user") == 0);
    // Store second.
    char rel[PATH_MAX]; snprintf(rel, sizeof rel, "store/%s", name); put(rel, other, sizeof other);
    assert(nvmtl_store_lookup(file, store, nvmtl_store_accept_spirv, &b, &n) == 2 && n == sizeof other && !memcmp(b, other, n)); free(b);
    // The process's own file wins.
    snprintf(rel, sizeof rel, "user/%s", name); put(rel, spv, sizeof spv);
    assert(nvmtl_store_lookup(file, store, nvmtl_store_accept_spirv, &b, &n) == 1 && !memcmp(b, spv, n)); free(b);
    // A store file without SPIR-V magic is a miss; an own file without it falls through to the store.
    const char *name2 = "beef.variant1.sha256-aa-u2.c3.spv"; snprintf(rel, sizeof rel, "store/%s", name2); put(rel, "not spirv, twenty+ bytes", 24);
    snprintf(file, sizeof file, "%s/%s", user, name2);
    assert(nvmtl_store_lookup(file, store, nvmtl_store_accept_spirv, &b, &n) == 0);
    snprintf(rel, sizeof rel, "user/%s", name2); put(rel, "garbage!", 8); snprintf(rel, sizeof rel, "store/%s", name2); put(rel, other, sizeof other);
    assert(nvmtl_store_lookup(file, store, nvmtl_store_accept_spirv, &b, &n) == 2); free(b);
    // The filler's own folder is the store: no second read of the same file.
    snprintf(file, sizeof file, "%s/missing.spv", store);
    assert(nvmtl_store_lookup(file, store, nvmtl_store_accept_spirv, &b, &n) == 0);
    // Sweep keeps the current tag only (a tag that is a prefix of another is another tag); clear_air takes .ll only.
    put("store/1.kernel.sha256-aa.c3.spv", spv, sizeof spv); put("store/2.al1.sha256-old-u2.c3.spv", spv, sizeof spv);
    put("store/state.json", "{}", 2);
    assert(nvmtl_store_sweep_tags(store, "sha256-aa-u2") == 2);
    assert(exists("store/abcd.fc1.sha256-aa-u2.c3.spv") && !exists("store/1.kernel.sha256-aa.c3.spv") && exists("store/state.json"));
    put("store/f.ll", "x", 1); put("store/f.u2.ll", "x", 1); put("store/idx2-f.plist", "x", 1);
    assert(nvmtl_store_clear_air(store) == 2 && exists("store/idx2-f.plist"));
}

// The shared plugin log: a file the opener creates is 0666 under any umask (a root daemon creating it must not
// lock WindowServer out); an existing file keeps its mode; a symbolic link is not followed.
// R1: lookups from a background-QoS thread run on the user-initiated queue and give nvmtl_store_lookup's result;
// stores land whole after a drain, a failed store leaves nothing, and racing stores of one path leave one file.
static qos_class_t accept_qos;
static int accept_spirv_noting_qos(const void *b, size_t n) { accept_qos = qos_class_self(); return nvmtl_store_accept_spirv(b, n); }
static int count_tmp(const char *rel) {
    char p[PATH_MAX]; path(p, rel); DIR *d = opendir(p); assert(d); int k = 0;
    for (struct dirent *e; (e = readdir(d)); ) { const size_t l = strlen(e->d_name); k += l > 4 && !strcmp(e->d_name + l - 4, ".tmp"); }
    closedir(d); return k;
}
static void test_cache_io(void) {
    assert(!pthread_set_qos_class_self_np(QOS_CLASS_BACKGROUND, 0) && qos_class_self() == QOS_CLASS_BACKGROUND);
    mkd("iou"); mkd("ios");
    const uint32_t spv[6] = { 0x07230203u, 0x10000, 0, 8, 0, 1 }, other[6] = { 0x07230203u, 0x10000, 0, 9, 0, 2 };
    char user[PATH_MAX], store[PATH_MAX], file[PATH_MAX], rel[PATH_MAX]; path(user, "iou"); path(store, "ios");
    snprintf(file, sizeof file, "%s/k.c3.spv", user);
    void *a, *b; size_t an, bn;
    // Miss, store hit, own hit: the same source, bytes and length as the direct lookup, read on the queue.
    for (int step = 0; step < 3; step++) {
        if (step == 1) put("ios/k.c3.spv", other, sizeof other);
        if (step == 2) put("iou/k.c3.spv", spv, sizeof spv);
        accept_qos = QOS_CLASS_UNSPECIFIED;
        const int r = nvmtl_cache_io_lookup(file, store, accept_spirv_noting_qos, &a, &an);
        assert(step == 0 || accept_qos >= QOS_CLASS_USER_INITIATED);
        assert(r == nvmtl_store_lookup(file, store, nvmtl_store_accept_spirv, &b, &bn) && r == "\0\2\1"[step] && an == bn);   // miss, store, own
        assert(!r ? !a && !b : !memcmp(a, b, an));
        free(a); free(b);
    }
    assert(qos_class_self() == QOS_CLASS_BACKGROUND);
    // Write, drain, lookup: a hit with the same bytes.
    snprintf(file, sizeof file, "%s/w.c3.spv", user);
    nvmtl_cache_io_write(file, other, sizeof other); nvmtl_cache_io_drain();
    assert(nvmtl_cache_io_lookup(file, NULL, nvmtl_store_accept_spirv, &a, &an) == 1 && an == sizeof other && !memcmp(a, other, an)); free(a);
    // A store into a missing folder leaves no file.
    snprintf(file, sizeof file, "%s/none/x.c3.spv", user);
    nvmtl_cache_io_write(file, spv, sizeof spv); nvmtl_cache_io_drain();
    snprintf(rel, sizeof rel, "iou/none"); assert(!exists(rel));
    // Racing stores of one path: one complete file of either content, no temp file.
    uint32_t big[2][4096];
    for (int v = 0; v < 2; v++) { big[v][0] = 0x07230203u; for (int i = 1; i < 4096; i++) big[v][i] = (uint32_t)(v * 7919 + i); }
    snprintf(file, sizeof file, "%s/r.c3.spv", user);
    for (int i = 0; i < 64; i++) nvmtl_cache_io_write(file, big[i & 1], sizeof big[0]);
    nvmtl_cache_io_drain();
    assert(nvmtl_cache_io_lookup(file, NULL, nvmtl_store_accept_spirv, &a, &an) == 1 && an == sizeof big[0]);
    assert(!memcmp(a, big[0], an) || !memcmp(a, big[1], an)); free(a);
    assert(count_tmp("iou") == 0 && count("iou") == 3);
    assert(!pthread_set_qos_class_self_np(QOS_CLASS_USER_INITIATED, 0));
}

static void test_log_open(void) {
    char p[PATH_MAX], q[PATH_MAX], l[PATH_MAX]; struct stat st;
    path(p, "nvmtl.log"); path(q, "own.log"); path(l, "link.log");
    const mode_t old = umask(022);
    FILE *f = nvmtl_log_open(p); assert(f); fputs("a\n", f); fclose(f);
    assert(!stat(p, &st) && (st.st_mode & 0777) == 0666);
    f = nvmtl_log_open(p); assert(f); fputs("b\n", f); fclose(f);
    assert(!stat(p, &st) && st.st_size == 4);
    put("own.log", "x", 1); assert(!chmod(q, 0644));
    f = nvmtl_log_open(q); assert(f); fclose(f);
    assert(!stat(q, &st) && (st.st_mode & 0777) == 0644);
    assert(!symlink(p, l)); assert(!nvmtl_log_open(l));
    umask(old);
}

// R2-P2: the tag from a sidecar naming the loaded UUID equals the file's hashed tag; another UUID, a truncated
// sidecar, malformed hex, a longer file and a missing sidecar leave the tag to the hash.
static void test_xlate_tag(void) {
    static const char uuid[] = "E8E15E73-BBAB-3294-B275-7CBA0DC067BC", other[] = "E8E15E73-BBAB-3294-B275-7CBA0DC067BD";
    mkd("xlate");
    char dylib[PATH_MAX], side[PATH_MAX], hashed[80], tag[80], line[160];
    path(dylib, "xlate/libnvmtl_translate.dylib"); path(side, "xlate/libnvmtl_translate.dylib.sha256");
    static uint8_t body[200000]; for (size_t i = 0; i < sizeof body; i++) body[i] = (uint8_t)(i * 7);
    put("xlate/libnvmtl_translate.dylib", body, sizeof body);
    assert(!nvmtl_xlate_tag_hash(dylib, hashed, sizeof hashed) && !strncmp(hashed, "sha256-", 7) && strlen(hashed) == 7 + 64);
    snprintf(line, sizeof line, "%s %s\n", uuid, hashed + 7);
    put("xlate/libnvmtl_translate.dylib.sha256", line, strlen(line));
    strcpy(tag, "untouched"); assert(!nvmtl_xlate_tag_sidecar(side, uuid, tag, sizeof tag) && !strcmp(tag, hashed));
    strcpy(tag, "untouched"); assert(nvmtl_xlate_tag_sidecar(side, other, tag, sizeof tag) && !strcmp(tag, "untouched"));
    assert(nvmtl_xlate_tag_sidecar(side, "?", tag, sizeof tag));                       // no UUID in the loaded image
    put("xlate/libnvmtl_translate.dylib.sha256", line, strlen(line) - 10);           // truncated
    assert(nvmtl_xlate_tag_sidecar(side, uuid, tag, sizeof tag) && !strcmp(tag, "untouched"));
    char bad[160]; memcpy(bad, line, strlen(line) + 1); bad[40] = 'G';
    put("xlate/libnvmtl_translate.dylib.sha256", bad, strlen(bad));                  // not hex
    assert(nvmtl_xlate_tag_sidecar(side, uuid, tag, sizeof tag));
    snprintf(bad, sizeof bad, "%sx", line);
    put("xlate/libnvmtl_translate.dylib.sha256", bad, strlen(bad));                  // longer
    assert(nvmtl_xlate_tag_sidecar(side, uuid, tag, sizeof tag));
    path(side, "xlate/missing.sha256"); assert(nvmtl_xlate_tag_sidecar(side, uuid, tag, sizeof tag));
    path(side, "xlate/missing.dylib"); assert(nvmtl_xlate_tag_hash(side, tag, sizeof tag) && !strcmp(tag, "untouched"));
}

// R2-W: the warm's selection. Regular files only (a directory without recursion, a dangling link and a link to a
// file are not read), used in the last 3 days, newest first, until the next file would pass the cap; recursion lists
// the files of subdirectories.
static void test_cache_warm(void) {
    static char blob[3000];
    mkd("warm"); mkd("warm/sub");
    put("warm/a", blob, 1000); put("warm/b", blob, 2000); put("warm/c", blob, 3000); put("warm/old", blob, 10);
    put("warm/sub/d", blob, 500);
    age("warm/a", 100); age("warm/b", 50); age("warm/c", 10); age("warm/old", 4 * 24 * 3600); age("warm/sub/d", 20);
    char p[PATH_MAX], q[PATH_MAX];
    path(p, "warm/missing"); path(q, "warm/dangling"); assert(!symlink(p, q));
    path(p, "warm/a"); path(q, "warm/link"); assert(!symlink(p, q));
    char dir[PATH_MAX]; path(dir, "warm");
    nvmtl_warm_list l = { 0 }; uint64_t bytes = 0;
    nvmtl_warm_list_dir(&l, dir, 0);
    assert(l.n == 4);                                                     // a, b, c, old
    const time_t now = time(NULL), days3 = 3 * 24 * 3600;
    size_t n = nvmtl_warm_select(&l, now, days3, 1u << 20, &bytes);
    assert(n == 3 && bytes == 6000);                                      // old skipped
    assert(strstr(l.e[0].path, "/c") && strstr(l.e[1].path, "/b") && strstr(l.e[2].path, "/a"));   // newest first
    n = nvmtl_warm_select(&l, now, days3, 5500, &bytes);
    assert(n == 2 && bytes == 5000);                                      // stops before the cap is passed
    nvmtl_warm_list_free(&l);
    nvmtl_warm_list_dir(&l, dir, 1);
    n = nvmtl_warm_select(&l, now, days3, 1u << 20, &bytes);
    assert(l.n == 5 && n == 4 && bytes == 6500 && strstr(l.e[1].path, "/sub/d"));
    nvmtl_warm_list_free(&l);
    path(p, "warm/none"); nvmtl_warm_list_dir(&l, p, 1); assert(l.n == 0 && nvmtl_warm_select(&l, now, days3, 1, NULL) == 0);
}

// #605: a spool the process's sandbox refuses is never tried; the recipe goes to the second spool. The gate double
// stands in for sandbox_check; under sandbox-exec (argv[2] "sandboxed", creates in and of store-spool denied, both
// folders made beforehand) the real gate answers.
static char gate_seen[PATH_MAX]; static int gate_calls;
static int gate_refuse_store(const char *p) { gate_calls++; snprintf(gate_seen, sizeof gate_seen, "%s", p); return !strstr(p, "/store-spool"); }
static void test_spool_to(int sandboxed) {
    if (!sandboxed) { mkd("store-spool"); mkd("alt-spool"); }   // sandboxed: the runner made them, the profile refuses store-spool
    char st[PATH_MAX], alt[PATH_MAX]; path(st, "store-spool"); path(alt, "alt-spool");
    nvmtl_recipe *r = sample(); uint8_t id[32]; char hex[65], name[96]; const char *tried = NULL;
    id_of(r, id); nvmtl_recipe_hex(id, 32, hex);
    nvmtl_may_create_fn gate = sandboxed ? nvmtl_sandbox_may_create : gate_refuse_store;
    if (sandboxed) {
        char gone[PATH_MAX]; path(gone, "no-store/spool");
        assert(!nvmtl_sandbox_may_create(st) && nvmtl_sandbox_may_create(alt));   // the profile's deny, answered without a create
        assert(nvmtl_sandbox_may_create(gone));   // a missing folder is left to open (ENOENT)
    }
    assert(nvmtl_recipe_spool_to(st, alt, NULL, r, gate, &tried) == alt && tried == alt);
    snprintf(name, sizeof name, "alt-spool/%s.json", hex);
    assert(count("store-spool") == 0 && exists(name) && count("alt-spool") == 1);
    if (!sandboxed) assert(gate_calls == 2 && !strcmp(gate_seen, alt));
    // No second spool: the refusal is the result, and nothing was created.
    errno = 0; assert(!nvmtl_recipe_spool_to(st, NULL, NULL, r, gate, &tried) && errno == EPERM && tried == st && count("store-spool") == 0);
    // A spool the gate allows is written directly; an unsandboxed gate never refuses.
    assert(nvmtl_recipe_spool_to(alt, st, NULL, r, nvmtl_sandbox_may_create, &tried) == alt);
    if (!sandboxed) {
        mkd("open-spool"); char op[PATH_MAX]; path(op, "open-spool");
        assert(nvmtl_recipe_spool_to(op, alt, NULL, r, nvmtl_sandbox_may_create, &tried) == op && count("open-spool") == 1);
        // Missing store (ENOENT) does not fall back.
        char gone[PATH_MAX]; path(gone, "no-store/spool");
        assert(!nvmtl_recipe_spool_to(gone, alt, NULL, r, NULL, &tried) && errno == ENOENT && tried == gone);
    }
    free(r);
}
// #168/#721: a sandbox that refuses both spools leaves the recipe in the process's own temporary spool (own[0], then
// own[1]); refused everywhere, the result is NULL with the last refusal. Under sandbox-exec (argv[2] "sandboxed-both":
// creates in and of store-spool, alt-spool and own-refused denied, all four folders made beforehand) the real gate
// answers; otherwise the double refuses those three.
static int gate_refuse_three(const char *p) { return !strstr(p, "/store-spool") && !strstr(p, "/alt-spool") && !strstr(p, "/own-refused"); }
static void test_spool_own(int sandboxed) {
    if (!sandboxed) { mkd("own-spool"); mkd("own-refused"); }   // store-spool and alt-spool: test_spool_to made them
    char st[PATH_MAX], alt[PATH_MAX], own[PATH_MAX], refused[PATH_MAX], gone[PATH_MAX];
    path(st, "store-spool"); path(alt, "alt-spool"); path(own, "own-spool"); path(refused, "own-refused"); path(gone, "no-store/spool");
    nvmtl_recipe *r = sample(); uint8_t id[32]; char hex[65], name[96]; const char *tried = NULL;
    id_of(r, id); nvmtl_recipe_hex(id, 32, hex);
    nvmtl_may_create_fn gate = sandboxed ? nvmtl_sandbox_may_create : gate_refuse_three;
    const int before_st = count("store-spool"), before_alt = count("alt-spool");
    const char *both[2] = { refused, own };   // the first own spool refused too: the second takes it
    assert(nvmtl_recipe_spool_to(st, alt, both, r, gate, &tried) == own && tried == own);
    snprintf(name, sizeof name, "own-spool/%s.json", hex);
    assert(exists(name) && count("own-spool") == 1 && count("own-refused") == 0);
    assert(count("store-spool") == before_st && count("alt-spool") == before_alt);
    const char *none[2] = { refused, NULL };
    errno = 0; assert(!nvmtl_recipe_spool_to(st, alt, none, r, gate, &tried) && (errno == EPERM || errno == EACCES) && tried == refused);
    assert(count("own-refused") == 0 && count("store-spool") == before_st && count("alt-spool") == before_alt);
    // A missing store (ENOENT) still ends at the store spool: no own spool is tried.
    assert(!nvmtl_recipe_spool_to(gone, NULL, both, r, NULL, &tried) && errno == ENOENT && tried == gone);
    free(r);
}

int main(int argc, char **argv) {
    assert(argc == 2 || argc == 3); snprintf(base, sizeof base, "%s", argv[1]);
    if (argc == 3 && !strcmp(argv[2], "sandboxed-both")) { test_spool_own(1); puts("precompile sandboxed own-spool test passed"); return 0; }
    if (argc == 3) { assert(!strcmp(argv[2], "sandboxed")); test_spool_to(1); puts("precompile sandboxed spool test passed"); return 0; }
    test_recipe_id();
    test_recipe_valid();
    test_encode_decode();
    test_spool();
    test_spool_to(0); test_spool_own(0);
    test_plan();
    test_lookup_and_sweep();
    test_log_open();
    test_cache_io();
    test_xlate_tag();
    test_cache_warm();
    puts("precompile tests passed");
    return 0;
}
