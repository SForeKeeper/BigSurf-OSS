/*
 * bigsurf-shaderfill: refills the shared read-only shader store.
 * Runs the recorded recipes through the plugin itself, with the plugin's caches pointed at the store
 * (NVMTL_AIRCACHE=<store>/aircache, NVMTL_SPVCACHE_MAX_MB=0 in the LaunchDaemon plist): the plugin's own atomic
 * stores are the publication. Started by launchd (org.bigsurf.shaderfill); one thread, background priority.
 *
 * bigsurf-shaderfill --store DIR [--budget SECONDS] [--accel-wait SECONDS] [--ac-only] [--notify-user] [--export DIR] [--plan-only]
 * A seed.json in the store (tools/provision.py metal `recipes`, #867: a fresh installation starts with the previous
 * system's recipes, placed in the spool) makes the fill run regardless of --ac-only until a run completes; that run
 * removes it and records it as state.json's "seed".
 * Exit 0: complete, nothing to do, deferred (battery), or BigSurfAccel not published within --accel-wait (its IOKit
 * match event starts the next run). Exit 75: budget spent or GPU device init failed (launchd runs it again after
 * ThrottleInterval). Exit 64: bad arguments.
 */
#import <Foundation/Foundation.h>
#import <Metal/Metal.h>
#import <IOKit/IOKitLib.h>
#import <IOKit/ps/IOPowerSources.h>
#import <IOKit/ps/IOPSKeys.h>
#import <objc/message.h>
#include <dlfcn.h>
#include <math.h>
#include <mach-o/dyld.h>
#include <mach-o/loader.h>
#include <notify.h>
#include <crt_externs.h>
#include <spawn.h>
#include <sys/wait.h>
#include <sys/sysctl.h>
#include <xpc/xpc.h>
#include "../plugin/nvmtl_recipe.h"
#include "../plugin/nvmtl_fill_plan.h"
#include "../plugin/nvmtl_shader_store.h"
#include "../plugin/nvmtl_shader_route.h"

static void say(const char *fmt, ...) __attribute__((format(printf, 1, 2)));
static void say(const char *fmt, ...) {
    char when[32]; time_t t = time(NULL); struct tm tm; localtime_r(&t, &tm); strftime(when, sizeof when, "%Y-%m-%d %H:%M:%S", &tm);
    va_list a; va_start(a, fmt); fprintf(stdout, "%s shaderfill[%d]: ", when, getpid()); vfprintf(stdout, fmt, a); fputc('\n', stdout); va_end(a);
    fflush(stdout);
}
static uint64_t now_ns(void *ctx) { (void)ctx; return clock_gettime_nsec_np(CLOCK_UPTIME_RAW); }
static int on_ac(void) {
    CFTypeRef info = IOPSCopyPowerSourcesInfo();
    CFStringRef type = info ? IOPSGetProvidingPowerSourceType(info) : NULL;
    const int ac = !type || CFStringCompare(type, CFSTR(kIOPMACPowerKey), 0) == kCFCompareEqualTo;
    if (info) CFRelease(info);
    return ac;
}
// The LaunchEvents handlers count the events they took; at exit each queued one is taken (a run started by RunAtLoad,
// WatchPaths or kickstart has none and waits one window).
static dispatch_semaphore_t gEventSeen;
static void events_drain(void) {
    if (gEventSeen) while (!dispatch_semaphore_wait(gEventSeen, dispatch_time(DISPATCH_TIME_NOW, 1 * NSEC_PER_SEC))) {}
}
// The boot run starts before the accelerator: BigSurfAccel is published 92.6-119.1 s after kernel start in 24 saved
// boot logs (median 104.3 s), the boot run of kit 044 started about 87 s after it. It waits for the service instead of
// exiting into launchd's ThrottleInterval.
#define ACCEL_WAIT_S 300
typedef struct { dispatch_semaphore_t seen; io_service_t svc; } accel_wait_ctx;
static void accel_matched(void *opaque, io_iterator_t it) {
    accel_wait_ctx *c = opaque;
    for (io_service_t s; (s = IOIteratorNext(it));) {
        if (c->svc) IOObjectRelease(s);
        else { c->svc = s; dispatch_semaphore_signal(c->seen); }
    }
}
static io_service_t accel_wait(double seconds) {
    IONotificationPortRef port = IONotificationPortCreate(kIOMainPortDefault);
    if (!port) return IO_OBJECT_NULL;
    dispatch_queue_t q = dispatch_queue_create("org.bigsurf.shaderfill.accel", DISPATCH_QUEUE_SERIAL);
    IONotificationPortSetDispatchQueue(port, q);
    accel_wait_ctx *c = &(accel_wait_ctx){ dispatch_semaphore_create(0), IO_OBJECT_NULL };
    __block io_iterator_t it = IO_OBJECT_NULL; __block io_service_t svc = IO_OBJECT_NULL;
    // The notification is armed by draining its iterator, which also returns a service published before it was added.
    dispatch_sync(q, ^{
        if (IOServiceAddMatchingNotification(port, kIOMatchedNotification, IOServiceMatching("BigSurfAccel"), accel_matched, c, &it) == KERN_SUCCESS)
            accel_matched(c, it);
    });
    if (it) dispatch_semaphore_wait(c->seen, dispatch_time(DISPATCH_TIME_NOW, (int64_t)(seconds * NSEC_PER_SEC)));
    dispatch_sync(q, ^{ svc = c->svc; if (it) IOObjectRelease(it); IONotificationPortDestroy(port); });
    return svc;
}
static NSString *hex(const uint8_t *b, size_t n) { char s[65]; nvmtl_recipe_hex(b, n, s); return @(s); }
static NSString *image_uuid(const char *path) {
    for (uint32_t i = 0; i < _dyld_image_count(); ++i) {
        char a[PATH_MAX], b[PATH_MAX];
        if (!realpath(_dyld_get_image_name(i), a) || !realpath(path, b) || strcmp(a, b)) continue;
        const struct mach_header_64 *m = (const void *)_dyld_get_image_header(i); const uint8_t *p = (const uint8_t *)(m + 1);
        for (uint32_t j = 0; j < m->ncmds; ++j) {
            const struct load_command *c = (const void *)p;
            if (c->cmd == LC_UUID) return hex(((const struct uuid_command *)(const void *)p)->uuid, 16);
            p += c->cmdsize;
        }
    }
    return nil;
}
static void stamp_put(nvmtl_fill_stamp *s, NSDictionary *d) {
    memset(s, 0, sizeof *s);
    snprintf(s->plugin_uuid, sizeof s->plugin_uuid, "%s", [d[@"plugin_uuid"] description].UTF8String ?: "");
    snprintf(s->translator_tag, sizeof s->translator_tag, "%s", [d[@"translator_tag"] description].UTF8String ?: "");
    snprintf(s->anv_uuid, sizeof s->anv_uuid, "%s", [d[@"anv_uuid"] description].UTF8String ?: "");
    snprintf(s->os_build, sizeof s->os_build, "%s", [d[@"os_build"] description].UTF8String ?: "");
    s->recipe_version = [d[@"recipe_version"] unsignedIntValue];
}
static NSDictionary *stamp_dict(const nvmtl_fill_stamp *s) {
    return @{ @"plugin_uuid": @(s->plugin_uuid), @"translator_tag": @(s->translator_tag), @"anv_uuid": @(s->anv_uuid),
              @"os_build": @(s->os_build), @"recipe_version": @(s->recipe_version) };
}
static BOOL write_json(NSString *path, NSDictionary *d) {
    NSData *j = [NSJSONSerialization dataWithJSONObject:d options:NSJSONWritingPrettyPrinted | NSJSONWritingSortedKeys error:NULL];
    return j && [j writeToFile:path options:NSDataWritingAtomic error:NULL];
}

typedef int (*replay_fn)(id<MTLDevice>, const nvmtl_recipe *, char *, size_t);
typedef struct {
    NSString *recipes; nvmtl_fill_entry *entries; id<MTLDevice> device; replay_fn replay; int ac_only; nvmtl_recipe *r;
} fill_ctx;
static int replay_one(void *opaque, size_t i) {
    fill_ctx *c = opaque;
    if (c->ac_only && !on_ac()) { say("on battery - stopping; the next power-source change continues"); return -1; }
    const int dir = open(c->recipes.fileSystemRepresentation, O_RDONLY | O_DIRECTORY | O_CLOEXEC);
    char name[80]; snprintf(name, sizeof name, "%s.json", c->entries[i].id);
    struct stat st; const int bad = dir < 0 || nvmtl_recipe_load(dir, name, c->r, &st);
    if (dir >= 0) close(dir);
    if (bad) { say("recipe %.16s: unreadable - skipped", c->entries[i].id); return 0; }
    char why[512] = {0}; const uint64_t t0 = now_ns(NULL);
    const int ok = c->replay(c->device, c->r, why, sizeof why);
    say("recipe %.16s %s %s/%s %u constant(s): %.1f ms%s%s", c->entries[i].id, c->r->kind == NVMTL_RECIPE_VARIANT ? "variant" : c->r->kind == NVMTL_RECIPE_ENTRY ? "entry" : "fc",
        c->r->stage, c->r->entry, c->r->n_constants, (now_ns(NULL) - t0) / 1e6, ok ? "" : " FAILED: ", ok ? "" : why);
    return ok;
}

// A route is frozen at plugin load. nir-fallback fills NIR in a fresh copy first, then retains the existing SPIR-V
// pass in this process. The child gets half the replay budget; the parent gets only the elapsed-time remainder.
static int fill_nir_child(int argc, char **argv, double budget, double accelWait) {
    char exe[PATH_MAX], seconds[40], wait[40]; uint32_t n = sizeof exe;
    if (_NSGetExecutablePath(exe, &n)) return 75;
    snprintf(seconds, sizeof seconds, "%.6f", budget);
    snprintf(wait, sizeof wait, "%.6f", accelWait < budget ? accelWait : budget);
    char **args = calloc((size_t)argc + 7, sizeof *args);
    if (!args) return 75;
    for (int i = 0; i < argc; ++i) args[i] = argv[i];
    args[argc] = "--fill-route"; args[argc + 1] = "nir";
    args[argc + 2] = "--budget"; args[argc + 3] = seconds;
    args[argc + 4] = "--accel-wait"; args[argc + 5] = wait;
    pid_t pid; const int error = posix_spawn(&pid, exe, NULL, NULL, args, *_NSGetEnviron());
    free(args);
    if (error) { say("cannot start NIR fill: %s", strerror(error)); return 75; }
    int status;
    while (waitpid(pid, &status, 0) < 0) { if (errno != EINTR) return 75; }
    return WIFEXITED(status) ? WEXITSTATUS(status) : 75;
}

int main(int argc, char **argv) {
    @autoreleasepool {
        NSString *store = nil, *exportDir = nil; double budget = 900, accelWait = ACCEL_WAIT_S; int acOnly = 0, notifyUser = 0, planOnly = 0;
        int fillRoute = -1, nirResult = 0;
        int topLevel = 1;   // no --fill-route: this process owns the seed marker (the NIR child only reads it)
        for (int i = 1; i < argc; ++i) {
            if (!strcmp(argv[i], "--store") && i + 1 < argc) store = @(argv[++i]);
            else if (!strcmp(argv[i], "--budget") && i + 1 < argc) budget = atof(argv[++i]);
            else if (!strcmp(argv[i], "--accel-wait") && i + 1 < argc) accelWait = atof(argv[++i]);
            else if (!strcmp(argv[i], "--export") && i + 1 < argc) exportDir = @(argv[++i]);
            else if (!strcmp(argv[i], "--ac-only")) acOnly = 1;
            else if (!strcmp(argv[i], "--notify-user")) notifyUser = 1;
            else if (!strcmp(argv[i], "--plan-only")) planOnly = 1;
            else if (!strcmp(argv[i], "--fill-route") && i + 1 < argc) {
                const char *r = argv[++i];
                topLevel = 0;
                if (!strcmp(r, "nir")) fillRoute = NVMTL_ROUTE_NIR;
                else if (!strcmp(r, "spirv")) fillRoute = NVMTL_ROUTE_SPIRV;
                else return 64;
            }
            else { fprintf(stderr, "usage: %s --store DIR [--budget SECONDS] [--accel-wait SECONDS] [--ac-only] [--notify-user] [--export DIR] [--plan-only] [--fill-route nir|spirv]\n", argv[0]); return 64; }
        }
        if (!store.length || !isfinite(budget) || !isfinite(accelWait) || budget < 0 || accelWait < 0) { fprintf(stderr, "%s: --store and finite nonnegative budgets are required\n", argv[0]); return 64; }
        char args[4097] = { 0 }; size_t an = sizeof args - 1;
        const int have = sysctlbyname("kern.bootargs", args, &an, NULL, 0) == 0;
        const nvmtl_route_cfg route = nvmtl_route_decide(have ? args : NULL, getenv(NVMTL_ROUTE_ENV), 0);
        if (fillRoute < 0) {
            if (route.route == NVMTL_ROUTE_NIR_FALLBACK) {
                const uint64_t start = now_ns(NULL);
                nirResult = fill_nir_child(argc, argv, budget / 2, accelWait);
                budget = fmax(0, budget - (now_ns(NULL) - start) / 1e9);
                fillRoute = NVMTL_ROUTE_SPIRV;
            } else fillRoute = route.route;
        }
        const BOOL nirFill = fillRoute == NVMTL_ROUTE_NIR;
        setenv(NVMTL_ROUTE_ENV, nvmtl_route_name(fillRoute), 1);
        // Both manual and launchd fills publish into the selected store, never a root user's temporary cache.
        setenv("NVMTL_AIRCACHE", [store stringByAppendingPathComponent:@"aircache"].fileSystemRepresentation, 1);
        setenv("NVMTL_SPVCACHE_MAX_MB", "0", 1);
        setenv("NVMTL_SHADER_STORE", store.fileSystemRepresentation, 1);
        umask(022);
        say("shader route %s: fill replays on %s", nvmtl_route_name(route.route), nvmtl_route_name(fillRoute));
        const uint64_t fillStart = now_ns(NULL);
        // The plugin loaded below logs into this tool's own output (shaderfill.log under launchd), never into the
        // shared /tmp/nvmtl.log: a root process that creates that file first locks WindowServer out of it.
        setenv("NVMTL_LOG_PATH", "/dev/stdout", 1);
        // launchd starts the job for these events; take them so it does not start it again for the same one. An event
        // is consumed when its handler runs (xpc_events(3)), on this queue; a run that returns at once (inert, nothing
        // to do) would exit first and launchd would start it again after ThrottleInterval, with the job "spawn
        // scheduled" in between, so every exit waits for the queued events (events_drain).
        dispatch_queue_t events = dispatch_queue_create("org.bigsurf.shaderfill.events", DISPATCH_QUEUE_SERIAL);
        gEventSeen = dispatch_semaphore_create(0);
        atexit(events_drain);
        xpc_set_event_stream_handler("com.apple.iokit.matching", events, ^(xpc_object_t e) { (void)e; dispatch_semaphore_signal(gEventSeen); });
        xpc_set_event_stream_handler("com.apple.notifyd.matching", events, ^(xpc_object_t e) { (void)e; dispatch_semaphore_signal(gEventSeen); });
        NSString *air = [store stringByAppendingPathComponent:@"aircache"];
        NSString *cache = [store stringByAppendingPathComponent:nirFill ? @"nircache" : @"spvcache"];
        NSString *recipes = [store stringByAppendingPathComponent:@"recipes"], *spool = [store stringByAppendingPathComponent:@"spool"];
        NSString *statePath = [store stringByAppendingPathComponent:@(nvmtl_route_fill_state(fillRoute))];
        NSDictionary *state = [NSJSONSerialization JSONObjectWithData:[NSData dataWithContentsOfFile:statePath] ?: [NSData data] options:0 error:NULL];
        if (![state isKindOfClass:[NSDictionary class]]) state = nil;
        // #867: the seeded first fill of a fresh installation runs on battery too
        NSString *seedPath = [store stringByAppendingPathComponent:@"seed.json"];
        NSDictionary *seed = [NSJSONSerialization JSONObjectWithData:[NSData dataWithContentsOfFile:seedPath] ?: [NSData data] options:0 error:NULL];
        if (![seed isKindOfClass:[NSDictionary class]]) seed = nil;
        if (seed && acOnly) say("seeded store (%s): this fill runs regardless of the power source", seedPath.UTF8String);
        if (seed) acOnly = 0;
        if (acOnly && !on_ac() && !planOnly) {
            say("on battery - fill deferred to the next power-source change");
            NSMutableDictionary *s = [state mutableCopy] ?: [NSMutableDictionary new]; s[@"deferred"] = @"battery";
            write_json(statePath, s);
            return 0;
        }
        nvmtl_spool_counts sc;
        if (nvmtl_spool_intake(spool.fileSystemRepresentation, recipes.fileSystemRepresentation, time(NULL), &sc))
            say("spool: cannot read %s or %s", spool.UTF8String, recipes.UTF8String);
        else if (sc.moved || sc.rejected || sc.duplicate || sc.waiting)
            say("spool: %u new recipe(s), %u already known, %u rejected, %u still being written", sc.moved, sc.duplicate, sc.rejected, sc.waiting);
        // WindowServer's recipes (its sandbox refuses <store>/spool): the second spool, while the install's own.
        if (!strcmp(store.fileSystemRepresentation, NVMTL_SHADER_STORE) && nvmtl_spool_dir_trusted(NVMTL_SHADER_SPOOL_ALT)) {
            if (nvmtl_spool_intake(NVMTL_SHADER_SPOOL_ALT, recipes.fileSystemRepresentation, time(NULL), &sc))
                say("spool: cannot read %s", NVMTL_SHADER_SPOOL_ALT);
            else if (sc.moved || sc.rejected || sc.duplicate || sc.waiting)
                say("spool %s: %u new recipe(s), %u already known, %u rejected, %u still being written", NVMTL_SHADER_SPOOL_ALT,
                    sc.moved, sc.duplicate, sc.rejected, sc.waiting);
        }
        nvmtl_fill_entry *entries = NULL;
        const long n = nvmtl_fill_scan(recipes.fileSystemRepresentation, &entries);
        if (n < 0) { say("cannot list %s", recipes.UTF8String); return 75; }

        // Stamp. The plugin lies beside this tool in BigSurfMTLDriver.bundle/Contents/MacOS.
        char exe[PATH_MAX]; uint32_t exeLen = sizeof exe;
        if (_NSGetExecutablePath(exe, &exeLen)) return 75;
        NSString *pluginPath = [[@(exe) stringByDeletingLastPathComponent] stringByAppendingPathComponent:@"BigSurfMTLDriver"];
        void *plugin = dlopen(pluginPath.fileSystemRepresentation, RTLD_NOW | RTLD_LOCAL);
        if (!plugin) { say("dlopen %s: %s", pluginPath.UTF8String, dlerror()); return 75; }
        const char *(*tag)(void) = (const char *(*)(void))dlsym(plugin, nirFill ? "nvmtl_nir_cache_tag" : "nvmtl_translator_tag");
        replay_fn replay = (replay_fn)dlsym(plugin, "nvmtl_fill_replay");
        int (*anv)(uint8_t *) = (int (*)(uint8_t *))dlsym(plugin, "nvmtl_vk_pipeline_cache_uuid");
        if (!tag || !replay || !anv) { say("the plugin exports no shader-fill entry points"); return 75; }
        const char *cacheTag = tag();
        if (!cacheTag || !*cacheTag) { say("the compiler is unavailable - no fill state advanced"); return 75; }
        if (nirFill && access(cache.fileSystemRepresentation, W_OK)) {
            say("NIR publication directory %s is not writable: %s", cache.UTF8String, strerror(errno)); return 75;
        }
        nvmtl_fill_stamp now, last; const BOOL haveLast = [state[@"stamp"] isKindOfClass:[NSDictionary class]];
        if (haveLast) stamp_put(&last, state[@"stamp"]);
        char os[32] = {0}; size_t osLen = sizeof os - 1; sysctlbyname("kern.osversion", os, &osLen, NULL, 0);
        stamp_put(&now, @{ @"plugin_uuid": image_uuid(pluginPath.fileSystemRepresentation) ?: @"", @"translator_tag": @(cacheTag),
                           @"anv_uuid": haveLast ? @(last.anv_uuid) : @"", @"os_build": @(os), @"recipe_version": @(NVMTL_RECIPE_VERSION) });
        NSArray *doneBefore = [state[@"done"] isKindOfClass:[NSArray class]] ? state[@"done"] : @[];
        char (*done)[65] = calloc(doneBefore.count + 1, sizeof *done); size_t nDone = 0;
        for (id d in doneBefore) if ([d isKindOfClass:[NSString class]] && [d length] == 64) snprintf(done[nDone++], 65, "%s", [d UTF8String]);
        nvmtl_fill_plan plan;
        if (nvmtl_fill_plan_make(&now, haveLast ? &last : NULL, [state[@"swept_tag"] isKindOfClass:[NSString class]] ? [state[@"swept_tag"] UTF8String] : NULL,
                                 entries, (size_t)n, done, nDone, &plan)) return 75;
        if (nirFill) {
            plan.clear_air = 0;   // NIR does not consume the SPIR-V route's LLVM text; preserve it on revert.
            unsigned char *priority = malloc((size_t)n + 1);
            size_t *ordered = malloc((plan.n_replay + 1) * sizeof *ordered);
            nvmtl_recipe *r = calloc(1, sizeof *r);
            const int dir = open(recipes.fileSystemRepresentation, O_RDONLY | O_DIRECTORY | O_CLOEXEC);
            if (!priority || !ordered || !r || dir < 0) return 75;
            memset(priority, 1, (size_t)n + 1);
            for (size_t k = 0; k < plan.n_replay; ++k) {
                if (!planOnly && (now_ns(NULL) - fillStart) / 1e9 >= budget) break;
                const size_t i = plan.replay[k]; char name[80]; struct stat st;
                snprintf(name, sizeof name, "%s.json", entries[i].id);
                if (!nvmtl_recipe_load(dir, name, r, &st)) priority[i] = (unsigned char)nvmtl_route_fill_priority(r->library);
            }
            close(dir);
            nvmtl_route_fill_prioritize(plan.replay, plan.n_replay, priority, ordered);
            free(priority); free(ordered); free(r);
        }
        say("stamp plugin %s translator %s os %s; %ld recipe(s), %zu to replay%s%s%s", now.plugin_uuid, now.translator_tag, now.os_build, n,
            plan.n_replay, plan.reset_done ? " (stamp changed)" : "", plan.clear_air ? ", AIR text cleared first" : "",
            plan.sweep_tags ? ", other translator tags swept when complete" : "");
        if (planOnly) {
            for (size_t k = 0; k < plan.n_replay; ++k) printf("%s\n", entries[plan.replay[k]].id);
            return nirResult;
        }
        if (!plan.n_replay && !plan.clear_air && !plan.sweep_tags && [state[@"complete"] boolValue] && !state[@"deferred"]) {
            if (seed && topLevel) {
                NSMutableDictionary *s = [state mutableCopy]; s[@"seed"] = seed;
                if (write_json(statePath, s) && !unlink(seedPath.fileSystemRepresentation)) say("seed: every recipe already filled - marker removed");
            }
            say("nothing to do"); return nirResult;
        }
        if (plan.clear_air) say("AIR text of the previous OS build: %ld file(s) removed", nvmtl_store_clear_air(air.fileSystemRepresentation));

        fill_ctx ctx = { recipes, entries, nil, replay, acOnly, calloc(1, sizeof(nvmtl_recipe)) };
        unsigned char *doneNow = calloc((size_t)n + 1, 1);
        nvmtl_fill_result result = { .complete = 1 };
        if (plan.n_replay && (now_ns(NULL) - fillStart) / 1e9 < budget) {
            io_service_t svc = IOServiceGetMatchingService(kIOMainPortDefault, IOServiceMatching("BigSurfAccel"));
            if (!svc) {
                const uint64_t w0 = now_ns(NULL);
                const double wait = fmin(accelWait, fmax(0, budget - (w0 - fillStart) / 1e9));
                say("BigSurfAccel absent - waiting up to %.0f s for it", wait);
                if (!(svc = accel_wait(wait))) {
                    say("BigSurfAccel not published within %.0f s - its match event starts the next run", wait);
                    return nirResult;
                }
                say("BigSurfAccel published after %.1f s", (now_ns(NULL) - w0) / 1e9);
            }
            Class cls = NSClassFromString(@"BigSurfMTLDevice");
            ctx.device = svc && cls ? ((id (*)(id, SEL, mach_port_t))objc_msgSend)([cls alloc], NSSelectorFromString(@"initWithAcceleratorPort:"), svc) : nil;
            if (svc) IOObjectRelease(svc);
            if (!ctx.device) { say("GPU unavailable (BigSurfAccel present, device init failed) - trying again later"); return 75; }
            uint8_t u[16]; if (!anv(u)) snprintf(now.anv_uuid, sizeof now.anv_uuid, "%s", hex(u, 16).UTF8String);
            const double remaining = fmax(0, budget - (now_ns(NULL) - fillStart) / 1e9);
            nvmtl_fill_run(&plan, (uint64_t)(remaining * 1e9), now_ns, replay_one, &ctx, doneNow, &result);
        } else if (plan.n_replay) result.complete = 0;
        NSMutableArray *doneAfter = [NSMutableArray new];
        if (!plan.reset_done) [doneAfter addObjectsFromArray:doneBefore];
        for (long i = 0; i < n; ++i) if (doneNow[i]) [doneAfter addObject:@(entries[i].id)];
        NSString *swept = [state[@"swept_tag"] isKindOfClass:[NSString class]] ? state[@"swept_tag"] : @"";
        if (result.complete && plan.sweep_tags) {
            say("other compiler tags: %ld %s file(s) removed",
                nvmtl_store_sweep_layer(cache.fileSystemRepresentation, now.translator_tag, nirFill ? NVMTL_NIRCACHE_SUFFIX : ".c3.spv"),
                nirFill ? "NIR" : "SPIR-V");
            swept = @(now.translator_tag);
        }
        const double seconds = result.ns / 1e9;
        NSString *finished = [NSISO8601DateFormatter stringFromDate:[NSDate date] timeZone:[NSTimeZone localTimeZone]
                                                      formatOptions:NSISO8601DateFormatWithInternetDateTime];
        NSMutableDictionary *written = [@{ @"schema": @1, @"stamp": stamp_dict(&now), @"complete": @(result.complete != 0), @"recipes": @(n),
                                 @"replayed": @(result.replayed), @"failed": @(result.failed), @"seconds": @(seconds),
                                 @"done": [doneAfter sortedArrayUsingSelector:@selector(compare:)], @"swept_tag": swept, @"finished": finished } mutableCopy];
        // #867: the seed is kept on record; its marker goes once the top-level run completed
        if (seed || state[@"seed"]) written[@"seed"] = seed ?: state[@"seed"];
        write_json(statePath, written);
        if (seed && topLevel && result.complete && !unlink(seedPath.fileSystemRepresentation)) say("seed: first fill complete - marker removed");
        say("%s: %zu replayed, %zu failed, %zu left, %.1f s", result.complete ? "complete" : result.stopped ? "stopped" : "budget spent",
            result.replayed, result.failed, plan.n_replay - result.replayed - result.failed, seconds);
        if (exportDir) {
            [[NSFileManager defaultManager] createDirectoryAtPath:exportDir withIntermediateDirectories:YES attributes:nil error:nil];
            for (long i = 0; i < n; ++i) {
                NSString *name = [@(entries[i].id) stringByAppendingPathExtension:@"json"];
                [[NSFileManager defaultManager] copyItemAtPath:[recipes stringByAppendingPathComponent:name]
                                                        toPath:[exportDir stringByAppendingPathComponent:name] error:nil];
            }
        }
        if (!result.complete) return result.stopped ? 0 : 75;
        notify_post("org.bigsurf.shaderfill");
        if (notifyUser && result.replayed)
            CFUserNotificationDisplayNotice(0, kCFUserNotificationNoteAlertLevel, NULL, NULL, NULL, CFSTR("BigSurf shaders"),
                                            (__bridge CFStringRef)[NSString stringWithFormat:@"%zu shader recipe(s) precompiled in %.0f s.", result.replayed, seconds], NULL);
        return nirResult;
    }
}
