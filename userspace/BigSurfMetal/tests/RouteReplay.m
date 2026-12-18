// #105 N6.4: replays shader-store recipes through the installed plugin on the Surface, one route per process, into a
// scratch store, and builds real pipelines from them. Every recipe becomes a function with its constants
// (newFunctionWithName:constantValues:, as bigsurf-shaderfill replays it); every fragment recipe is built into a render
// pipeline with its library's partner vertex recipe and every vertex recipe with the partner fragment recipe (--pairs
// all: every vertex x fragment pair of a library); kernel recipes into compute pipelines. Which route each pipeline
// was actually built from is read from the pipeline object (the stages it holds), so the JSON is complete whatever the
// plugin's per-process log cap drops.
//
// route-replay --route spirv|nir|nir-fallback --scratch DIR --json FILE --recipes DIR [--recipes DIR ...]
//              [--pairs partner|all] [--plugin BigSurfMTLDriver]
//   --scratch  a new or empty folder; the plugin's caches and store are pointed into it before Metal loads the plugin:
//              NVMTL_AIRCACHE=DIR/aircache (spvcache, nircache, fc/refl/link caches beside it), NVMTL_SHADER_STORE=
//              DIR/store (reads miss, spooled recipes land in DIR/store/spool), MESA_SHADER_CACHE_DIR=DIR/mesa,
//              NVMTL_LOG_PATH=DIR/nvmtl.log unless set. Refused under /Library/GPUBundles.
//   --extra    recipes written by hand (no recorded bitcode of this machine): matched by library and entry only.
//   --plugin   host tests only: dlopen this plugin and use an uninitialised BigSurfMTLDevice (noop xe shim), as
//              RouteRunTests does. Without it the device is MTLCreateSystemDefaultDevice(): the installed plugin.
//   --library-root  host tests only: a recipe's library is read from DIR + its recorded path (a copied capture).
//   --nircache-from host tests only: copy DIR/nircache (an earlier run's scratch) into the scratch before the plugin
//              loads, so the run starts with that run's containers cached (#619: an override must not be served one).
//   --store-from host tests only: copy DIR/spvcache (an earlier run's scratch) into the scratch's store, so the
//              plugin finds that run's SPIR-V in the shared store and not in its own cache (#620).
// Exit 0: the run completed and FILE holds the result (failures are listed in it). 2 usage, 3 scratch, 4 device,
// 6 the plugin took another route than --route (FILE written).
//
// Build (x86_64, the kit's deployment target): xcrun clang -target x86_64-apple-macos14.4 -fobjc-arc -O1 -Wall -Wextra -Werror tests/RouteReplay.m -o route-replay -framework Foundation -framework Metal
#import <Foundation/Foundation.h>
#import <Metal/Metal.h>
#include <CommonCrypto/CommonDigest.h>
#include <dirent.h>
#include <dlfcn.h>
#include <unistd.h>
#include <objc/runtime.h>
#include "../plugin/nvmtl_recipe.h"

static double now_ms(void) { return clock_gettime_nsec_np(CLOCK_UPTIME_RAW) / 1e6; }
static id ivar(id o, const char *name)
{
    Ivar iv = o ? class_getInstanceVariable(object_getClass(o), name) : NULL;
    return iv ? object_getIvar(o, iv) : nil;
}
// The plugin keeps a function's module (SPIR-V or a NIR container, told apart by the first word) in _spirv.
static NSString *blob_kind(id fn)
{
    if (!fn) return @"absent";
    NSData *d = ivar(fn, "_spirv");
    if (![d isKindOfClass:[NSData class]]) return @"unknown";
    uint32_t w = 0; if (d.length >= 4) memcpy(&w, d.bytes, 4);
    return d.length < 4 ? @"none" : w == 0x07230203u ? @"spirv" : w == 0x434E5342u ? @"container" : @"other";
}
static NSString *hex32(const uint8_t *b) { char s[65]; nvmtl_recipe_hex(b, 32, s); return @(s); }
static unsigned count_files(NSString *dir)
{
    unsigned n = 0;
    NSDirectoryEnumerator *e = [[NSFileManager defaultManager] enumeratorAtPath:dir];
    for (NSString *p in e) { (void)p; if ([e.fileAttributes.fileType isEqual:NSFileTypeRegular]) n++; }
    return n;
}

typedef struct { NSString *id, *entry, *stage, *library; id<MTLFunction> fn; NSString *kind; } rec;

int main(int argc, char **argv)
{
    @autoreleasepool {
        NSString *route = nil, *scratch = nil, *jsonPath = nil, *pairs = @"partner"; const char *plugin = NULL;
        NSString *libRoot = @"", *nircacheFrom = nil, *storeFrom = nil;
        NSMutableArray<NSString *> *dirs = [NSMutableArray new], *extraDirs = [NSMutableArray new];
        for (int i = 1; i < argc; i += 2) {
            const char *a = argv[i], *v = i + 1 < argc ? argv[i + 1] : NULL;
            if (!v) { fprintf(stderr, "%s needs a value\n", a); return 2; }
            if (!strcmp(a, "--route")) route = @(v);
            else if (!strcmp(a, "--scratch")) scratch = @(v);
            else if (!strcmp(a, "--json")) jsonPath = @(v);
            else if (!strcmp(a, "--recipes")) [dirs addObject:@(v)];
            else if (!strcmp(a, "--extra")) { [dirs addObject:@(v)]; [extraDirs addObject:@(v)]; }
            else if (!strcmp(a, "--pairs")) pairs = @(v);
            else if (!strcmp(a, "--plugin")) plugin = v;
            else if (!strcmp(a, "--library-root")) libRoot = @(v);
            else if (!strcmp(a, "--nircache-from")) nircacheFrom = @(v);
            else if (!strcmp(a, "--store-from")) storeFrom = @(v);
            else { fprintf(stderr, "unknown argument %s\n", a); return 2; }
        }
        if (![@[ @"spirv", @"nir", @"nir-fallback" ] containsObject:route ?: @""] || !scratch.length || !jsonPath.length || !dirs.count ||
            ![@[ @"partner", @"all" ] containsObject:pairs]) {
            fprintf(stderr, "usage: route-replay --route spirv|nir|nir-fallback --scratch DIR --json FILE --recipes DIR [--recipes DIR ...] [--extra DIR ...] "
                            "[--pairs partner|all] [--plugin BigSurfMTLDriver --library-root DIR]\n");
            return 2;
        }
        // The scratch folder: absolute, new or empty, never inside the system's shader folders.
        NSFileManager *fm = [NSFileManager defaultManager];
        scratch = scratch.stringByStandardizingPath;
        if (![scratch isAbsolutePath] || [scratch hasPrefix:@"/Library/GPUBundles"] || [scratch hasPrefix:@"/private/var/tmp/BigSurfShaderSpool"] ||
            [scratch isEqual:@"/"] || [fm contentsOfDirectoryAtPath:scratch error:nil].count) {
            fprintf(stderr, "scratch %s: must be an absolute, new or empty folder outside /Library/GPUBundles\n", scratch.UTF8String);
            return 3;
        }
        NSString *air = [scratch stringByAppendingPathComponent:@"aircache"], *store = [scratch stringByAppendingPathComponent:@"store"];
        NSString *mesa = [scratch stringByAppendingPathComponent:@"mesa"];
        for (NSString *d in @[ air, [store stringByAppendingPathComponent:@"spool"], mesa ])
            if (![fm createDirectoryAtPath:d withIntermediateDirectories:YES attributes:nil error:nil]) { fprintf(stderr, "cannot create %s\n", d.UTF8String); return 3; }
        if (nircacheFrom && ![fm copyItemAtPath:[nircacheFrom stringByAppendingPathComponent:@"nircache"]
                                         toPath:[scratch stringByAppendingPathComponent:@"nircache"] error:nil]) {
            fprintf(stderr, "cannot copy %s/nircache\n", nircacheFrom.UTF8String); return 3; }
        if (storeFrom && ![fm copyItemAtPath:[storeFrom stringByAppendingPathComponent:@"spvcache"]
                                      toPath:[store stringByAppendingPathComponent:@"spvcache"] error:nil]) {
            fprintf(stderr, "cannot copy %s/spvcache\n", storeFrom.UTF8String); return 3; }
        setenv("NVMTL_AIRCACHE", air.fileSystemRepresentation, 1);
        setenv("NVMTL_SHADER_STORE", store.fileSystemRepresentation, 1);
        setenv("MESA_SHADER_CACHE_DIR", mesa.fileSystemRepresentation, 1);
        setenv("NVMTL_LOG_PATH", [scratch stringByAppendingPathComponent:@"nvmtl.log"].fileSystemRepresentation, 0);
        setenv("NVMTL_SHADER_COMPILER", route.UTF8String, 1);
        const double t0 = now_ms();

        id<MTLDevice> dev = nil;
        if (plugin) {
            if (!dlopen(plugin, RTLD_NOW)) { fprintf(stderr, "dlopen: %s\n", dlerror()); return 4; }
            dev = class_createInstance(NSClassFromString(@"BigSurfMTLDevice"), 0);
        } else dev = MTLCreateSystemDefaultDevice();
        if (!dev || ![NSStringFromClass(object_getClass(dev)) isEqual:@"BigSurfMTLDevice"]) {
            fprintf(stderr, "device: %s is not the BigSurf plugin's device\n", dev ? object_getClassName(dev) : "none");
            return 4;
        }
        const char *(*routeText)(void) = (const char *(*)(void))dlsym(RTLD_DEFAULT, "nvmtl_shader_route_text");
        const char *(*bsnBuild)(void) = (const char *(*)(void))dlsym(RTLD_DEFAULT, "nvmtl_bsn_loaded_build_id");
        Dl_info info = { 0 };
        NSString *pluginImage = routeText && dladdr((const void *)routeText, &info) && info.dli_fname ? @(info.dli_fname) : @"?";
        NSString *taken = routeText ? @(routeText()) : @"(plugin has no route seam)";
        NSString *takenName = [[taken componentsSeparatedByString:@" "].firstObject stringByReplacingOccurrencesOfString:@"route=" withString:@""];
        fprintf(stderr, "route-replay: device %s, plugin %s, %s\n", dev.name.UTF8String ?: "?", pluginImage.UTF8String, taken.UTF8String);

        // Recipes (a later folder's file of the same name is the same recipe).
        NSMutableDictionary<NSString *, NSString *> *files = [NSMutableDictionary new];
        for (NSString *d in dirs)
            for (NSString *n in [fm contentsOfDirectoryAtPath:d error:nil])
                if ([n hasSuffix:@".json"] && !files[n]) files[n] = d;
        NSArray<NSString *> *names = [files.allKeys sortedArrayUsingSelector:@selector(compare:)];
        NSMutableDictionary<NSString *, id> *libs = [NSMutableDictionary new];
        NSMutableArray *recipeOut = [NSMutableArray new], *fnErrors = [NSMutableArray new], *refused = [NSMutableArray new];
        rec *recs = calloc(names.count + 1, sizeof *recs); size_t nrec = 0;
        unsigned unreadable = 0, stale = 0, fns = 0, containers = 0, spirv = 0;
        nvmtl_recipe *r = calloc(1, sizeof *r);
        const double tf = now_ms();
        for (NSString *n in names) {
            @autoreleasepool {
                const int dfd = open(files[n].fileSystemRepresentation, O_RDONLY | O_DIRECTORY);
                struct stat st;
                const int bad = dfd < 0 || nvmtl_recipe_load(dfd, n.fileSystemRepresentation, r, &st);
                if (dfd >= 0) close(dfd);
                NSString *rid = [n stringByDeletingPathExtension];
                if (bad) { unreadable++; [recipeOut addObject:@{ @"id": rid, @"result": @"unreadable" }]; continue; }
                NSString *libPath = @(r->library), *entry = @(r->entry), *stage = @(r->stage);
                NSMutableDictionary *o = [@{ @"id": rid, @"entry": entry, @"stage": stage, @"library": libPath.lastPathComponent,
                                            @"constants": @(r->n_constants) } mutableCopy];
                [recipeOut addObject:o];
                id lib = libs[libPath]; NSError *e = nil;
                if (!lib) {
                    lib = [dev newLibraryWithURL:[NSURL fileURLWithPath:[libRoot stringByAppendingString:libPath]] error:&e] ?: (id)e.localizedDescription ?: @"library failed";
                    libs[libPath] = lib;
                }
                if ([lib isKindOfClass:[NSString class]]) { o[@"result"] = @"library error"; o[@"error"] = lib; [fnErrors addObject:o]; continue; }
                NSDictionary *bitcodes = ivar(lib, "_fns"); NSData *bc = [bitcodes isKindOfClass:[NSDictionary class]] ? bitcodes[entry] : nil;
                uint8_t dg[32] = { 0 }; if (bc) CC_SHA256(bc.bytes, (CC_LONG)bc.length, dg);
                const BOOL extra = [extraDirs containsObject:files[n]];
                if (extra) o[@"extra"] = @YES;
                if (!bc || (!extra && memcmp(dg, r->bitcode_sha, 32))) {
                    stale++; o[@"result"] = @"stale"; o[@"error"] = bc ? [@"bitcode differs: " stringByAppendingString:hex32(dg)] : @"no such entry"; continue; }
                MTLFunctionConstantValues *cv = [MTLFunctionConstantValues new];
                for (uint32_t i = 0; i < r->n_constants; i++)
                    [cv setConstantValue:r->constants[i].bytes type:(MTLDataType)r->constants[i].type atIndex:r->constants[i].index];
                const double t = now_ms();
                fprintf(stderr, "FN %s %s ...", rid.UTF8String, entry.UTF8String); fflush(stderr);
                id<MTLFunction> f = [lib newFunctionWithName:entry constantValues:cv error:&e];
                o[@"ms"] = @(round((now_ms() - t) * 10) / 10);
                if (!f) {
                    o[@"result"] = @"function error"; o[@"error"] = e.localizedDescription ?: @"?"; [fnErrors addObject:o];
                    fprintf(stderr, " error: %s\n", [o[@"error"] UTF8String]); continue;
                }
                NSString *k = blob_kind(f); o[@"result"] = @"ok"; o[@"module"] = k;
                fprintf(stderr, " %s\n", k.UTF8String);
                fns++; containers += [k isEqual:@"container"]; spirv += [k isEqual:@"spirv"];
                if (![route isEqual:@"spirv"] && [k isEqual:@"spirv"]) [refused addObject:@{ @"id": rid, @"entry": entry, @"stage": stage }];
                recs[nrec++] = (rec){ rid, entry, stage, libPath, f, k };
            }
        }
        const double functionMs = now_ms() - tf;

        // Pairs per library: partner = the first recipe (by id) of the stage's most frequent entry.
        NSMutableArray *pairList = [NSMutableArray new];
        NSMutableSet *pairSeen = [NSMutableSet new];
        for (NSString *libPath in [libs.allKeys sortedArrayUsingSelector:@selector(compare:)]) {
            NSMutableArray *vs = [NSMutableArray new], *fs = [NSMutableArray new];
            NSCountedSet *ve = [NSCountedSet new], *fe = [NSCountedSet new];
            for (size_t i = 0; i < nrec; i++) {
                if (![recs[i].library isEqual:libPath]) continue;
                if ([recs[i].stage isEqual:@"vertex"]) { [vs addObject:@(i)]; [ve addObject:recs[i].entry]; }
                if ([recs[i].stage isEqual:@"fragment"]) { [fs addObject:@(i)]; [fe addObject:recs[i].entry]; }
            }
            NSNumber *(^partner)(NSArray *, NSCountedSet *) = ^NSNumber *(NSArray *list, NSCountedSet *ents) {
                NSString *best = nil;
                for (NSString *x in [ents.allObjects sortedArrayUsingSelector:@selector(compare:)])
                    if (!best || [ents countForObject:x] > [ents countForObject:best]) best = x;
                for (NSNumber *i in list) if ([recs[i.unsignedLongValue].entry isEqual:best]) return i;
                return nil;
            };
            NSNumber *pv = partner(vs, ve), *pf = partner(fs, fe);
            void (^add)(NSNumber *, NSNumber *) = ^(NSNumber *v, NSNumber *f) {
                NSString *key = [NSString stringWithFormat:@"%@/%@", v, f];
                if (v && f && ![pairSeen containsObject:key]) { [pairSeen addObject:key]; [pairList addObject:@[ v, f ]]; }
            };
            if ([pairs isEqual:@"all"]) { for (NSNumber *v in vs) for (NSNumber *f in fs) add(v, f); }
            else { for (NSNumber *f in fs) add(pv, f); for (NSNumber *v in vs) add(v, pf); }
        }
        NSMutableArray *pipeErrors = [NSMutableArray new], *fallbacks = [NSMutableArray new], *unknownRoute = [NSMutableArray new];
        unsigned built = 0, builtNir = 0, builtSpirv = 0, kernels = 0, kernelsBuilt = 0, kernelsNir = 0;
        const double tp = now_ms();
        for (NSArray *p in pairList) {
            @autoreleasepool {
                rec *v = &recs[[p[0] unsignedLongValue]], *f = &recs[[p[1] unsignedLongValue]];
                MTLRenderPipelineDescriptor *pd = [MTLRenderPipelineDescriptor new];
                pd.vertexFunction = v->fn; pd.fragmentFunction = f->fn;
                pd.colorAttachments[0].pixelFormat = MTLPixelFormatBGRA8Unorm;
                fprintf(stderr, "PIPE %s + %s ...", v->id.UTF8String, f->id.UTF8String); fflush(stderr);
                NSError *e = nil;
                id<MTLRenderPipelineState> ps = [dev newRenderPipelineStateWithDescriptor:pd error:&e];
                NSDictionary *pair = @{ @"vertex": v->id, @"vertex_entry": v->entry, @"fragment": f->id, @"fragment_entry": f->entry };
                if (!ps) {
                    NSMutableDictionary *o = [pair mutableCopy]; o[@"error"] = e.localizedDescription ?: @"?"; [pipeErrors addObject:o];
                    fprintf(stderr, " error: %s\n", [o[@"error"] UTF8String]); continue;
                }
                built++;
                NSString *lv = blob_kind(ivar(ps, "_linkedVert")), *lf = blob_kind(ivar(ps, "_linkedFrag"));
                NSString *as = [lv isEqual:@"container"] ? @"nir" : [lv isEqual:@"spirv"] ? @"spirv" : @"unknown";
                fprintf(stderr, " %s (%s/%s)\n", as.UTF8String, lv.UTF8String, lf.UTF8String);
                if ([as isEqual:@"nir"]) builtNir++; else if ([as isEqual:@"spirv"]) builtSpirv++;
                else { [unknownRoute addObject:pair]; continue; }
                if ([route isEqual:@"nir-fallback"] && [as isEqual:@"spirv"]) {
                    NSMutableDictionary *o = [pair mutableCopy];
                    o[@"cause"] = ![v->kind isEqual:@"container"] ? [NSString stringWithFormat:@"vertex %@ refused by the NIR route (module SPIR-V)", v->entry]
                                : ![f->kind isEqual:@"container"] ? [NSString stringWithFormat:@"fragment %@ refused by the NIR route (module SPIR-V)", f->entry]
                                : @"the ICD did not build the containers (rebuilt from SPIR-V)";
                    [fallbacks addObject:o];
                }
            }
        }
        for (size_t i = 0; i < nrec; i++) {
            if (![recs[i].stage isEqual:@"kernel"]) continue;
            @autoreleasepool {
                kernels++; NSError *e = nil;
                id<MTLComputePipelineState> ps = [dev newComputePipelineStateWithFunction:recs[i].fn error:&e];
                if (!ps) { [pipeErrors addObject:@{ @"kernel": recs[i].id, @"entry": recs[i].entry, @"error": e.localizedDescription ?: @"?" }]; continue; }
                kernelsBuilt++;
                NSString *k = blob_kind(ivar(ps, "_function"));
                if ([k isEqual:@"container"]) kernelsNir++;
                else if ([route isEqual:@"nir-fallback"])
                    [fallbacks addObject:@{ @"kernel": recs[i].id, @"entry": recs[i].entry,
                                            @"cause": [recs[i].kind isEqual:@"container"] ? @"the ICD did not build the container (rebuilt from SPIR-V)" : @"refused by the NIR route (module SPIR-V)" }];
            }
        }
        const double pipelineMs = now_ms() - tp;

        NSMutableDictionary *caches = [NSMutableDictionary new];
        for (NSString *d in [fm contentsOfDirectoryAtPath:scratch error:nil]) {
            BOOL isDir = NO;
            if ([fm fileExistsAtPath:[scratch stringByAppendingPathComponent:d] isDirectory:&isDir] && isDir)
                caches[d] = @(count_files([scratch stringByAppendingPathComponent:d]));
        }
        caches[@"store/spool"] = @(count_files([store stringByAppendingPathComponent:@"spool"]));
        NSDictionary *result = @{
            @"tool": @"route-replay 1 (#105 N6.4)",
            @"route_requested": route, @"route_taken": taken, @"route_matches": @([takenName isEqual:route]),
            @"plugin_image": pluginImage, @"device": dev.name ?: @"?", @"pid": @(getpid()),
            @"bsn_build_id": bsnBuild && bsnBuild() ? @(bsnBuild()) : [NSNull null],
            @"scratch": scratch, @"recipe_dirs": dirs, @"extra_dirs": extraDirs, @"pairs": pairs,
            @"recipes": @(names.count), @"unreadable": @(unreadable), @"stale": @(stale),
            @"functions": @(fns), @"function_errors": @(fnErrors.count), @"containers": @(containers), @"spirv_modules": @(spirv),
            @"pipelines_attempted": @(pairList.count), @"pipelines_built": @(built), @"pipeline_errors": @(pipeErrors.count),
            @"pipelines_nir": @(builtNir), @"pipelines_spirv": @(builtSpirv), @"pipelines_route_unknown": @(unknownRoute.count),
            @"kernels": @(kernels), @"kernels_built": @(kernelsBuilt), @"kernels_nir": @(kernelsNir),
            @"fallbacks": @(fallbacks.count), @"fallback_list": fallbacks, @"refused_functions": refused,
            @"function_error_list": fnErrors, @"pipeline_error_list": pipeErrors, @"route_unknown_list": unknownRoute,
            @"cache_files": caches,
            @"ms": @{ @"functions": @(round(functionMs)), @"pipelines": @(round(pipelineMs)), @"total": @(round(now_ms() - t0)) },
            @"per_recipe": recipeOut, @"complete": @YES };
        NSData *json = [NSJSONSerialization dataWithJSONObject:result options:NSJSONWritingPrettyPrinted | NSJSONWritingSortedKeys error:nil];
        if (![json writeToFile:jsonPath atomically:YES]) { fprintf(stderr, "cannot write %s\n", jsonPath.UTF8String); _exit(3); }
        printf("{\"route\": \"%s\", \"functions\": %u, \"function_errors\": %lu, \"containers\": %u, \"spirv\": %u, \"pipelines\": %u/%lu, "
               "\"nir\": %u, \"spirv_pipelines\": %u, \"fallbacks\": %lu, \"pipeline_errors\": %lu}\n",
               taken.UTF8String, fns, (unsigned long)fnErrors.count, containers, spirv, built, (unsigned long)pairList.count, builtNir, builtSpirv,
               (unsigned long)fallbacks.count, (unsigned long)pipeErrors.count);
        fflush(stdout);
        _exit([takenName isEqual:route] ? 0 : 6);   // no Metal teardown at exit (the --plugin device was never initialised)
    }
}
