// Shader route seam (#105). Included into NVMTLDevice.m after nvmtl_vk.c. The route (nvmtl_shader_route.h) is read once at plugin
// load; under spirv every function here returns at its first line and the plugin makes the calls it made before.
//
// Under nir / nir-fallback, a library entry (with or without function constants) is compiled by
// libbigsurf_air2nir.dylib into a container held in BigSurfMTLFunction::_spirv (told from SPIR-V by its first word).
// Render stages are compiled SAFE (R5); a kernel is compiled once per local size and threadgroup-length set (R7), the
// 1x1x1 container standing for the function. Containers use <cache>/nircache then <store>/nircache; under nir the SPIR-V caches are
// not opened (nvmtl_spvcache_dir). Under nir-fallback a stage the NIR route refuses keeps the SPIR-V module the
// translator makes, and a pipeline that is not all containers is built whole from SPIR-V: each container stage is
// replaced by its SPIR-V twin (nvmtl_route_spirv_twin), so no pipeline mixes routes (the stub empty fragment is the
// one SPIR-V stage a NIR pipeline keeps, contract row 16).
#include "nvmtl_bsn_lib.h"
#include "nvmtl_route_stats.h"
#include "nvmtl_route_override.h"
#include "nvmtl_route_fail.h"
#include <os/lock.h>
#include <pthread.h>

static nvmtl_route_cfg gNVMTLRouteCfg;
// While the boot-args are undecided (nvmtl_boot_args.h; only when no DRM file opens, so the process has no device to
// compile for yet) the route is that of an empty boot line for this call and gNVMTLRouteCfg is not set.
int nvmtl_shader_route(void)
{
    static nvmtl_boot_once_t once = NVMTL_BOOT_ONCE_INIT;
    if (!nvmtl_boot_once(&once, ^(const char *args) {
            gNVMTLRouteCfg = nvmtl_route_decide(args, getenv(NVMTL_ROUTE_ENV), bs_trial_process());
        }))
        return nvmtl_route_decide(NULL, getenv(NVMTL_ROUTE_ENV), bs_trial_process()).route;
    return gNVMTLRouteCfg.route;
}
// "route=<name>" and where it came from, for the plugin's start line.
const char *nvmtl_shader_route_text(void)
{
    static char text[160]; static dispatch_once_t once;
    dispatch_once(&once, ^{
        const int r = nvmtl_shader_route();
        snprintf(text, sizeof text, "route=%s%s%s", nvmtl_route_name(r),
                 gNVMTLRouteCfg.invalid ? (gNVMTLRouteCfg.from_env ? " (NVMTL_SHADER_COMPILER names no route)" : " (bigsurf_shader_compiler names no route)")
                 : gNVMTLRouteCfg.from_env ? " (NVMTL_SHADER_COMPILER)" : "",
                 gNVMTLRouteCfg.env_ignored ? " (NVMTL_SHADER_COMPILER ignored in WindowServer)" : "");
    });
    return text;
}

// ---- the frontend library ----------------------------------------------------------------------------------------
static nvmtl_bsn_lib gBsnLib;
static const char *nvmtl_bsn_uuid(void *symbol) { static char ident[1200]; return nvmtl_image_ident(symbol, ident, sizeof ident); }
// Loaded at the first compile under a nir route; never under spirv. A library that is missing, of another build or
// unreadable is one logged error: under nir every NIR compile then fails, under nir-fallback the session is SPIR-V.
static int nvmtl_bsn_ready(NSString **why)
{
    static int ok; static NSString *fail; static dispatch_once_t once;
    dispatch_once(&once, ^{
        if (nvmtl_shader_route() == NVMTL_ROUTE_SPIRV) { fail = @"the route is spirv"; return; }
        char path[PATH_MAX], res[PATH_MAX], sidecar[PATH_MAX], idfile[PATH_MAX], expected[BSN_BUILD_ID_BYTES] = "";
        if (nvmtl_bsn_lib_path(NVMTL_ICD_LIB, path, sizeof path)) { fail = @"no ICD path to look beside"; nvlog("nir: libbigsurf_air2nir.dylib NOT loaded: %s", fail.UTF8String); return; }
        snprintf(res, sizeof res, "%s", path); char *slash = strrchr(res, '/'); if (slash) *slash = 0;
        snprintf(sidecar, sizeof sidecar, "%s/../Resources/libbigsurf_air2nir.dylib.sha256", res);
        snprintf(idfile, sizeof idfile, "%s/../Resources/libbigsurf_air2nir.build-id", res);
        const int named = !nvmtl_bsn_read_line(idfile, expected, sizeof expected);
        ok = !nvmtl_bsn_lib_open(&gBsnLib, path, sidecar, nvmtl_bsn_uuid, named ? expected : NULL);
        if (ok) nvlog("nir: %s build %s, cache tag %s (ICD build %s)", path, gBsnLib.build_id, gBsnLib.tag,
                      named ? "checked against the kit" : "checked by the ICD per container");
        else { fail = @(gBsnLib.why); nvlog("nir: libbigsurf_air2nir.dylib NOT loaded: %s - %s", gBsnLib.why,
                                           nvmtl_shader_route() == NVMTL_ROUTE_NIR ? "every NIR compile fails (bigsurf_shader_compiler=nir)"
                                                                                   : "this process builds every pipeline from SPIR-V (nir-fallback)"); }
    });
    if (!ok && why) *why = [NSString stringWithFormat:@"[route.frontend-not-loaded] libbigsurf_air2nir.dylib is not usable: %@", fail];
    return ok;
}
static nvmtl_bsn_lib *nvmtl_bsn_bound_lib(void)
{
    static nvmtl_bsn_lib alternate;
    static dispatch_once_t once;
    dispatch_once(&once, ^{
        char path[PATH_MAX];
        if (nvmtl_bsn_lib_path(NVMTL_ICD_LIB, path, sizeof path)) return;
        char *name = strrchr(path, '/');
        if (!name) return;
        ++name;
        if (strlcpy(name, "libbigsurf_air2nir_a32.dylib", sizeof path - (size_t)(name - path)) >=
            sizeof path - (size_t)(name - path) || access(path, R_OK)) return;
        // Optional warm alternate. Separate bytes and tag preserve the installed A64 cache.
        char sidecar[PATH_MAX];
        if (snprintf(sidecar, sizeof sidecar, "%.*s../Resources/libbigsurf_air2nir_a32.dylib.sha256",
                     (int)(name - path), path) >= (int)sizeof sidecar) return;
        if (access(sidecar, R_OK)) return;
        if (nvmtl_bsn_lib_open_with_sidecar(&alternate, path, sidecar, nvmtl_bsn_uuid, gBsnLib.build_id, 1))
            nvlog("nir: optional bound-load frontend unavailable: %s", alternate.why);
        else nvlog("nir: optional bound-load frontend tag %s", alternate.tag);
    });
    return alternate.handle ? &alternate : NULL;
}
const char *nvmtl_bsn_loaded_build_id(void) { return gBsnLib.build_id; }
// shaderfill stamps its independent NIR done set with the same digest/build tag used by every cache filename.
const char *nvmtl_nir_cache_tag(void) { return nvmtl_bsn_ready(NULL) ? gBsnLib.tag : NULL; }
static int nvmtl_nircache_accept_current(const void *bytes, size_t len)
{
    // Check the build inside the lookup's acceptor: a stale own file must not hide a valid shared file.
    return nvmtl_nircache_accept(bytes, len, gBsnLib.build_id);
}

// ---- nircache --------------------------------------------------------------------------------------------------------
static NSString *nvmtl_nircache_dir(void)
{
    static NSString *dir; static dispatch_once_t once;
    dispatch_once(&once, ^{
        NSString *beside = [[nvmtl_aircache_dir() stringByDeletingLastPathComponent] stringByAppendingPathComponent:@"nircache"];
        NSString *tmp = [NSTemporaryDirectory() stringByAppendingPathComponent:@"nvmtl/nircache"];
        if (nvmtl_dir_writable(beside)) dir = beside;
        else if (nvmtl_dir_writable(tmp)) dir = tmp;
        else nvlog("nircache: no writable folder in this process (%s, %s) - containers are not cached", beside.UTF8String, tmp.UTF8String);
    });
    return dir;
}
// ---- the override list (#619, nvmtl_route_override.h) ---------------------------------------------------------------
// Read once per process at plugin load (+load), under a nir route only; one log line says what it holds. A function
// on it never reaches the NIR route: nvmtl_bsn_module, the one way to the nircache (memo, file and refusal memo),
// answers it before the key is made, so a container cached before the entry was added is not served while it is
// listed, and is served again once the entry is removed (the key never includes the list).
static nvmtl_route_override_list gRouteOverride;
void nvmtl_route_override_init(void)
{
    // Latched with the route on the same boot-args read: while they are undecided the route is provisional, and the
    // list is neither loaded nor given up (nvmtl_route_override_find calls this again).
    static nvmtl_boot_once_t once = NVMTL_BOOT_ONCE_INIT;
    nvmtl_boot_once(&once, ^(const char *args) {
        (void)args;
        if (nvmtl_shader_route() == NVMTL_ROUTE_SPIRV) return;
        const char *env = bs_trial_process() ? NULL : getenv(NVMTL_ROUTE_OVERRIDE_ENV);
        const char *path = env && *env ? env : NVMTL_ROUTE_OVERRIDE_FILE;
        if (nvmtl_route_override_load(path, getprogname(), &gRouteOverride)) {
            nvlog("route override: %s not read (%s) - no overrides", path, strerror(errno)); return; }
        const nvmtl_route_override_list *l = &gRouteOverride;
        char bad[160] = "";
        if (l->malformed) snprintf(bad, sizeof bad, "; %u malformed line(s) skipped, the first line %u: %s", l->malformed, l->first_bad_line, l->first_bad);
        nvlog("route override: %s: %u function(s) take the SPIR-V route in this process%s%s (%u for other processes, %u over the limit of %d)%s",
              path, l->n, l->n ? ", the first " : "", l->n ? l->e[0].entry : "", l->other_process, l->dropped, NVMTL_ROUTE_OVERRIDE_MAX, bad);
    });
}
// The override entry for this function (its name and library-entry bitcode), or -1. One pass over this process's
// entries; the bitcode is hashed only when an entry of that name is narrowed by AIR.
static int nvmtl_route_override_hit(NSString *entry, NSData *bitcode)
{
    nvmtl_route_override_init();
    if (!gRouteOverride.n || !entry) return -1;
    const char *en = entry.UTF8String;
    int r = nvmtl_route_override_find(&gRouteOverride, en, NULL);
    if (r == -2) {
        if (!bitcode.length) return -1;
        uint8_t h[32]; CC_SHA256(bitcode.bytes, (CC_LONG)bitcode.length, h);
        r = nvmtl_route_override_find(&gRouteOverride, en, h);
    }
    return r;
}
static char kNVMTLRouteOverride;   // on a SPIR-V blob made because its function is on the override list: the entry's line
static char kNVMTLRouteWhy;        // on a SPIR-V blob made under a nir route: why the NIR route refused it

// ---- route counters (#105 N6.5, nvmtl_route_stats.h) --------------------------------------------------------------
// Under a nir route: what the route did in this process, written to NVMTL_ROUTE_STATS_DIR/.nvmtl-route.<program>.<uid>
// (or the process's own temporary directory, nvmtl_route_stats_dirs) at most once a second while it changes, once after the last change and at exit. Nothing is counted or written under
// spirv.
static os_unfair_lock gRouteStatsLock = OS_UNFAIR_LOCK_INIT;
static nvmtl_route_stats gRouteStats;
static nvmtl_route_stats_clock gRouteStatsClock;
// The writes of this process's spool files, one at a time: they share the temporary name <file>.<pid>.tmp, and a
// queued flush racing the atexit one could otherwise rename an older snapshot over the last.
static pthread_mutex_t gRouteWriteLock = PTHREAD_MUTEX_INITIALIZER;
static void nvmtl_route_stats_flush(void)
{
    pthread_mutex_lock(&gRouteWriteLock);
    static char name[160], plugin[1200]; static int named; static dispatch_once_t once;
    dispatch_once(&once, ^{
        named = !nvmtl_route_stats_name(getprogname(), (unsigned)geteuid(), name, sizeof name);
        nvmtl_image_ident((const void *)nvmtl_image_ident, plugin, sizeof plugin);
        char *sp = strchr(plugin, ' '); if (sp) *sp = 0;   // the UUID; the path is in the +load line
    });
    nvmtl_route_stats *snap = malloc(sizeof *snap); char *text = malloc(NVMTL_ROUTE_STATS_TEXT);
    os_unfair_lock_lock(&gRouteStatsLock);
    if (snap) *snap = gRouteStats;
    nvmtl_route_stats_fired(&gRouteStatsClock, clock_gettime_nsec_np(CLOCK_MONOTONIC_RAW));
    os_unfair_lock_unlock(&gRouteStatsLock);
    const int n = snap && text && named ? nvmtl_route_stats_format(snap, nvmtl_shader_route_text(), plugin, getprogname(), getpid(),
                                                                   nvmtl_nircache_dir().fileSystemRepresentation, (long)time(NULL),
                                                                   text, NVMTL_ROUTE_STATS_TEXT) : -1;
    // The spool, or (a sandbox that refuses it, asked without trying: no denial per flush, #623) the process's own
    // temporary directory, where its nvmtl.log and its refusal records go.
    static int said; static char own[1024]; const char *dirs[2];
    const int nd = n >= 0 ? nvmtl_route_stats_dirs(NVMTL_ROUTE_STATS_DIR, nvmtl_sandbox_may_create, nvmtl_log_path(), own, sizeof own, dirs) : 0;
    int done = -1, e = 0;
    for (int d = 0; d < nd && done < 0; d++) {
        if (!nvmtl_route_stats_write(dirs[d], name, text, (size_t)n)) done = d;
        else e = errno;
    }
    if (!said++) {
        if (done >= 0) nvlog("route stats: %s/%s", dirs[done], name);
        else nvlog("route stats: %s not written (%s)", name, n < 0 ? "no text" : nd ? strerror(e) : "no folder");
    }
    free(snap); free(text);
    pthread_mutex_unlock(&gRouteWriteLock);
}
// Runs change on the counters and schedules the write. A no-op under spirv.
static void nvmtl_route_note(void (^NS_NOESCAPE change)(nvmtl_route_stats *s))
{
    if (!nvmtl_route_stats_enabled(nvmtl_shader_route())) return;
    static dispatch_queue_t q; static dispatch_once_t once;
    dispatch_once(&once, ^{ q = dispatch_queue_create("org.bigsurf.nvmtl.route-stats", dispatch_queue_attr_make_with_qos_class(DISPATCH_QUEUE_SERIAL, QOS_CLASS_UTILITY, 0));
                            atexit(nvmtl_route_stats_flush); });   // a short process exits before its trailing write
    os_unfair_lock_lock(&gRouteStatsLock);
    change(&gRouteStats); gRouteStats.seq++;
    const int64_t d = nvmtl_route_stats_mark(&gRouteStatsClock, clock_gettime_nsec_np(CLOCK_MONOTONIC_RAW), NVMTL_ROUTE_STATS_PERIOD_NS);
    os_unfair_lock_unlock(&gRouteStatsLock);
    if (d >= 0) dispatch_after(dispatch_time(DISPATCH_TIME_NOW, d), q, ^{ nvmtl_route_stats_flush(); });
}
// #691 R17: invoked after successful graphics pipeline creation, never on an attempt.
static void nvmtl_route_source1_built(unsigned attachments, const char *vertex, const char *fragment)
{
    __block int first = 0;
    nvmtl_route_note(^(nvmtl_route_stats *s) { first = nvmtl_route_stats_source1_built(s, attachments); });
    if (first) nvlog("pipeline: source1 first success: %s / %s", vertex ?: "?", fragment ?: "?");
}
// #721: the AIR of a function whose library has no file ("fn=" line library "-"): a library made by
// newLibraryWithData:, which CoreImage's run-time kernel link (newLibraryWithCIFilters:, newLibraryWithImageFilterFunctionsSPI:)
// and newLibraryWithSource: end in. No copy reaches such a library and no recipe records it (nvmtl_recipe_library_of),
// so its AIR is kept beside the route counter file as .nvmtl-air.<SHA-256> (a refusal record's AIR name, which
// bigsurf-shaderfill's intake leaves), once per process per bitcode, for the Surface census (recipe_census.py).
static void nvmtl_route_keep_air(const uint8_t sha[32], NSData *bitcode)
{
    if (!bitcode.length || bitcode.length > NVMTL_ROUTE_FAIL_AIR_MAX) return;
    static NSMutableSet<NSData *> *kept; static os_unfair_lock keptLock = OS_UNFAIR_LOCK_INIT;
    NSData *k = [NSData dataWithBytes:sha length:32];
    os_unfair_lock_lock(&keptLock);
    if (!kept) kept = [NSMutableSet new];
    const BOOL seen = [kept containsObject:k];
    if (!seen) [kept addObject:k];
    os_unfair_lock_unlock(&keptLock);
    if (seen) return;
    char own[1024], air[80], path[1100]; const char *dirs[2]; struct stat st; int done = 0;
    const int nd = nvmtl_route_stats_dirs(NVMTL_ROUTE_STATS_DIR, nvmtl_sandbox_may_create, nvmtl_log_path(), own, sizeof own, dirs);
    nvmtl_route_air_name(sha, air);
    pthread_mutex_lock(&gRouteWriteLock);
    for (int d = 0; d < nd && !done; d++) {
        if (snprintf(path, sizeof path, "%s/%s", dirs[d], air) >= (int)sizeof path) continue;
        done = !lstat(path, &st) ? S_ISREG(st.st_mode) : !nvmtl_route_stats_write(dirs[d], air, bitcode.bytes, bitcode.length);
    }
    pthread_mutex_unlock(&gRouteWriteLock);
    if (!done) nvlog("route: AIR %s of a library without a file not kept (%d folder(s) tried)", air, nd);
}
// #105 N4: a function made under the route ("fn=" line). bc: the bitcode's SHA-256 when the caller has it, else it is
// taken from bitcode. A function of a library without a file keeps its AIR (nvmtl_route_keep_air) when bitcode is given.
BOOL nvmtl_library_origin(id lib, NSString **path, NSData **key);   // NVMTLDevice.m
static void nvmtl_route_note_fn(id lib, NSString *stage, NSString *entry, const uint8_t *bc, NSData *bitcode, int nir)
{
    if (!nvmtl_route_stats_enabled(nvmtl_shader_route())) return;
    NSString *path = nil; NSData *key = nil; uint8_t h[32];
    const uint8_t *ls = lib && nvmtl_library_origin(lib, &path, &key) && key.length == 32 ? key.bytes : NULL;
    if (!bc && bitcode.length) { CC_SHA256(bitcode.bytes, (CC_LONG)bitcode.length, h); bc = h; }
    if (!ls && bc && bitcode.length) nvmtl_route_keep_air(bc, bitcode);
    const char *st = stage.UTF8String, *en = entry.UTF8String;
    nvmtl_route_note(^(nvmtl_route_stats *s) { nvmtl_route_stats_fn(s, st, en, ls, bc, nir); });
}
// #105 N4: set around the build of a render pipeline's pixel-sampler variant (NVMTLObjects.m nvmtlBindSamplerPipeline),
// so the "pl=" line of the pipeline built on this thread says so.
static _Thread_local int gRoutePixelScope;
void nvmtl_route_pixel_scope(int on) { gRoutePixelScope = on; }
void nvmtl_route_count_pipeline(int compute, NSData *module, NSString *vertex, NSString *other, int pixel)
{
    const int nir = nvmtl_blob_kind(module.bytes, module.length) == NVMTL_BLOB_CONTAINER;
    const char *v = vertex.UTF8String, *o = other.UTF8String; const int px = pixel || gRoutePixelScope;
    nvmtl_route_note(^(nvmtl_route_stats *s) {
        if (compute) { if (nir) s->compute_nir++; else s->compute_spirv++; }
        else { if (nir) s->render_nir++; else s->render_spirv++; }
        nvmtl_route_stats_pl(s, compute, v, o, nir, px); });
}
// #105 N4: the backend saw a lost device (a failed fence wait, VK_ERROR_DEVICE_LOST from a submit, or its "disabling
// backend" path; nvmtl_vk.c). Counted and written at once on the calling thread, not on the clock: the process may
// not live to the next write. A no-op under spirv.
// #168/#721: a recipe no spool took (nvmtl_recipe_spool), so a sandbox that refuses them all is visible.
static void nvmtl_route_recipe_unspooled(void)
{
    nvmtl_route_note(^(nvmtl_route_stats *s) { s->recipes_unspooled++; });
}
// #725: a recipe dropped because an input exceeds what a recipe holds (nvmtl_recipe.h's limits).
static void nvmtl_route_recipe_too_large(void)
{
    nvmtl_route_note(^(nvmtl_route_stats *s) { s->recipes_too_large++; });
}
void nvmtl_route_device_lost(const char *what)
{
    if (!nvmtl_route_stats_enabled(nvmtl_shader_route())) return;
    struct timespec ts; clock_gettime(CLOCK_REALTIME, &ts);
    os_unfair_lock_lock(&gRouteStatsLock);
    nvmtl_route_stats_lost(&gRouteStats, (double)ts.tv_sec + ts.tv_nsec / 1e9, what); gRouteStats.seq++;
    os_unfair_lock_unlock(&gRouteStatsLock);
    nvmtl_route_stats_flush();
}
// #624: the backend replaced a lost exec queue (nvmtl_vk_queue_recover); counted here, written by the device.lost
// line that follows it.
void nvmtl_route_device_recovered(void)
{
    if (!nvmtl_route_stats_enabled(nvmtl_shader_route())) return;
    os_unfair_lock_lock(&gRouteStatsLock); gRouteStats.recovered++; gRouteStats.seq++; os_unfair_lock_unlock(&gRouteStatsLock);
}
static void nvmtl_route_note_fallback(NSString *what, NSString *why)
{
    nvmtl_route_note(^(nvmtl_route_stats *s) { s->fallbacks++; nvmtl_route_stats_reason(s, what.UTF8String, why.UTF8String); });
}
// #619: spv was made for a function on the override list (entry index hit): marked, so a pipeline that uses it is built
// from SPIR-V as an override (nvmtl_route_render, _compute), and counted with its function.
static void nvmtl_route_mark_override(NSData *spv, id lib, NSString *stage, NSString *entry, NSData *bitcode, int hit)
{
    if (!spv || hit < 0) return;
    const unsigned line = gRouteOverride.e[hit].line;
    objc_setAssociatedObject(spv, &kNVMTLRouteOverride, @(line), OBJC_ASSOCIATION_RETAIN);
    objc_setAssociatedObject(spv, &kNVMTLRouteWhy, @NVMTL_ROUTE_OVERRIDE_WHY, OBJC_ASSOCIATION_RETAIN);
    uint8_t h[32]; const uint8_t *bc = NULL;
    if (bitcode.length) { CC_SHA256(bitcode.bytes, (CC_LONG)bitcode.length, h); bc = h; }
    const char *st = stage.UTF8String, *en = entry.UTF8String;
    nvmtl_route_note(^(nvmtl_route_stats *s) { nvmtl_route_stats_override(s, st, en, bc, line); });
    nvmtl_route_note_fn(lib, stage, entry, bc, nil, 0);
    nvlog("route override: %s (%s) takes the SPIR-V route (line %u)", en, st, line);
}
static int nvmtl_route_is_override(BigSurfMTLFunction *f)
{
    return f && f->_spirv && objc_getAssociatedObject(f->_spirv, &kNVMTLRouteOverride) != nil;
}

// ---- refusal records (#619 follow-up, nvmtl_route_fail.h) ------------------------------------------------------------
static os_unfair_lock gRouteFailLock = OS_UNFAIR_LOCK_INIT;
static nvmtl_route_fail_seen gRouteFailSeen;
// dir/name holding bytes, unless a regular file of that name is there (an AIR file is named by its content).
static int nvmtl_route_fail_put(const char *dir, const char *name, NSData *bytes)
{
    char path[1024]; struct stat st;
    if (bytes.length > NVMTL_ROUTE_FAIL_AIR_MAX || snprintf(path, sizeof path, "%s/%s", dir, name) >= (int)sizeof path) return -1;
    if (!lstat(path, &st)) return S_ISREG(st.st_mode) ? 0 : -1;
    return nvmtl_route_stats_write(dir, name, bytes.bytes, bytes.length);
}
// A compile the direct route refused (reason "[<code>...] <detail>"), recorded once per process: its AIR and its
// linked functions' AIR, and the record (nvmtl_route_fail.h). o: the bsn_options of a refused bsn_compile, else NULL;
// status: bsn_compile's return, else 0. Under spirv nothing is recorded. Runs only on a refusal.
static void nvmtl_route_fail_record(id lib, NSData *bitcode, NSString *entry, NSString *stage, NSData *rc,
                                    const bsn_options *o, NSArray<NVMTLRouteLinked *> *linked, NSString *reason, int status)
{
    if (!nvmtl_route_stats_enabled(nvmtl_shader_route())) return;
    const uint32_t nc = rc.length % sizeof(nvmtl_recipe_constant) ? 0 : (uint32_t)(rc.length / sizeof(nvmtl_recipe_constant));
    const nvmtl_recipe_constant *rcs = rc.bytes;
    // Every constant the compile took (a function's are not bounded by what a recipe holds).
    nvmtl_route_fail_constant *cs = nc ? calloc(nc, sizeof *cs) : NULL; nvmtl_route_fail_linked ls[16];
    if (nc && !cs) return;
    nvmtl_route_fail f = { 0 };
    f.n_constants = nc; f.constants = cs;
    for (uint32_t i = 0; i < f.n_constants; i++)
        cs[i] = (nvmtl_route_fail_constant){ rcs[i].index, rcs[i].type, rcs[i].length > NVMTL_RECIPE_CONSTANT_BYTES ? NVMTL_RECIPE_CONSTANT_BYTES : rcs[i].length, rcs[i].bytes };
    f.n_linked = linked.count > 16 ? 16 : (uint32_t)linked.count; f.linked = ls;
    for (uint32_t i = 0; i < f.n_linked; i++) {
        ls[i].symbol = linked[i]->_symbol.UTF8String; ls[i].function = linked[i]->_function.UTF8String;
        CC_SHA256(linked[i]->_bitcode.bytes, (CC_LONG)linked[i]->_bitcode.length, ls[i].sha);
    }
    if (bitcode.length) CC_SHA256(bitcode.bytes, (CC_LONG)bitcode.length, f.air_sha);
    f.air_bytes = bitcode.length;
    f.options = o; f.options_len = o ? offsetof(bsn_options, n_linked) : 0;
    f.stage = stage.UTF8String; f.entry = entry.UTF8String; f.reason = reason.UTF8String; f.status = status;
    uint8_t id[16]; nvmtl_route_fail_id(&f, id);
    os_unfair_lock_lock(&gRouteFailLock);
    const int admit = nvmtl_route_fail_admit(&gRouteFailSeen, id);
    os_unfair_lock_unlock(&gRouteFailLock);
    if (admit <= 0) { free(cs); return; }
    NSString *path = nil; NSData *key = nil;
    if (lib && nvmtl_library_origin(lib, &path, &key) && key.length == 32) { f.library = path.fileSystemRepresentation; f.library_sha = key.bytes; }
    char plugin[1200]; nvmtl_image_ident((const void *)nvmtl_image_ident, plugin, sizeof plugin);
    char *sp = strchr(plugin, ' '); if (sp) *sp = 0;
    f.program = getprogname(); f.pid = getpid(); f.uid = (unsigned)geteuid(); f.when = (long)time(NULL);
    f.route = nvmtl_route_name(nvmtl_shader_route()); f.plugin = plugin; f.frontend = gBsnLib.build_id[0] ? gBsnLib.build_id : NULL;
    // Where the route counter file goes: the spool when this process may create files there (asked without trying, so
    // no sandbox report), else (or when that fails) its own temporary directory.
    char own[1024], air[80], name[200]; const char *dirs[2]; int done = 0, e = 0;
    int nd = nvmtl_route_stats_dirs(NVMTL_ROUTE_STATS_DIR, nvmtl_sandbox_may_create, nvmtl_log_path(), own, sizeof own, dirs);
    char *text = malloc(NVMTL_ROUTE_FAIL_TEXT);
    if (!text || nvmtl_route_fail_name(id, f.program, f.uid, name, sizeof name)) nd = 0;
    pthread_mutex_lock(&gRouteWriteLock);
    for (int d = 0; d < nd && !done; d++) {
        if (bitcode.length) { nvmtl_route_air_name(f.air_sha, air); f.air_kept = !nvmtl_route_fail_put(dirs[d], air, bitcode); }
        for (uint32_t i = 0; i < f.n_linked; i++) { nvmtl_route_air_name(ls[i].sha, air); nvmtl_route_fail_put(dirs[d], air, linked[i]->_bitcode); }
        const int n = nvmtl_route_fail_format(&f, text, NVMTL_ROUTE_FAIL_TEXT);
        done = n >= 0 && !nvmtl_route_stats_write(dirs[d], name, text, (size_t)n);
        if (!done) e = n < 0 ? E2BIG : errno;
        else nvlog("route refusal: %s (%s) recorded as %s/%s", f.entry ?: "?", f.stage ?: "?", dirs[d], name);
    }
    pthread_mutex_unlock(&gRouteWriteLock);
    if (!done) nvlog("route refusal: %s (%s) not recorded (%s)", f.entry ?: "?", f.stage ?: "?", nd ? strerror(e) : "no folder");
    free(text); free(cs);
}
static NSData *nvmtl_route_entry_bitcode(BigSurfMTLFunction *fn)
{
    return [fn->_lib isKindOfClass:[BigSurfMTLLibrary class]] ? ((BigSurfMTLLibrary *)fn->_lib)->_fns[fn->_fname] : nil;
}
// A pipeline built from SPIR-V for a reason no compile of the function recorded: its module came another way
// (route.spirv-path, route.no-module) or the ICD refused the containers (icd.*).
static void nvmtl_route_fail_pipeline(BigSurfMTLFunction *fn, NSString *reason)
{
    if (!fn || !([reason hasPrefix:@"[route.spirv-path]"] || [reason hasPrefix:@"[route.no-module]"] || [reason hasPrefix:@"[icd."])) return;
    nvmtl_route_fail_record(fn->_lib, nvmtl_route_entry_bitcode(fn), fn->_fname, fn->_stage, fn->_rc, NULL, nil, reason, 0);
}
// "[<code>...] <detail>" with prefix put before the detail, the code kept.
static NSString *nvmtl_route_reason_in(NSString *prefix, NSString *reason)
{
    NSRange r = [reason hasPrefix:@"["] ? [reason rangeOfString:@"] "] : NSMakeRange(NSNotFound, 0);
    if (r.location == NSNotFound) return [NSString stringWithFormat:@"[uncoded] %@: %@", prefix, reason];
    return [NSString stringWithFormat:@"%@ %@: %@", [reason substringToIndex:r.location + 1], prefix, [reason substringFromIndex:r.location + 2]];
}

static NSCache *nvmtl_nir_memo(void) { static NSCache *c; static dispatch_once_t once; dispatch_once(&once, ^{ c = [NSCache new]; c.totalCostLimit = 64u << 20; }); return c; }
static NSCache *nvmtl_nir_refused(void) { static NSCache *c; static dispatch_once_t once; dispatch_once(&once, ^{ c = [NSCache new]; c.countLimit = 4096; }); return c; }
static _Atomic unsigned long gNirHit, gNirMiss, gNirRefused, gRouteFallbacks;
static _Atomic unsigned long gNirCompileAttempts;

// Adjacent same-process snapshots bracket frontend entries even if the on-disk spool has not changed.
// Hits, successful misses and refusals count their existing outcomes. A deferred compile still counts as an attempt.
static void nvmtl_nir_frame_stats(void)
{
    if (!nvmtl_route_stats_enabled(nvmtl_shader_route())) return;
    const unsigned long attempts = atomic_load_explicit(&gNirCompileAttempts, memory_order_relaxed);
    const uint64_t tick = mach_absolute_time();
    nvlog_uncapped("#428 frame stats nir: tick=%llu attempts=%lu hits=%lu misses=%lu refused=%lu",
                   tick, attempts, atomic_load_explicit(&gNirHit, memory_order_relaxed),
                   atomic_load_explicit(&gNirMiss, memory_order_relaxed),
                   atomic_load_explicit(&gNirRefused, memory_order_relaxed));
}


static NSString *nvmtl_str(id v) { return [v isKindOfClass:[NSString class]] ? v : nil; }
// #105 N4: the encoder's pixel-coordinate sampler states (sampler index string -> _pixelState) into bsn_options. NO and
// *why for a state bsn_options does not carry (a LOD bias, a min/max reduction, a name the plugin does not write).
static BOOL nvmtl_bsn_pixel_states(NSDictionary *states, bsn_options *o, NSString **why)
{
    for (NSString *k in states) {
        NSDictionary *st = [states[k] isKindOfClass:[NSDictionary class]] ? states[k] : nil;
        const NSInteger slot = [k isKindOfClass:[NSString class]] ? k.integerValue : -1;
        if (!st || slot < 0 || ![nvmtl_str(st[@"coordinates"]) isEqual:@"Pixel"] || [st[@"lod_bias"] floatValue] != 0 ||
            ![nvmtl_str(st[@"reduction"]) isEqual:@"WeightedAverage"]) {
            if (why) *why = [NSString stringWithFormat:@"[route.pixel-state] sampler(%@)'s pixel-coordinate state has a LOD bias, a reduction or a shape bsn_options does not carry", k];
            return NO;
        }
        const char *addr[3] = { nvmtl_str(st[@"address_mode_s"]).UTF8String, nvmtl_str(st[@"address_mode_t"]).UTF8String,
                                nvmtl_str(st[@"address_mode_r"]).UTF8String };
        if (nvmtl_bsn_pixel_sampler(o, (uint32_t)slot, nvmtl_str(st[@"min_filter"]).UTF8String, nvmtl_str(st[@"mag_filter"]).UTF8String,
                                    nvmtl_str(st[@"mip_filter"]).UTF8String, addr, nvmtl_str(st[@"border_color"]).UTF8String,
                                    nvmtl_str(st[@"compare_function"]).UTF8String, [st[@"max_anisotropy"] unsignedIntValue],
                                    [st[@"lod_min_clamp"] floatValue], [st[@"lod_max_clamp"] floatValue])) {
            if (why) *why = [NSString stringWithFormat:@"[route.pixel-state] sampler(%@)'s pixel-coordinate state names a mode bsn_options does not carry", k];
            return NO;
        }
    }
    return YES;
}

// #105 N4: one of a pipeline's linked functions as the NIR route takes it (bsn_linked_function): the symbol the linking
// function's visible-function references name (its specializedName, else its name), its name in its module, its bitcode.
@implementation NVMTLRouteLinked @end
static char kNVMTLRouteLinked;   // on a function nvmtl_route_link_stage made: its NVMTLRouteLinked list
static NSArray<NVMTLRouteLinked *> *nvmtl_route_linked_of(BigSurfMTLFunction *fn)
{
    return fn ? objc_getAssociatedObject(fn, &kNVMTLRouteLinked) : nil;
}
static NSData *nvmtl_bsn_module_with(id lib, NSData *bitcode, NSString *entry, NSString *stage, const nvmtl_recipe_constant *rcs,
                                     uint32_t nc, bsn_options o, NSArray<NVMTLRouteLinked *> *linked, BOOL *missed, NSString **why);
// #218: the frontend's linked-extern refusal of a function compiled without linked functions whose unresolved call is a
// visible-function reference. newFunctionWithName defers such a function to pipeline creation on this text
// (NVMTLObjects.m, ".MTL_VISIBLE_FN_REF,"), where nvmtl_route_link_stage compiles it with the pipeline's linked
// functions; the library-time compile is that deferral's probe, so it is neither a refusal nor a fallback.
static BOOL nvmtl_route_link_deferred(NSString *reason, NSUInteger nlinked)
{
    return !nlinked && [reason hasPrefix:@"[linked-extern"] && [reason rangeOfString:@".MTL_VISIBLE_FN_REF,"].location != NSNotFound;
}
// One AIR function -> container, through nircache. constants: the recipe constants (nvmtl_recipe_constant[]) when the
// function is specialized. kernels: local size and the 32 threadgroup(n) lengths. pixel: sampler(n) states with pixel
// coordinates (a pixel-sampler variant, #105 N4), or nil. linked: the pipeline's linked functions that resolve the
// function's visible-function references (nvmtl_route_link_stage), or nil. Returns nil and *why on a refusal; nil,
// *overridden (the entry, else -1) and *why for a function on the override list (#619).
static NSData *nvmtl_bsn_module(id lib, NSData *bitcode, NSString *entry, NSString *stage, NSData *rc, BOOL specialized,
                                const uint32_t local[3], const uint32_t lengths[32], int safe, NSDictionary *pixel,
                                NSArray<NVMTLRouteLinked *> *linked, BOOL *missed, int *overridden, NSString **why, unsigned extraFlags)
{
    if (missed) *missed = NO;
    // #619: a function on the override list is answered here, before the nircache key is made or looked up.
    const int hit = nvmtl_route_override_hit(entry, bitcode);
    if (overridden) *overridden = nvmtl_route_fn_override(nvmtl_shader_route(), hit) ? hit : -1;
    if (hit >= 0) { if (why) *why = @NVMTL_ROUTE_OVERRIDE_WHY; return nil; }
    if (!nvmtl_bsn_ready(why)) return nil;
    const int st = nvmtl_bsn_stage_of(stage.UTF8String);
    // #619 follow-up: the plugin's own refusals are recorded as the compiler's are (nvmtl_route_fail_record).
    NSString *own = nil;
    if (st < 0) own = [NSString stringWithFormat:@"[route.stage] a %@ function is not carried by the NIR route", stage ?: @"stageless"];
    else if (nvmtl_blob_kind(bitcode.bytes, bitcode.length) != NVMTL_BLOB_OTHER) own = @"[route.not-air] the library entry is not AIR bitcode";
    else if (specialized && (!rc || rc.length % sizeof(nvmtl_recipe_constant)))
        own = [NSString stringWithFormat:@"[route.constant-width] a function constant is wider than %d bytes", NVMTL_RECIPE_CONSTANT_BYTES];
    bsn_options o; nvmtl_bsn_options_for(st, local, lengths, st == BSN_STAGE_KERNEL ? 32 : 0, safe, &o);
    o.flags |= extraFlags;
    // #923: QuartzCore's capture shaders use a few fixed bindings. Keep the descriptor table for these entries so
    // ANV can push its values directly. The heap plus a pushed table address adds dependent memory reads per wave.
    unsigned resourceOpt = g_opt;
    if ([entry isEqualToString:@"fixed_vert_lph_spc"] || [entry isEqualToString:@"fixed_frag_lph_cph"]) {
        NSString *path = nil;
        NSData *key = nil;
        if (nvmtl_library_origin(lib, &path, &key) && [path.pathComponents containsObject:@"QuartzCore.framework"])
            resourceOpt &= ~(NVMTL_OPT_HEAP_TEX | NVMTL_OPT_TAB_PUSH | NVMTL_OPT_SAMP_HEAP);
    }
    /* #405 B2: sampled textures through the heap. A library's functions are compiled before its first pipeline, which
       is what creates the heap otherwise, so it is made here (once) when the bit asks for it. */
    if ((resourceOpt & NVMTL_OPT_HEAP_TEX) && g_dev && !ensure_descriptors() && nvmtl_vk_heap_textures()) o.flags |= BSN_OPT_HEAP_TEXTURES;
    /* #405 B3: vertex and fragment functions read the address table through the pushed address (kernels keep the
       buffer); every graphics layout carries the push ranges under the same bit */
    if ((resourceOpt & NVMTL_OPT_TAB_PUSH) && (st == BSN_STAGE_VERTEX || st == BSN_STAGE_FRAGMENT)) o.flags |= BSN_OPT_TABLE_PUSH;
    /* #405 B4: samplers through the sampler heap, made here like the texture heap */
    if ((resourceOpt & NVMTL_OPT_SAMP_HEAP) && g_dev && !ensure_descriptors() && nvmtl_vk_heap_samplers()) o.flags |= BSN_OPT_HEAP_SAMPLERS;
    /* #923 SM3 D2: per-operation exactness from the AIR fast-math flags */
    if (g_opt & NVMTL_OPT_FP_CONTRACT) o.flags |= BSN_OPT_FP_CONTRACT;
    /* #923 SM3 D3: constant buffers as reorderable constant loads */
    if (g_opt & NVMTL_OPT_CONST_REORDER) o.flags |= BSN_OPT_CONSTANT_REORDER;
    /* #923 SM3 D1: the fp16 float controls only where the shader has half ALU operations */
    if (g_opt & NVMTL_OPT_FP16_MODE_ON_USE) o.flags |= BSN_OPT_FP16_MODE_ON_USE;
    if (!own && pixel.count && !nvmtl_bsn_pixel_states(pixel, &o, &own) && !own) own = @"[route.pixel-state] no reason given";
    if (own) {
        nvmtl_route_fail_record(lib, bitcode, entry, stage, specialized ? rc : nil, NULL, linked, own, 0);
        if (why) *why = own;
        return nil;
    }
    const uint32_t nl = (uint32_t)linked.count;
    bsn_linked_function *lt = nl ? calloc(nl, sizeof *lt) : NULL;
    if (nl && !lt) { if (why) *why = @"[route.no-memory] linked function table allocation failed"; return nil; }
    for (uint32_t i = 0; i < nl; i++)
        lt[i] = (bsn_linked_function){ linked[i]->_symbol.UTF8String, linked[i]->_function.UTF8String, linked[i]->_bitcode.bytes, linked[i]->_bitcode.length };
    o.n_linked = nl; o.linked = lt;
    NSData *made = nvmtl_bsn_module_with(lib, bitcode, entry, stage, specialized ? rc.bytes : NULL, specialized ? (uint32_t)(rc.length / sizeof(nvmtl_recipe_constant)) : 0,
                                         o, linked, missed, why);
    free(lt);
    return made;
}
static NSData *nvmtl_bsn_module_with(id lib, NSData *bitcode, NSString *entry, NSString *stage, const nvmtl_recipe_constant *rcs,
                                     uint32_t nc, bsn_options o, NSArray<NVMTLRouteLinked *> *linked, BOOL *missed, NSString **why)
{
    const int st = nvmtl_bsn_stage_of(stage.UTF8String);
    const BOOL bound = (o.flags & BSN_OPT_BOUND_CONSTANT_LOADS) != 0;
    nvmtl_bsn_lib *frontend = bound ? nvmtl_bsn_bound_lib() : &gBsnLib;
    if (!frontend) return nil;
    const char *layer = bound ? "nircache-a32" : "nircache";
    // Key: frontend tag (dylib digest + build id, in the file name), stage, entry, bitcode, constants, options.
    uint8_t key[32], bc[32]; CC_SHA256(bitcode.bytes, (CC_LONG)bitcode.length, bc);
    CC_SHA256_CTX k; CC_SHA256_Init(&k);
    const uint32_t head[2] = { BSN_ADAPTER_VERSION, (uint32_t)st };
    CC_SHA256_Update(&k, "bsn-n1", 6); CC_SHA256_Update(&k, head, sizeof head); CC_SHA256_Update(&k, bc, sizeof bc);
    const char *en = entry.UTF8String ?: ""; CC_SHA256_Update(&k, en, (CC_LONG)strlen(en) + 1);
    for (uint32_t i = 0; i < nc; i++) {
        const uint32_t h3[3] = { rcs[i].index, rcs[i].type, rcs[i].length };
        CC_SHA256_Update(&k, h3, sizeof h3); CC_SHA256_Update(&k, rcs[i].bytes, rcs[i].length > NVMTL_RECIPE_CONSTANT_BYTES ? NVMTL_RECIPE_CONSTANT_BYTES : rcs[i].length);
    }
    // The options as a caller before linked functions passed them (their size field too), so a function without linked
    // functions keeps its nircache key; the linked functions' content follows.
    bsn_options ko = o; ko.size = (uint32_t)offsetof(bsn_options, n_linked);
    CC_SHA256_Update(&k, &ko, offsetof(bsn_options, n_linked));
    for (NVMTLRouteLinked *l in linked) {
        uint8_t ld[32]; CC_SHA256(l->_bitcode.bytes, (CC_LONG)l->_bitcode.length, ld); CC_SHA256_Update(&k, ld, sizeof ld);
        const char *ls = l->_symbol.UTF8String ?: "", *lfn = l->_function.UTF8String ?: "";
        CC_SHA256_Update(&k, ls, (CC_LONG)strlen(ls) + 1); CC_SHA256_Update(&k, lfn, (CC_LONG)strlen(lfn) + 1);
    }
    CC_SHA256_Final(key, &k);
    char name[256];
    if (nvmtl_nircache_name(key, stage.UTF8String, frontend->tag, name, sizeof name)) { if (why) *why = @"[route.cache-name] cache name overflow"; return nil; }
    NSString *memoKey = @(name), *dir = nvmtl_nircache_dir();
    if (bound && dir) {
        dir = [[dir stringByDeletingLastPathComponent] stringByAppendingPathComponent:@(layer)];
#ifdef NVMTL_HOST_A32_PREFILL
        if (getenv("NVMTL_HOST_A32_PREFILL") && !nvmtl_dir_writable(dir)) dir = nil;
#endif
    }
    NSString *path = dir ? [dir stringByAppendingPathComponent:memoKey] : nil;
    NSData *hit = [nvmtl_nir_memo() objectForKey:memoKey];
    if (hit) { gNirHit++; nvmtl_route_note(^(nvmtl_route_stats *s) { nvmtl_route_stats_hit(s, NVMTL_NIR_CACHE_HIT_MEMO); }); nvmtl_route_note_fn(lib, stage, entry, bc, bitcode, 1); return hit; }
    NSString *refused = [nvmtl_nir_refused() objectForKey:memoKey];
    if (refused) { if (why) *why = refused; return nil; }
    // Even a sandbox with no writable cache may read the shared layer. A direct shared path is read-only here;
    // publication below still uses only `path` (the process's writable directory, or the root fill's own directory).
    const char *root = nvmtl_store_root();
    NSString *readPath = path ?: (root ? [[@(root) stringByAppendingPathComponent:@(layer)] stringByAppendingPathComponent:memoKey] : nil);
    int source = 0;
    hit = nvmtl_cache_read(readPath, layer, nvmtl_nircache_accept_current, &source);
    if (hit) {
        const BOOL shared = source == 2 || !path;
        gNirHit++; if (!shared) nvmtl_touch_file(path.fileSystemRepresentation);
        nvmtl_route_note(^(nvmtl_route_stats *s) { nvmtl_route_stats_hit(s, shared ? NVMTL_NIR_CACHE_HIT_SHARED : NVMTL_NIR_CACHE_HIT_OWN); });
        nvmtl_route_note_fn(lib, stage, entry, bc, bitcode, 1);
        [nvmtl_nir_memo() setObject:hit forKey:memoKey cost:hit.length];
        nvlog("nir: %s (%s) -> %lu B container (nircache%s)", en, stage.UTF8String, (unsigned long)hit.length, shared ? " shared" : "");
        return hit;
    }
    if (bound) {
#ifdef NVMTL_HOST_A32_PREFILL
        if (!getenv("NVMTL_HOST_A32_PREFILL")) return nil;
#else
        return nil;
#endif
    }
    void *bytes = NULL; size_t len = 0;
    // A function's constants are not bounded by what a spooled recipe holds (VTMTSComputeFunction1x1 sets 242).
    bsn_constant *cs = nc ? calloc(nc, sizeof *cs) : NULL;
    if (nc && !cs) { if (why) *why = @"[route.no-memory] no memory for the function constants"; return nil; }
    for (uint32_t i = 0; i < nc; i++) cs[i] = (bsn_constant){ rcs[i].index, rcs[i].type, rcs[i].bytes, rcs[i].length };
    char e[1024] = { 0 }; const uint64_t t0 = clock_gettime_nsec_np(CLOCK_MONOTONIC_RAW);
    atomic_fetch_add_explicit(&gNirCompileAttempts, 1, memory_order_relaxed);
    const int r = frontend->compile(bitcode.bytes, bitcode.length, en, (uint32_t)st, cs, nc, &o, &bytes, &len, e, sizeof e);
    free(cs);
    const uint64_t took = clock_gettime_nsec_np(CLOCK_MONOTONIC_RAW) - t0; const int ok = r == BSN_OK && bytes;
    nvmtl_route_note(^(nvmtl_route_stats *s) { nvmtl_route_stats_compile(s, en, took); if (ok) s->nc_miss++; });
    if (r != BSN_OK || !bytes) {
        // #619 follow-up: the frontend's text starts with its code ("[<code> @<site>] ", bsn.h); an older one's gets
        // its status's.
        NSString *text = e[0] ? [NSString stringWithUTF8String:e] : nil;
        NSString *reason = [text hasPrefix:@"["] ? text : [NSString stringWithFormat:@"[%s] bsn_compile %d: %@", nvmtl_route_fail_status_code(r), r,
                                                                                        text ?: @"no reason given"];
        [nvmtl_nir_refused() setObject:reason forKey:memoKey];
        // #362: a visible-function caller is the expected deferral to pipeline creation (#218), not a refusal.
        const BOOL deferred = nvmtl_route_link_deferred(reason, linked.count);
        nvmtl_route_note(^(nvmtl_route_stats *s) { if (deferred) s->nc_deferred++; else s->nc_refused++; });
        if (!deferred) {
            nvmtl_route_fail_record(lib, bitcode, entry, stage, nc ? [NSData dataWithBytesNoCopy:(void *)rcs length:nc * sizeof *rcs freeWhenDone:NO] : nil,
                                    &o, linked, reason, r);
            gNirRefused++;
        }
        if (why) *why = reason;
        return nil;
    }
    NSData *c = [NSData dataWithBytes:bytes length:len];
    frontend->release(bytes, len);
    if (nvmtl_blob_kind(c.bytes, c.length) != NVMTL_BLOB_CONTAINER || bsn_container_view(c.bytes, c.length, gBsnLib.build_id, NULL, NULL, NULL, NULL)) {
        if (why) *why = @"[route.container] bsn_compile returned no container of this build"; return nil; }
    if (path) nvmtl_cache_io_write(path.fileSystemRepresentation, c.bytes, c.length);
    [nvmtl_nir_memo() setObject:c forKey:memoKey cost:c.length];
    nvmtl_route_note_fn(lib, stage, entry, bc, bitcode, 1);
    const unsigned long m = ++gNirMiss;
    nvlog("nir: %s (%s) -> %lu B container in %.1f ms [nircache %lu hit, %lu miss, %lu refused]", en, stage.UTF8String,
          (unsigned long)c.length, (clock_gettime_nsec_np(CLOCK_MONOTONIC_RAW) - t0) / 1e6, (unsigned long)gNirHit, m, (unsigned long)gNirRefused);
    if (missed) *missed = YES;
    return c;
}

// ---- the compile seam ------------------------------------------------------------------------------------------------
static char kNVMTLRouteTwin;  // on a container function: its SPIR-V twin (nvmtl_route_spirv_twin)
static NSString *nvmtl_route_why(BigSurfMTLFunction *f)
{
    NSString *w = f->_spirv ? objc_getAssociatedObject(f->_spirv, &kNVMTLRouteWhy) : nil;
    return w ?: f->_spirv.length ? @"[route.spirv-path] its module is SPIR-V from a path the NIR route does not carry" : @"[route.no-module] it has no module";
}
// The one place a library entry becomes a module (#105 N6.3). specialized: newFunctionWithName:constantValues: with
// constants (idx/sz/pay/constants/rc as nvmtl_translate_with_fc_cached takes them); otherwise the entry as
// nvmtl_compile_library_entry takes it. air may be nil for the specialized call (the NIR route fetches the bitcode).
NSData *nvmtl_shader_module(id lib, NSString *name, NSString *stage, NSString *ll, NSData *air, NSDictionary *constants,
                            const uint32_t *idx, const uint32_t *sz, const uint8_t *const *pay, size_t n, NSData *rc,
                            BOOL specialized, NSString **why)
{
    const int route = nvmtl_shader_route();
    if (route == NVMTL_ROUTE_SPIRV)
        return specialized ? nvmtl_translate_with_fc_cached(ll, stage, name, constants, idx, sz, pay, n, lib, rc, why)
                           : nvmtl_compile_library_entry_recorded(lib, air, ll, stage, name, why);
    NSData *bitcode = air ?: ([lib isKindOfClass:[BigSurfMTLLibrary class]] ? ((BigSurfMTLLibrary *)lib)->_fns[name] : nil);
    static const uint32_t one[3] = { 1, 1, 1 }, zero[32] = { 0 };
    NSString *refusal = nil; BOOL missed = NO; int ov = -1;
    NSData *c = nvmtl_bsn_module(lib, bitcode, name, stage, rc, specialized, one, zero, 0, nil, nil, &missed, &ov, &refusal, 0);
    if (!c && ov < 0 && nvmtl_route_link_deferred(refusal, 0)) {   // #218: made at pipeline creation, by either nir route
        nvlog("nir: %s (%s) calls visible functions - its module is made at pipeline creation with the pipeline's linked functions",
              name.UTF8String, stage.UTF8String);
        if (why) *why = refusal;
        return nil;
    }
    if (ov < 0) nvmtl_route_note(^(nvmtl_route_stats *s) { if (c) s->fn_nir++; else if (route == NVMTL_ROUTE_NIR) s->refusals++; else s->fn_spirv++; });
    if (c) {
        // As the SPIR-V route records (an unspecialized entry as an entry recipe, #620); on a hit too (#721, once per
        // process). #725: VideoToolbox's VTMTSComputeFunction* declare function constants and are made unspecialized,
        // so without the entry recipe the census sees them only with their constants unset.
        if (specialized) nvmtl_recipe_spool(lib, name, stage, rc, NVMTL_RECIPE_FC, nil);
        else nvmtl_recipe_spool(lib, name, stage, [NSData data], NVMTL_RECIPE_ENTRY, nil);
        return c;
    }
    if (ov >= 0) {   // #619: on the override list: the SPIR-V route's module, under nir as under nir-fallback
        NSData *spv = specialized ? nvmtl_translate_with_fc_cached(ll, stage, name, constants, idx, sz, pay, n, lib, rc, why)
                                  : nvmtl_compile_library_entry_recorded(lib, air ?: bitcode, ll, stage, name, why);
        nvmtl_route_mark_override(spv, lib, stage, name, bitcode ?: air, ov);
        return spv;
    }
    const BOOL noLib = !nvmtl_bsn_ready(NULL);
    if (route == NVMTL_ROUTE_NIR) {
        nvlog("nir: %s (%s) REFUSED by the NIR route (bigsurf_shader_compiler=nir): %s", name.UTF8String, stage.UTF8String, refusal.UTF8String);
        if (why) *why = [NSString stringWithFormat:@"NIR route (bigsurf_shader_compiler=nir): %@", refusal];
        return nil;
    }
    if (!noLib) nvlog("nir-fallback: %s (%s) refused by the NIR route (%s) - its module is SPIR-V; a pipeline that uses it is built from SPIR-V",
                      name.UTF8String, stage.UTF8String, refusal.UTF8String);
    NSData *spv = specialized ? nvmtl_translate_with_fc_cached(ll, stage, name, constants, idx, sz, pay, n, lib, rc, why)
                              : nvmtl_compile_library_entry_recorded(lib, air ?: bitcode, ll, stage, name, why);
    if (spv && refusal) objc_setAssociatedObject(spv, &kNVMTLRouteWhy, refusal, OBJC_ASSOCIATION_RETAIN);
    if (spv) nvmtl_route_note_fn(lib, stage, name, NULL, bitcode ?: air, 0);
    return spv;
}

// #105 N4: under a nir route, a function whose visible-function references (deferred to pipeline creation, _needsLink)
// the pipeline's linked functions resolve, as one container: the frontend clones each linked function into the module
// (air/link_visible.cpp), as the SPIR-V route links their AIR text (nvmtl_link_stage). nil and *why when the NIR route
// does not carry the link; nil without a reason under spirv.
BigSurfMTLFunction *nvmtl_route_link_stage(BigSurfMTLFunction *fn, NSArray *cands, int *overridden, NSString **why)
{
    if (overridden) *overridden = -1;
    if (nvmtl_shader_route() == NVMTL_ROUTE_SPIRV) return nil;
    BigSurfMTLLibrary *lib = [fn->_lib isKindOfClass:[BigSurfMTLLibrary class]] ? fn->_lib : nil;
    NSData *bitcode = lib ? lib->_fns[fn->_fname] : nil;
    if (!bitcode) { if (why) *why = @"[route.link-no-entry] the linking function has no library entry"; return nil; }
    NSMutableArray<NVMTLRouteLinked *> *linked = [NSMutableArray arrayWithCapacity:cands.count];
    for (id c in cands) {
        if (![c isKindOfClass:[BigSurfMTLFunction class]]) {
            NSString *w = [NSString stringWithFormat:@"[route.link-foreign] linked function %@ is not this driver's", [c name]];
            nvmtl_route_fail_record(lib, bitcode, fn->_fname, fn->_stage, fn->_rc, NULL, nil, w, 0);
            if (why) *why = w; return nil; }
        BigSurfMTLFunction *cf = (BigSurfMTLFunction *)c;
        BigSurfMTLLibrary *cl = [cf->_lib isKindOfClass:[BigSurfMTLLibrary class]] ? cf->_lib : nil;
        NSData *cb = nvmtl_library_bitcode(cl, cf->_fname);
        NSString *w = !cb ? [NSString stringWithFormat:@"[route.link-no-entry] linked function %@ has no library entry", cf->_fname]
                    : cf->_fc.count ? [NSString stringWithFormat:@"[route.link-specialized] linked function %@ is specialized with function constants", cf->_fname] : nil;
        if (w) { nvmtl_route_fail_record(lib, bitcode, fn->_fname, fn->_stage, fn->_rc, NULL, nil, w, 0); if (why) *why = w; return nil; }
        NVMTLRouteLinked *l = [NVMTLRouteLinked new];
        l->_symbol = cf->_specName.length ? cf->_specName : cf->_fname; l->_function = cf->_fname; l->_bitcode = cb; l->_lib = cl;
        [linked addObject:l];
    }
    static const uint32_t one[3] = { 1, 1, 1 }, zero[32] = { 0 };
    BOOL missed = NO; NSString *refusal = nil; int ov = -1;
    NSData *c = nvmtl_bsn_module(lib, bitcode, fn->_fname, fn->_stage, fn->_rc, fn->_fc.count > 0, one, zero, 0, nil, linked, &missed, &ov, &refusal, 0);
    if (ov >= 0) { if (overridden) *overridden = ov; if (why) *why = refusal; return nil; }   // #619: linked as SPIR-V by the caller
    nvmtl_route_note(^(nvmtl_route_stats *s) { if (c) s->fn_nir++; else if (nvmtl_shader_route() == NVMTL_ROUTE_NIR) s->refusals++; else s->fn_spirv++; });
    if (!c) { if (why) *why = refusal; return nil; }
    // #168/#189: a function deferred to pipeline creation (nvmtl_shader_module returns before its recipe line) records
    // its recipe here, with the function's own constants, as that line does, and (#722) the linked functions the
    // container was compiled with; an unspecialized one records an entry recipe with them. On a hit too (#721).
    if (fn->_fc.count) nvmtl_recipe_spool_linked(lib, fn->_fname, fn->_stage, fn->_rc, NVMTL_RECIPE_FC, nil, linked);
    else nvmtl_recipe_spool_linked(lib, fn->_fname, fn->_stage, [NSData data], NVMTL_RECIPE_ENTRY, nil, linked);
    nvlog("nir: \"%s\" (%s) linked with %lu function(s) -> %lu B container%s", fn->_fname.UTF8String, fn->_stage.UTF8String,
          (unsigned long)linked.count, (unsigned long)c.length, missed ? "" : " (nircache)");
    BigSurfMTLFunction *nf = [BigSurfMTLFunction new];
    nf->_spirv = c; nf->_fname = fn->_fname; nf->_stage = fn->_stage; nf->_air = fn->_air; nf->_fc = fn->_fc; nf->_rc = fn->_rc;
    nf->_lib = fn->_lib; nf->_fcv = fn->_fcv; nf->_specName = fn->_specName; nf->_label = fn->_label;
    objc_setAssociatedObject(nf, &kNVMTLRouteLinked, linked, OBJC_ASSOCIATION_RETAIN);
    return nf;
}
// nir-fallback: the SPIR-V link of a linked container becomes its twin (nvmtl_route_spirv_twin); a SPIR-V link the NIR
// route refused keeps the reason for the fallback line (nvmtl_route_why).
void nvmtl_route_link_twin(BigSurfMTLFunction *fn, BigSurfMTLFunction *spirv)
{
    if (fn && spirv) objc_setAssociatedObject(fn, &kNVMTLRouteTwin, spirv, OBJC_ASSOCIATION_RETAIN);
}
void nvmtl_route_link_why(BigSurfMTLFunction *spirv, NSString *why)
{
    if (spirv->_spirv.length && why) objc_setAssociatedObject(spirv->_spirv, &kNVMTLRouteWhy, why, OBJC_ASSOCIATION_RETAIN);
}
// #619: the SPIR-V link of fn, a function on the override list (entry hit, from nvmtl_route_link_stage).
void nvmtl_route_link_override(BigSurfMTLFunction *fn, BigSurfMTLFunction *spirv, int hit)
{
    BigSurfMTLLibrary *lib = [fn->_lib isKindOfClass:[BigSurfMTLLibrary class]] ? fn->_lib : nil;
    if (spirv->_spirv.length) nvmtl_route_mark_override(spirv->_spirv, lib, fn->_stage, fn->_fname, lib ? lib->_fns[fn->_fname] : nil, hit);
}

// ---- SPIR-V twins (nir-fallback) -------------------------------------------------------------------------------------
// The SPIR-V module the spirv route makes for a function whose module is a container.
static NSData *nvmtl_route_spirv_of(BigSurfMTLFunction *fn, int overridden, NSString **why)
{
    if (!nvmtl_route_twin_allowed(nvmtl_shader_route(), overridden)) { if (why) *why = @"the NIR route builds no SPIR-V (bigsurf_shader_compiler=nir)"; return nil; }
    BigSurfMTLLibrary *lib = [fn->_lib isKindOfClass:[BigSurfMTLLibrary class]] ? fn->_lib : nil;
    if (!lib || !fn->_air) { if (why) *why = @"the function has no library entry to translate"; return nil; }
    if (!fn->_fc.count) {
        NSData *spv = nvmtl_compile_library_entry_recorded(lib, lib->_fns[fn->_fname], fn->_air, fn->_stage, fn->_fname, why);
        if (spv) nvmtl_route_note_fn(lib, fn->_stage, fn->_fname, NULL, lib->_fns[fn->_fname], 0);
        return spv;
    }
    const size_t cap = fn->_fc.count; size_t n = 0;
    uint32_t *idx = calloc(cap, sizeof *idx), *sz = calloc(cap, sizeof *sz); const uint8_t **pay = calloc(cap, sizeof *pay);
    NSMutableArray<NSData *> *keep = [NSMutableArray arrayWithCapacity:cap];
    for (NSString *k in fn->_fc) {
        NSArray *a = fn->_fc[k];
        if (!idx || !sz || !pay || ![a isKindOfClass:[NSArray class]] || !a.count) { n = SIZE_MAX; break; }
        NSMutableData *b = [NSMutableData dataWithLength:a.count];
        for (NSUInteger j = 0; j < a.count; j++) ((uint8_t *)b.mutableBytes)[j] = (uint8_t)[a[j] unsignedCharValue];
        [keep addObject:b]; idx[n] = (uint32_t)k.integerValue; sz[n] = (uint32_t)a.count; pay[n] = b.bytes; n++;
    }
    NSData *spv = n == SIZE_MAX ? nil : nvmtl_translate_with_fc_cached(fn->_air, fn->_stage, fn->_fname, fn->_fc, idx, sz, pay, n, lib, fn->_rc, why);
    if (n == SIZE_MAX && why) *why = @"a function constant cannot be carried to the SPIR-V route";
    free(idx); free(sz); free(pay);
    if (spv) nvmtl_route_note_fn(lib, fn->_stage, fn->_fname, NULL, lib->_fns[fn->_fname], 0);
    return spv;
}
// fn itself when its module is not a container; else a copy holding the SPIR-V module (kept on fn), or nil.
// overridden: for a pipeline built from SPIR-V because of the override list (#619), which makes twins under nir too.
static BigSurfMTLFunction *nvmtl_route_spirv_twin(BigSurfMTLFunction *fn, int overridden, NSString **why)
{
    if (nvmtl_blob_kind(fn->_spirv.bytes, fn->_spirv.length) != NVMTL_BLOB_CONTAINER) return fn;
    BigSurfMTLFunction *t = objc_getAssociatedObject(fn, &kNVMTLRouteTwin);
    if (t) return t;
    NSData *spv = nvmtl_route_spirv_of(fn, overridden, why);
    if (!spv) return nil;
    t = [BigSurfMTLFunction new];
    t->_spirv = spv; t->_fname = fn->_fname; t->_stage = fn->_stage; t->_air = fn->_air; t->_fc = fn->_fc; t->_embedded = fn->_embedded;
    memcpy(t->_bcHash, fn->_bcHash, sizeof t->_bcHash); t->_bcHashed = fn->_bcHashed;
    t->_airNames = fn->_airNames; t->_arguments = fn->_arguments; t->_lib = fn->_lib; t->_fcv = fn->_fcv;
    t->_specName = fn->_specName; t->_needsLink = NO; t->_rc = fn->_rc; t->_label = fn->_label; t->_sassKernel = fn->_sassKernel;
    @synchronized (fn) {
        BigSurfMTLFunction *won = objc_getAssociatedObject(fn, &kNVMTLRouteTwin);
        if (won) return won;
        objc_setAssociatedObject(fn, &kNVMTLRouteTwin, t, OBJC_ASSOCIATION_RETAIN);
    }
    return t;
}
// The SPIR-V a pixel-sampler variant of fn starts from (nvmtl_translate_samplers): a container's twin under
// nir-fallback; under nir such a variant is not carried.
NSData *nvmtl_route_spirv_module(BigSurfMTLFunction *fn, NSString **why)
{
    BigSurfMTLFunction *t = nvmtl_route_spirv_twin(fn, 0, why);
    if (!t && why) *why = [NSString stringWithFormat:@"pixel-coordinate sampler variant of a NIR pipeline: %@", *why];
    return t ? t->_spirv : nil;
}

// ---- post-tessellation vertex functions (#218, #362) ------------------------------------------------------------------
// loginwindow makes post-tessellation vertex functions (commonprofile_vert*) on every boot and never builds a pipeline
// from them. The NIR route does not carry that stage (frontend BSN_E_TESSELLATION), so a nir route holds such an entry
// back at newFunctionWithName: no module, no refusal, no fallback. A pipeline made from it is decided here.
static __thread int gTessNoHold;   // set while nvmtl_route_tess_pipeline makes the function again on the old path
static char kNVMTLTessTwin;        // on a held function: the function made again under nir-fallback
BOOL nvmtl_route_tess_hold(NSString *ll, NSString *name, NSString *stage)
{
    return !gTessNoHold && nvmtl_shader_route() != NVMTL_ROUTE_SPIRV && [stage isEqualToString:@"vertex"] && nvmtl_air_post_tess(ll, name, NULL) != 0;
}
int nvmtl_route_tess_pipeline(BigSurfMTLFunction *__strong *vf, NSError **err)
{
    BigSurfMTLFunction *fn = *vf;
    if (!fn->_tessHeld) return 0;
    if (nvmtl_shader_route() == NVMTL_ROUTE_NIR) {
        nvmtl_route_note(^(nvmtl_route_stats *s) { s->refusals++; });
        nvmtl_fail(err, [NSString stringWithFormat:@"pipeline: REFUSED under bigsurf_shader_compiler=nir - vertex stage %@: "
                         "[tessellation] post-tessellation vertex function: the NIR route carries no tessellation stage", fn->_fname]);
        return -1;
    }
    BigSurfMTLFunction *t;
    @synchronized (fn) {
        t = objc_getAssociatedObject(fn, &kNVMTLTessTwin);
        if (!t) {
            BigSurfMTLLibrary *lib = [fn->_lib isKindOfClass:[BigSurfMTLLibrary class]] ? fn->_lib : nil;
            NSError *e = nil;
            gTessNoHold++;   // the old path: the NIR route refuses it and nir-fallback makes SPIR-V, counted as before
            id made = !lib ? nil : fn->_fcv ? [lib newFunctionWithName:fn->_fname constantValues:fn->_fcv error:&e] : [lib newFunctionWithName:fn->_fname];
            gTessNoHold--;
            t = [made isKindOfClass:[BigSurfMTLFunction class]] && !nvmtl_function_refusal(made) ? made : nil;   // #891
            if (!t && nvmtl_function_refusal(made))
                e = [NSError errorWithDomain:MTLLibraryErrorDomain code:MTLLibraryErrorCompileFailure
                                    userInfo:@{NSLocalizedDescriptionKey: nvmtl_function_refusal(made)}];
            if (!t) { nvmtl_fail(err, [NSString stringWithFormat:@"pipeline: nir-fallback could not make the post-tessellation function %@: %@",
                                       fn->_fname, e.localizedDescription ?: @"no function"]); return -1; }
            t->_label = fn->_label;
            objc_setAssociatedObject(fn, &kNVMTLTessTwin, t, OBJC_ASSOCIATION_RETAIN);
        }
    }
    *vf = t;
    return 0;
}

// ---- render pipelines ------------------------------------------------------------------------------------------------
static int nvmtl_route_render_spirv(BigSurfMTLFunction *__strong *vf, BigSurfMTLFunction *__strong *ff, int noFrag,
                                    NSString *stage, NSString *reason, int overridden, NSError **err)
{
    NSString *e = nil;
    BigSurfMTLFunction *v = nvmtl_route_spirv_twin(*vf, overridden, &e), *f = noFrag ? *ff : (v ? nvmtl_route_spirv_twin(*ff, overridden, &e) : nil);
    if (!v || !f) {
        if (err) nvmtl_fail(err, [NSString stringWithFormat:@"pipeline: nir-fallback could not build %@ / %@ from SPIR-V: %@", (*vf)->_fname, (*ff)->_fname, e]);
        else nvlog("nir-fallback: pipeline %s / %s could not be built from SPIR-V: %s", (*vf)->_fname.UTF8String, (*ff)->_fname.UTF8String, e.UTF8String);
        return -1;
    }
    *vf = v; *ff = f;
    if (overridden) {   // #619: not a fallback; the functions are counted on the override= lines
        nvmtl_route_note(^(nvmtl_route_stats *s) { s->pipelines_override++; });
        nvlog("route override: pipeline %s / %s built whole from SPIR-V: %s stage is on the override list", v->_fname.UTF8String ?: "?",
              f->_fname.UTF8String ?: "?", stage.UTF8String);
        return 0;
    }
    const unsigned long k = ++gRouteFallbacks;
    nvmtl_route_note_fallback([NSString stringWithFormat:@"%@ / %@ (%@)", v->_fname, f->_fname, stage], reason);
    nvlog("nir-fallback: pipeline %s / %s built whole from SPIR-V [fallback %lu]: %s stage: %s", v->_fname.UTF8String ?: "?",
          f->_fname.UTF8String ?: "?", k, stage.UTF8String, reason.UTF8String);
    return 0;
}
// Before a render pipeline is built under a nir route: all containers (and the stub) go on; otherwise nir refuses the
// pipeline and nir-fallback swaps every container stage for its SPIR-V twin. 0 to go on.
int nvmtl_route_render(BigSurfMTLFunction *__strong *vf, BigSurfMTLFunction *__strong *ff, int noFrag, NSError **err)
{
    const int route = nvmtl_shader_route();
    const int kind[2] = { nvmtl_blob_kind((*vf)->_spirv.bytes, (*vf)->_spirv.length), nvmtl_blob_kind((*ff)->_spirv.bytes, (*ff)->_spirv.length) };
    const unsigned ov = (nvmtl_route_is_override(*vf) ? 1u : 0u) | (!noFrag && nvmtl_route_is_override(*ff) ? 2u : 0u);
    const int d = nvmtl_route_pipeline_ov(route, kind, 2, noFrag ? 2u : 0u, ov);
    if (d == NVMTL_PIPE_NIR || d == NVMTL_PIPE_SPIRV) return 0;
    BigSurfMTLFunction *bad = kind[0] != NVMTL_BLOB_CONTAINER ? *vf : *ff;
    NSString *stage = bad == *vf ? @"vertex" : @"fragment";
    if (d == NVMTL_PIPE_OVERRIDE)
        return nvmtl_route_render_spirv(vf, ff, noFrag, [NSString stringWithFormat:@"%@ %@", stage, bad->_fname], @NVMTL_ROUTE_OVERRIDE_WHY, 1, err);
    if (d == NVMTL_PIPE_REFUSE) {
        nvmtl_route_note(^(nvmtl_route_stats *s) { s->refusals++; });
        nvmtl_fail(err, [NSString stringWithFormat:@"pipeline: REFUSED under bigsurf_shader_compiler=nir - %@ stage %@: %@", stage, bad->_fname, nvmtl_route_why(bad)]);
        return -1;
    }
    NSString *why = nvmtl_route_why(bad);
    nvmtl_route_fail_pipeline(bad, why);
    return nvmtl_route_render_spirv(vf, ff, noFrag, [NSString stringWithFormat:@"%@ %@", stage, bad->_fname], why, 0, err);
}
// After vkCreateGraphicsPipelines failed on containers: nir-fallback rebuilds from SPIR-V (1 = rebuild with *vf, *ff).
int nvmtl_route_render_retry(BigSurfMTLFunction *__strong *vf, BigSurfMTLFunction *__strong *ff, int noFrag)
{
    if (!nvmtl_route_retry_spirv(nvmtl_shader_route())) return 0;
    if (nvmtl_blob_kind((*vf)->_spirv.bytes, (*vf)->_spirv.length) != NVMTL_BLOB_CONTAINER) return 0;
    NSString *why = @"[icd.pipeline] the ICD did not build the containers";
    nvmtl_route_fail_pipeline(*vf, why);
    if (!noFrag) nvmtl_route_fail_pipeline(*ff, why);
    return !nvmtl_route_render_spirv(vf, ff, noFrag, @"both", why, 0, NULL);
}
// #105 N4: a render stage's pixel-sampler variant as a container: the function again with its sampler(n) states
// (bsn_options.pixel_samplers); a stage without states keeps its container.
static NSData *nvmtl_route_pixel_container(BigSurfMTLFunction *fn, NSDictionary *states, NSString **why)
{
    if (!states.count) return fn->_spirv;
    BigSurfMTLLibrary *lib = [fn->_lib isKindOfClass:[BigSurfMTLLibrary class]] ? fn->_lib : nil;
    static const uint32_t one[3] = { 1, 1, 1 }, zero[32] = { 0 };
    BOOL missed = NO;
    NSData *c = nvmtl_bsn_module(lib, lib ? lib->_fns[fn->_fname] : nil, fn->_fname, fn->_stage, fn->_rc, fn->_fc.count > 0, one, zero, 1,
                                 states, nvmtl_route_linked_of(fn), &missed, NULL, why, 0);
    if (c) nvmtl_recipe_spool_variant(fn, states, @{});   // on a hit too (#721)
    return c;
}
// The modules of a render pipeline's pixel-sampler variant (BigSurfMTLRenderCommandEncoder nvmtlBindSamplerPipeline).
// spirv 0: under a nir route with both stages containers, a container per stage (1); otherwise, or when the NIR route
// refuses a stage under nir-fallback, both from nvmtl_translate_samplers (0). spirv 1 (the ICD did not build the
// containers): both from SPIR-V under nir-fallback. -1 and *why when there are none. ff nil: no fragment stage.
int nvmtl_route_sampler_stages(BigSurfMTLFunction *vf, NSDictionary *vS, BigSurfMTLFunction *ff, NSDictionary *fS, int spirv,
                               NSData **v, NSData **f, NSString **why)
{
    *v = *f = nil;
    const int route = nvmtl_shader_route();
    const BOOL containers = nvmtl_blob_kind(vf->_spirv.bytes, vf->_spirv.length) == NVMTL_BLOB_CONTAINER &&
                            (!ff || nvmtl_blob_kind(ff->_spirv.bytes, ff->_spirv.length) == NVMTL_BLOB_CONTAINER);
    NSString *reason = nil;
    if (route != NVMTL_ROUTE_SPIRV && containers) {
        if (!spirv) {
            NSData *cv = nvmtl_route_pixel_container(vf, vS, &reason);
            NSData *cf = !cv ? nil : ff ? nvmtl_route_pixel_container(ff, fS, &reason) : [NSData data];
            if (cv && cf) { *v = cv; *f = cf; return 1; }
        } else reason = @"[icd.pixel-variant] the ICD did not build the pixel-sampler containers";
        if (!nvmtl_route_retry_spirv(route)) {
            nvmtl_route_note(^(nvmtl_route_stats *t) { t->refusals++; });
            if (why) *why = [NSString stringWithFormat:@"pixel-sampler variant under bigsurf_shader_compiler=nir: %@", reason];
            return -1;
        }
    } else if (spirv) { if (why) *why = @"no SPIR-V retry for this variant"; return -1; }
    NSData *sv = nvmtl_translate_samplers(vf, vS, why);
    NSData *sf = !sv ? nil : ff ? nvmtl_translate_samplers(ff, fS, why) : [NSData data];
    if (!sv || !sf) return -1;
    if (reason) {   // the fallback line names why (nvmtl_route_why on the vertex module); a copy, not the shared twin
        sv = [NSData dataWithBytes:sv.bytes length:sv.length];
        objc_setAssociatedObject(sv, &kNVMTLRouteWhy, nvmtl_route_reason_in(@"pixel-sampler variant", reason), OBJC_ASSOCIATION_RETAIN);
    }
    *v = sv; *f = sf;
    return 0;
}

// Rule R9: a fragment container's inputs moved onto the vertex container's outputs of the same name; nil when nothing
// moves. *failed when bsn_link refused.
NSData *nvmtl_route_link(BigSurfMTLFunction *vf, BigSurfMTLFunction *ff, int *failed)
{
    *failed = 0;
    if (nvmtl_blob_kind(vf->_spirv.bytes, vf->_spirv.length) != NVMTL_BLOB_CONTAINER || !nvmtl_bsn_ready(NULL)) { *failed = 1; return nil; }
    void *out = NULL; size_t len = 0; char e[512] = { 0 };
    const int r = gBsnLib.link(vf->_spirv.bytes, vf->_spirv.length, ff->_spirv.bytes, ff->_spirv.length, &out, &len, e, sizeof e);
    if (r != BSN_OK) { nvmtl_route_note(^(nvmtl_route_stats *s) { s->link_refused++; }); nvlog("nir: bsn_link %s -> %s REFUSED (%d): %s", vf->_fname.UTF8String, ff->_fname.UTF8String, r, e); *failed = 1; return nil; }
    if (!out) return nil;
    NSData *d = [NSData dataWithBytes:out length:len]; gBsnLib.release(out, len);
    return d;
}
NSData *nvmtl_route_bound_fragment(BigSurfMTLFunction *vf, BigSurfMTLFunction *ff, nvk_bound_render *bound)
{
    if (gRoutePixelScope || !vf || !ff ||
        nvmtl_blob_kind(vf->_spirv.bytes, vf->_spirv.length) != NVMTL_BLOB_CONTAINER ||
        nvmtl_blob_kind(ff->_spirv.bytes, ff->_spirv.length) != NVMTL_BLOB_CONTAINER ||
        nvmtl_route_linked_of(ff).count || nvmtl_route_linked_of(vf).count ||
        ![ff->_lib isKindOfClass:[BigSurfMTLLibrary class]] || !nvmtl_bsn_ready(NULL) || !nvmtl_bsn_bound_lib()) return nil;
    BigSurfMTLLibrary *lib = ff->_lib;
    static const uint32_t one[3] = {1, 1, 1}, zero[32] = {0};
    NSData *blob = nvmtl_bsn_module(lib, lib->_fns[ff->_fname], ff->_fname, ff->_stage, ff->_rc,
                                    ff->_fc.count > 0, one, zero, 0, nil, nil, NULL, NULL, NULL,
                                    BSN_OPT_BOUND_CONSTANT_LOADS);
    const bsn_container_header *header = NULL;
    const bsn_sidecar *sc = NULL;
    if (bsn_container_view(blob.bytes, blob.length, NULL, &header, NULL, NULL, &sc) != BSN_OK ||
        sc->stage != BSN_STAGE_FRAGMENT || sc->bindings_offset < sizeof *sc ||
        sc->bindings_offset > header->sidecar_size ||
        (sc->bindings_offset % _Alignof(bsn_binding)) ||
        sc->n_bindings > (header->sidecar_size - sc->bindings_offset) / sizeof(bsn_binding)) return nil;
    const bsn_binding *bindings = (const bsn_binding *)((const char *)sc + sc->bindings_offset);
    for (unsigned i = 0; i < sc->n_bindings; i++) {
        const bsn_binding *b = &bindings[i];
        const unsigned end = b->flags >> BSN_BIND_DIRECT_END_SHIFT;
        if (!end) continue;
        if (b->kind != BSN_BIND_BUFFER || b->metal_index < 0 || b->metal_index >= 32 || b->set != 1) return nil;
        bound->slots |= 1u << b->metal_index;
        if (end > bound->ends[b->metal_index]) bound->ends[b->metal_index] = end;
    }
    if (!bound->slots || (uint32_t)sc->slot_mask[0] != bound->slots) return nil;
    BigSurfMTLFunction *other = [BigSurfMTLFunction new];
    other->_spirv = blob; other->_fname = ff->_fname;
    int failed = 0;
    NSData *linked = nvmtl_route_link(vf, other, &failed);
    return failed ? nil : linked ?: blob;
}

static NSString *nvmtl_bound_digest(NSData *data)
{
    uint8_t digest[CC_SHA256_DIGEST_LENGTH]; char hex[2 * sizeof digest + 1];
    CC_SHA256(data.bytes, (CC_LONG)data.length, digest);
    nvmtl_recipe_hex(digest, sizeof digest, hex);
    return @(hex);
}

static BOOL nvmtl_bound_function_record(NSMutableDictionary *record, NSString *stage, BigSurfMTLFunction *fn)
{
    NSString *path; NSData *key;
    if (!nvmtl_library_origin(fn->_lib, &path, &key) || !path.length || key.length != CC_SHA256_DIGEST_LENGTH ||
        !fn->_fname.length || !fn->_spirv.length || fn->_rc.length % sizeof(nvmtl_recipe_constant)) return NO;
    char library[2 * CC_SHA256_DIGEST_LENGTH + 1]; nvmtl_recipe_hex(key.bytes, key.length, library);
    const uint8_t *bytes = fn->_spirv.bytes; uint32_t h = 2166136261u;
    for (NSUInteger i = 0; i < fn->_spirv.length; i++) { h ^= bytes[i]; h *= 16777619u; }
    NSMutableArray *constants = [NSMutableArray array];
    const nvmtl_recipe_constant *cs = fn->_rc.bytes;
    for (NSUInteger i = 0; i < fn->_rc.length / sizeof *cs; i++) {
        if (cs[i].length > NVMTL_RECIPE_CONSTANT_BYTES) return NO;
        char hex[2 * NVMTL_RECIPE_CONSTANT_BYTES + 1]; nvmtl_recipe_hex(cs[i].bytes, cs[i].length, hex);
        [constants addObject:@[@(cs[i].index), @(cs[i].type), @(hex)]];
    }
    record[stage] = [NSString stringWithFormat:@"%08x", h];
    record[[stage stringByAppendingString:@"_sha256"]] = nvmtl_bound_digest(fn->_spirv);
    record[[stage stringByAppendingString:@"_input"]] = @{@"library":path, @"library_sha256":@(library),
                                                         @"entry":fn->_fname, @"constants":constants};
    return YES;
}

// Called only on the serial prebuild queue, with the immutable descriptor the driver actually created.
static NSString *nvmtl_record_bound_miss(MTLRenderPipelineDescriptor *desc, BigSurfMTLFunction *vf, BigSurfMTLFunction *ff)
{
    NSMutableDictionary *recipe = [NSMutableDictionary dictionary];
    if (!nvmtl_bound_function_record(recipe, @"vertex", vf) || !nvmtl_bound_function_record(recipe, @"fragment", ff)) return nil;
    recipe[@"version"] = @1; recipe[@"samples"] = @(desc.rasterSampleCount ?: 1);
    recipe[@"rasterization"] = @(desc.rasterizationEnabled); recipe[@"a2c"] = @(desc.alphaToCoverageEnabled);
    recipe[@"a2one"] = @(desc.alphaToOneEnabled); recipe[@"depth"] = @(desc.depthAttachmentPixelFormat);
    recipe[@"stencil"] = @(desc.stencilAttachmentPixelFormat);
    NSMutableArray *colors = [NSMutableArray array], *attrs = [NSMutableArray array];
    for (NSUInteger i = 0; i < NVMTL_NCOL; i++) {
        MTLRenderPipelineColorAttachmentDescriptor *c = desc.colorAttachments[i];
        if (c.pixelFormat) [colors addObject:@[@(i), @(c.pixelFormat), @(c.blendingEnabled), @(c.sourceRGBBlendFactor),
            @(c.destinationRGBBlendFactor), @(c.rgbBlendOperation), @(c.sourceAlphaBlendFactor),
            @(c.destinationAlphaBlendFactor), @(c.alphaBlendOperation), @(c.writeMask)]];
    }
    for (NSUInteger i = 0; i < NVMTL_NVIN; i++) {
        MTLVertexAttributeDescriptor *a = desc.vertexDescriptor.attributes[i];
        if (!a.format) continue;
        MTLVertexBufferLayoutDescriptor *l = desc.vertexDescriptor.layouts[a.bufferIndex];
        [attrs addObject:@[@(i), @(a.format), @(a.bufferIndex), @(a.offset), @(l.stride), @(l.stepFunction), @(l.stepRate)]];
    }
    recipe[@"colors"] = colors; recipe[@"attrs"] = attrs;
    NSData *json = [NSJSONSerialization dataWithJSONObject:recipe options:NSJSONWritingSortedKeys error:NULL];
    if (!json) return nil;
    NSString *key = nvmtl_bound_digest(json);
    NSString *dir = [[nvmtl_nircache_dir() stringByDeletingLastPathComponent] stringByAppendingPathComponent:@"a32-pipeline-misses"];
    if (dir && nvmtl_dir_writable(dir)) {
        NSString *file = [dir stringByAppendingPathComponent:[key stringByAppendingPathExtension:@"json"]];
        NSFileManager *fm = NSFileManager.defaultManager;
        if (![fm fileExistsAtPath:file] && [fm contentsOfDirectoryAtPath:dir error:NULL].count < 64 &&
            !nvmtl_cache_io_write_now(file.fileSystemRepresentation, json.bytes, json.length))
            nvlog_uncapped("a32: recorded backend miss %s", file.fileSystemRepresentation);
    }
    return key;
}

// The original A64 PSO is already executable. Retain its real normalized state and linked modules until a worker
// can fill this GPU's own Mesa cache. Publication is once per PSO, and its command buffers already retain the PSO.
static void nvmtl_queue_bound_fill(BigSurfMTLRenderPipelineState *ps, BigSurfMTLFunction *vf, BigSurfMTLFunction *ff,
                                   NSData *fragment, nvk_bound_render facts, nvk_rt rt, nvk_vertex_input vin, uint32_t samples)
{
    static dispatch_semaphore_t slots; static dispatch_once_t once;
    dispatch_once(&once, ^{ slots = dispatch_semaphore_create(8); });
    if (dispatch_semaphore_wait(slots, DISPATCH_TIME_NOW)) return;
    NSData *vertex = vf->_spirv;
    dispatch_async(nvmtl_sampvar_queue(), ^{ @autoreleasepool { @try {
        NSString *key = nvmtl_record_bound_miss(ps->_descriptor, vf, ff);
        if (!key) return;
        static NSMutableSet<NSString *> *attempted;  // touched only on this serial queue
        if (!attempted) attempted = [NSMutableSet new];
        nvk_bound_render *ready = calloc(1, sizeof *ready);
        if (!ready) return;
        ready->slots = facts.slots;
        memcpy(ready->ends, facts.ends, sizeof ready->ends);
        const nvk_vertex_input *input = vin.nattr ? &vin : NULL;
        // An earlier descriptor instance or the startup replay may already have populated the disk cache.
        int rc = nvmtl_vk_bound_pipeline_create(vertex.bytes, vertex.length, fragment.bytes, fragment.length,
                                                &rt, input, samples, &ready->pipeline);
        if (rc == NVMTL_BOUND_COLD && attempted.count < 64 && ![attempted containsObject:key]) {
            [attempted addObject:key];
            rc = nvmtl_vk_pipeline_create_rt(vertex.bytes, vertex.length, fragment.bytes, fragment.length,
                                             &rt, input, samples, NULL, &ready->pipeline);
        }
        if (rc || !ready->pipeline.gmask_ok || (uint32_t)ready->pipeline.gmask[1][0] != ready->slots) {
            nvmtl_vk_pipeline_destroy(&ready->pipeline);
            free(ready);
            return;
        }
        nvmtl_vk_pipeline_name(&ready->pipeline, vf->_fname.UTF8String, ff->_fname.UTF8String);
        ready->pipeline.bound_constant_variant = NVMTL_BOUND_SELECTED;
        __atomic_store_n(&ps->_boundRender, ready, __ATOMIC_RELEASE);
        nvlog("a32: attached warmed descriptor %s to retained PSO", key.UTF8String);
    } @finally { dispatch_semaphore_signal(slots); } }});
}

#import "nvmtl_a32_record.h"

// The 25G241 WindowServer records pin the specialized shader bytes. Keep the matching records for
// both frontend versions so either compiler can warm its own pipelines on the registered device.
static const char *const nvmtl_a32_startup_records[] = {
    "30c5c3e024247e66a262222f0fffc997c2964939103438a7eea18925eba132a6",
    "6f4931cc606470dba9180881d1847ff3452af7c319732099f5c069d3e4ab9ab0",
    "11284efcf8843c1a47d6de7785ab90d5f3581166fbc6fbbc9815328893b52a8a",
    "7ac489f74827a9f0eb729619d492246be9758798585f0328f05811476578fb90",
    "2e46075f0945f06a46f4ce4e3bfd893ab909dc676458580e02c23cb64ff746c6",
};

static void nvmtl_bound_replay_record(id<MTLDevice> device, NSString *dir, NSString *key, NSMutableDictionary *libraries)
{
    NSString *file = [dir stringByAppendingPathComponent:[key stringByAppendingPathExtension:@"json"]];
    NSData *data = [NSData dataWithContentsOfFile:file];
    if (!data.length || data.length > NVMTL_RECIPE_FILE_MAX || ![nvmtl_a32_sha(data) isEqual:key]) return;
    NSDictionary *r = [NSJSONSerialization JSONObjectWithData:data options:0 error:NULL];
    if (![r[@"version"] isEqual:@1]) return;
    MTLRenderPipelineDescriptor *d = nvmtl_a32_descriptor(r);
    if (!d) return;
    d.vertexFunction = nvmtl_a32_function(device, nvmtl_library_origin, libraries, r[@"vertex_input"], r[@"vertex_sha256"], r[@"vertex"]);
    d.fragmentFunction = nvmtl_a32_function(device, nvmtl_library_origin, libraries, r[@"fragment_input"], r[@"fragment_sha256"], r[@"fragment"]);
    if (!d.vertexFunction || !d.fragmentFunction) return;
    NSError *error = nil;
    BigSurfMTLRenderPipelineState *ps = (id)[device newRenderPipelineStateWithDescriptor:d error:&error];
    if (ps && __atomic_load_n(&ps->_boundRender, __ATOMIC_ACQUIRE))
        nvlog("a32: registered-device prefill %s ready", key.UTF8String);
}

static void nvmtl_bound_replay_records(id<MTLDevice> device, NSString *dir, NSMutableDictionary *libraries)
{
    nvmtl_bound_replaying = YES;
    @try {
        for (size_t i = 0; i < sizeof nvmtl_a32_startup_records / sizeof *nvmtl_a32_startup_records; ++i)
            nvmtl_bound_replay_record(device, dir, @(nvmtl_a32_startup_records[i]), libraries);
    } @finally { nvmtl_bound_replaying = NO; }
}

static void nvmtl_bound_replay_start(id<MTLDevice> device)
{
    static dispatch_once_t once;
    dispatch_once(&once, ^{
        dispatch_async(nvmtl_sampvar_queue(), ^{ @autoreleasepool {
            if (!g_pipeline_cache_control || !nvmtl_bsn_ready(NULL) || !nvmtl_bsn_bound_lib()) return;
            Dl_info image = {0};
            if (!dladdr((const void *)&nvmtl_bound_replay_start, &image) || !image.dli_fname) return;
            NSString *dir = [[[@(image.dli_fname) stringByDeletingLastPathComponent] stringByDeletingLastPathComponent]
                             stringByAppendingPathComponent:@"Resources/a32-records-v1"];
            nvmtl_bound_replay_records(device, dir, [NSMutableDictionary new]);
        }});
    });
}

// Dual-source check (scanner 4) on the route-neutral blob.
int nvmtl_route_has_index1(NSData *blob)
{
    if (nvmtl_blob_kind(blob.bytes, blob.length) != NVMTL_BLOB_CONTAINER) return nvmtl_spirv_has_index1(blob.bytes, blob.length);
    nvmtl_bsn_facts f; return !nvmtl_bsn_facts_of(blob.bytes, blob.length, NULL, BSN_STAGE_FRAGMENT, &f) && f.index1;
}

// ---- compute pipelines -----------------------------------------------------------------------------------------------
@interface NVMTLBsnKernel : NSObject { @public BigSurfMTLFunction *_fn; NSDictionary *_tgLen, *_samplers; NSString *_why; } @end
@implementation NVMTLBsnKernel @end
// Rule R7: the container of the kernel at one local size with the context's threadgroup lengths.
NSData *nvmtl_bsn_kernel_container(void *kernel, const uint32_t local[3], int safe)
{
    NVMTLBsnKernel *k = (__bridge NVMTLBsnKernel *)kernel; BigSurfMTLFunction *fn = k->_fn;
    uint32_t lens[32] = { 0 };
    for (NSString *key in k->_tgLen) {
        const NSInteger i = key.integerValue;
        if (i >= 0 && i < 32) lens[i] = (uint32_t)[k->_tgLen[key] unsignedIntegerValue];
    }
    BigSurfMTLLibrary *lib = [fn->_lib isKindOfClass:[BigSurfMTLLibrary class]] ? fn->_lib : nil;
    NSString *why = nil; BOOL missed = NO;
    NSData *c = nvmtl_bsn_module(lib, lib ? lib->_fns[fn->_fname] : nil, fn->_fname, fn->_stage, fn->_rc, fn->_fc.count > 0, local, lens, safe,
                                 k->_samplers, nvmtl_route_linked_of(fn), &missed, NULL, &why, 0);
    if (!c) { nvlog("nir: kernel %s at %ux%ux%u%s%s: %s", fn->_fname.UTF8String, local[0], local[1], local[2], safe ? " SAFE" : "",
                    k->_samplers.count ? " with pixel-coordinate samplers" : "", why.UTF8String); k->_why = why; }
    if (c && (k->_tgLen.count || k->_samplers.count)) nvmtl_recipe_spool_variant(fn, k->_samplers ?: @{}, k->_tgLen ?: @{});
    return c;
}
static int nvmtl_route_compute_spirv(BigSurfMTLFunction *__strong *f, nvk_pipeline *p, NSString *reason, int overridden, NSError **err)
{
    NSString *e = nil; BigSurfMTLFunction *t = nvmtl_route_spirv_twin(*f, overridden, &e);
    if (!t) { nvmtl_fail(err, [NSString stringWithFormat:@"newComputePipelineState: nir-fallback could not build %@ from SPIR-V: %@", (*f)->_fname, e]); return -1; }
    if (nvmtl_vk_compute_pipeline_create(t->_spirv.bytes, t->_spirv.length, p)) { nvmtl_fail(err, @"newComputePipelineState: vkCreateComputePipelines FAILED"); return -1; }
    if (overridden) {   // #619: not a fallback
        nvmtl_route_note(^(nvmtl_route_stats *s) { s->pipelines_override++; });
        nvlog("route override: kernel %s built from SPIR-V: it is on the override list", t->_fname.UTF8String ?: "?");
        *f = t;
        return 0;
    }
    const unsigned long k = ++gRouteFallbacks;
    nvmtl_route_note_fallback([NSString stringWithFormat:@"kernel %@", t->_fname], reason);
    nvlog("nir-fallback: kernel %s built from SPIR-V [fallback %lu]: %s", t->_fname.UTF8String ?: "?", k, reason.UTF8String);
    *f = t;
    return 0;
}
// newComputePipelineStateWithFunction under a nir route: a container kernel becomes a NIR pipeline; anything else is
// refused under nir and built from SPIR-V under nir-fallback (*f becomes the SPIR-V twin). 0 when *p is built.
int nvmtl_route_compute(BigSurfMTLFunction *__strong *f, nvk_pipeline *p, NSError **err)
{
    const int route = nvmtl_shader_route();
    const int kind = nvmtl_blob_kind((*f)->_spirv.bytes, (*f)->_spirv.length);
    const int d = nvmtl_route_pipeline_ov(route, &kind, 1, 0, nvmtl_route_is_override(*f) ? 1u : 0u);
    if (d == NVMTL_PIPE_OVERRIDE) return nvmtl_route_compute_spirv(f, p, @NVMTL_ROUTE_OVERRIDE_WHY, 1, err);
    if (d == NVMTL_PIPE_NIR) {
        NVMTLBsnKernel *k = [NVMTLBsnKernel new]; k->_fn = *f;
        if (!nvmtl_vk_compute_pipeline_create_bsn((__bridge void *)k, 0, p)) return 0;
        if (!nvmtl_route_retry_spirv(route)) { nvmtl_fail(err, [NSString stringWithFormat:@"newComputePipelineState: the ICD did not build %@'s container (bigsurf_shader_compiler=nir)", (*f)->_fname]); return -1; }
        NSString *why = @"[icd.pipeline] the ICD did not build the container";
        nvmtl_route_fail_pipeline(*f, why);
        return nvmtl_route_compute_spirv(f, p, why, 0, err);
    }
    if (d == NVMTL_PIPE_REFUSE) {
        nvmtl_route_note(^(nvmtl_route_stats *s) { s->refusals++; });
        nvmtl_fail(err, [NSString stringWithFormat:@"newComputePipelineState: REFUSED under bigsurf_shader_compiler=nir - kernel %@: %@", (*f)->_fname, nvmtl_route_why(*f)]);
        return -1;
    }
    NSString *why = nvmtl_route_why(*f);
    nvmtl_route_fail_pipeline(*f, why);
    return nvmtl_route_compute_spirv(f, p, why, 0, err);
}
// A threadgroup-length or pixel-sampler variant of a NIR compute pipeline (BigSurfMTLComputeCommandEncoder
// nvmtlSamplerPipeline): a container per set of lengths and pixel-coordinate sampler states (#105 N4,
// bsn_options.pixel_samplers). One the NIR route refuses is refused under nir and a SPIR-V variant under nir-fallback.
id nvmtl_route_compute_variant(BigSurfMTLFunction *fn, NSDictionary *samplers, NSDictionary *tgLen, NSString **why)
{
    BigSurfMTLComputePipelineState *s = [BigSurfMTLComputePipelineState new];
    NVMTLBsnKernel *k = [NVMTLBsnKernel new]; k->_fn = fn; k->_tgLen = [tgLen copy]; k->_samplers = [samplers copy];
    if (!nvmtl_vk_compute_pipeline_create_bsn((__bridge void *)k, 0, &s->_p)) { nvmtl_route_count_pipeline(1, fn->_spirv, nil, fn->_fname, samplers.count > 0); return s; }
    NSString *reason = k->_why ?: samplers.count ? @"[icd.pixel-variant] the ICD did not build the pixel-sampler container"
                                                 : @"[icd.threadgroup-variant] the ICD did not build the threadgroup-length container";
    if (samplers.count && nvmtl_shader_route() != NVMTL_ROUTE_NIR) nvmtl_route_fail_pipeline(fn, reason);
    if (!samplers.count) { if (why) *why = reason; return nil; }
    if (nvmtl_shader_route() == NVMTL_ROUTE_NIR) {
        nvmtl_route_note(^(nvmtl_route_stats *t) { t->refusals++; });
        if (why) *why = nvmtl_route_reason_in(@"pixel-sampler variant", reason); return nil; }
    NSData *spirv = nvmtl_translate_variant(fn, samplers, tgLen, why);
    if (!spirv || nvmtl_vk_compute_pipeline_create(spirv.bytes, spirv.length, &s->_p)) { if (why && spirv) *why = @"Vulkan compute pipeline creation failed"; return nil; }
    const unsigned long kf = ++gRouteFallbacks;
    nvmtl_route_note_fallback([NSString stringWithFormat:@"kernel %@ (pixel-sampler variant)", fn->_fname], reason);
    const char *kn = fn->_fname.UTF8String;
    nvmtl_route_note(^(nvmtl_route_stats *t) { t->compute_spirv++; nvmtl_route_stats_pl(t, 1, NULL, kn, 0, 1); });
    nvlog("nir-fallback: kernel %s pixel-sampler variant built from SPIR-V [fallback %lu]: %s", fn->_fname.UTF8String ?: "?", kf, reason.UTF8String);
    return s;
}

// ---- reflection the plugin reads from the module (rules R6, R8) -----------------------------------------------------
// Rule R6: a container's constexpr samplers, as nvmtl_static_samplers lists them: @[slot, MTLSamplerState].
NSArray<NSArray *> *nvmtl_route_static_samplers(BigSurfMTLFunction *fn)
{
    uint32_t n = 0; const bsn_sampler *s = nvmtl_bsn_samplers(fn->_spirv.bytes, fn->_spirv.length, &n);
    NSMutableArray *out = [NSMutableArray arrayWithCapacity:n];
    static const MTLSamplerAddressMode addr[5] = { MTLSamplerAddressModeClampToBorderColor, MTLSamplerAddressModeClampToEdge,
        MTLSamplerAddressModeRepeat, MTLSamplerAddressModeMirrorRepeat, MTLSamplerAddressModeMirrorClampToEdge };
    static const MTLSamplerBorderColor border[3] = { MTLSamplerBorderColorTransparentBlack, MTLSamplerBorderColorOpaqueBlack, MTLSamplerBorderColorOpaqueWhite };
    for (uint32_t i = 0; i < n; i++) {
        MTLSamplerDescriptor *d = [MTLSamplerDescriptor new];
        if (s[i].address[0] > 4 || s[i].address[1] > 4 || s[i].address[2] > 4 || s[i].border > 2 || s[i].mip_filter > 2 || s[i].compare > 8) {
            nvlog("static sampler: %s slot %u has a state outside the container's ranges - NOT created", fn->_fname.UTF8String, s[i].slot); continue; }
        d.sAddressMode = addr[s[i].address[0]]; d.tAddressMode = addr[s[i].address[1]]; d.rAddressMode = addr[s[i].address[2]];
        d.minFilter = s[i].min_linear ? MTLSamplerMinMagFilterLinear : MTLSamplerMinMagFilterNearest;
        d.magFilter = s[i].mag_linear ? MTLSamplerMinMagFilterLinear : MTLSamplerMinMagFilterNearest;
        d.mipFilter = s[i].mip_filter == 2 ? MTLSamplerMipFilterLinear : s[i].mip_filter == 1 ? MTLSamplerMipFilterNearest : MTLSamplerMipFilterNotMipmapped;
        d.compareFunction = s[i].compare == 8 ? MTLCompareFunctionNever : (MTLCompareFunction)s[i].compare;
        d.borderColor = border[s[i].border];
        d.maxAnisotropy = s[i].anisotropy ? s[i].anisotropy : 1;
        d.normalizedCoordinates = !s[i].pixel_coords;
        d.lodMinClamp = s[i].min_lod; d.lodMaxClamp = s[i].max_lod;
        // #460: the plugin's own device (the system default can be another GPU; the draws read st as BigSurfMTLSamplerState)
        id<MTLSamplerState> st = [(id<MTLDevice>)(gNVMTLMainDevice ?: MTLCreateSystemDefaultDevice()) newSamplerStateWithDescriptor:d];
        if (st) [out addObject:@[@(s[i].slot), st]];
        else nvlog("static sampler: %s slot %u NOT created - it keeps the dummy sampler", fn->_fname.UTF8String, s[i].slot);
    }
    return out;
}
// Rule R8: the bindings a container declares, as nvmtl_spirv_declared reports them for the unretargeted module.
BOOL nvmtl_route_declared(NSData *blob, uint64_t decl[2][8])
{
    nvmtl_bsn_facts f; const bsn_container_header *h = blob.length >= sizeof *h ? blob.bytes : NULL;
    if (!h || nvmtl_bsn_facts_of(blob.bytes, blob.length, NULL, h->stage, &f)) return NO;
    memcpy(decl, f.declared, sizeof f.declared);
    return YES;
}
