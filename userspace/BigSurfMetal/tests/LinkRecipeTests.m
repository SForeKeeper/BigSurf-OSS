// #168/#189: a function the NIR route defers to pipeline creation (it calls a visible function only the pipeline's
// linked functions supply, #218) records its recipe when the link at pipeline creation compiles its container on a
// miss, with the function's constants, as a specialized function compiled at library time does
// (nvmtl_route_link_stage, NVMTLShaderRoute.m). With a visible-function test corpus pair:
// linked_kernel (function constant 0) calls custom_fn as RenderBox's custom_effect_fragment does, and
// visible_functions.metallib's edge_fn supplies it under that name (specializedName). A recipe is recorded only for a
// library under /System/Library/, so the kernel's library is copied to <scratch>/root/System/Library/BigSurfTest/ and
// opened there with NVMTL_RECIPE_LIBRARY_ROOT=<scratch>/root. Under nir: no recipe at function creation (deferred),
// one recipe of kind 1 for linked_kernel with constant 0 = 1 in <store>/spool after the compute pipeline with the
// linked function, and nothing new from a second pipeline of the same link (a nircache hit).
// #168/#721, a fourth argument, run under sandbox-exec: "own" (creates in <store>/spool denied) expects that recipe in
// <confstr(_CS_DARWIN_USER_TEMP_DIR)>/BigSurfRecipeSpool and none in the store spool (the test removes it after); "none"
// (that folder denied too) expects no recipe anywhere and recipes.unspooled=1 in the route counter file
// <scratch>/.nvmtl-route.LinkRecipeTests.<uid> (or the second spool's, when this user may write it).
// #721, run after a store run on the same scratch (its nircache warm): "hit" empties the spool first and expects the
// same one recipe from a link that hits the nircache (nircache.miss=0); "have" first moves the spool's recipes to
// <store>/recipes, as bigsurf-shaderfill's intake does, and expects nothing spooled.
// #725, "entry": VideoToolbox's VTMTSComputeFunction (it declares function constants) made with newFunctionWithName:
// from a copy of this Mac's VideoToolbox default.metallib spools one entry recipe (kind 3, no constants), and making
// it again spools nothing.
// #722: the link-time recipe records its linked function (visible_functions.metallib is copied beside the kernel's
// library, so both are under /System/Library/): "linked":[{custom_fn, edge_fn, its library, digests}], which the strict
// reader (nvmtl_recipe_load, as bigsurf-shaderfill's intake) takes and re-encodes to the same bytes. "callee", after a
// store run: the same constants linked with other_fn as custom_fn spool a second recipe with another id. "fill", after
// a store run: the nircache emptied, nvmtl_fill_replay of the spooled recipe links the container again (one compile,
// nircache.miss=1) under a key the store run's pipeline made.
// #725, "many": VideoToolbox's VTMTSComputeFunction1x1 specialized as on the Surface with 242 constants (every one
// it declares here, 193 on this Mac, and indices it does not declare up to 242) spools one recipe with all of them;
// with more constants than a recipe holds (NVMTL_RECIPE_CONSTANTS_MAX + 1) nothing is spooled and the route counter
// file reads recipes.too_large=1.
// #721, "nofile", on a new scratch: VTMTSComputeFunction from this Mac's VideoToolbox default.metallib file keeps no
// AIR; the same library through newLibraryWithData: spools no recipe, its fn= line reads library "-", and one
// .nvmtl-air.<SHA-256> beside the route counter file holds its bitcode (named by its digest, the line's bitcode prefix).
//
// Build: xcrun clang -target x86_64-apple-macos14.4 -fobjc-arc -O1 -Wall -Wextra tests/LinkRecipeTests.m -o LinkRecipeTests \
//          -framework Foundation -framework Metal
// Run:   env MESA_SHADER_CACHE_DISABLE=true INTEL_STUB_GPU_PLATFORM=lnl DYLD_INSERT_LIBRARIES=<shim> NVMTL_NO_POOL_REUSE=1 \
//          ./LinkRecipeTests <bundle>/Contents/MacOS/BigSurfMTLDriver <libraries dir> <new scratch dir>
//        T=$(realpath "$(getconf DARWIN_USER_TEMP_DIR)")/BigSurfRecipeSpool; D=$(realpath <new scratch dir>)  # made first
//        own:  sandbox-exec -p "(version 1)(allow default)(deny file-write-create (subpath \"$D/store/spool\"))" env ... own
//        none: the same profile plus (deny file-write-create (subpath \"$T\")), argument none
// Exits 0 when every check holds.
#import <Foundation/Foundation.h>
#import <Metal/Metal.h>
#import <objc/runtime.h>
#include <dlfcn.h>
#include <stdlib.h>
#include "../plugin/nvmtl_recipe.h"

static int failures;
#define CHECK(c) do { if (!(c)) { fprintf(stderr, "FAILED %s:%d: %s\n", __FILE__, __LINE__, #c); failures++; } } while (0)

static NSArray<NSDictionary *> *spooled(NSString *spool, NSString *entry) {
    NSMutableArray *out = [NSMutableArray new];
    for (NSString *n in [[NSFileManager defaultManager] contentsOfDirectoryAtPath:spool error:nil]) {
        if (![n hasSuffix:@".json"]) continue;
        NSData *d = [NSData dataWithContentsOfFile:[spool stringByAppendingPathComponent:n]];
        id j = d ? [NSJSONSerialization JSONObjectWithData:d options:0 error:nil] : nil;
        if (![j isKindOfClass:[NSDictionary class]] || (entry && ![j[@"entry"] isEqual:entry])) continue;
        NSMutableDictionary *m = [j mutableCopy]; m[@"_id"] = n.stringByDeletingPathExtension; [out addObject:m];
    }
    return out;
}

// The spooled recipe through the strict reader (its name is its id), or NULL; *same: it re-encodes to the file's bytes.
static nvmtl_recipe *strict(NSString *dir, NSDictionary *j, BOOL *same) {
    nvmtl_recipe *r = calloc(1, sizeof *r); struct stat st; char *text = malloc(NVMTL_RECIPE_FILE_MAX);
    NSString *name = [j[@"_id"] stringByAppendingPathExtension:@"json"];
    const int fd = open(dir.fileSystemRepresentation, O_RDONLY | O_DIRECTORY);
    const int bad = fd < 0 || !r || !text || !name || nvmtl_recipe_load(fd, name.fileSystemRepresentation, r, &st);
    if (fd >= 0) close(fd);
    NSData *file = bad ? nil : [NSData dataWithContentsOfFile:[dir stringByAppendingPathComponent:name]];
    const int n = bad ? -1 : nvmtl_recipe_encode(r, text, NVMTL_RECIPE_FILE_MAX);
    if (same) *same = n > 0 && (NSUInteger)n == file.length && !memcmp(text, file.bytes, (size_t)n);
    free(text);
    if (bad) { free(r); return NULL; }
    return r;
}
static NSString *sha256_hex(NSString *path) {
    NSData *d = [NSData dataWithContentsOfFile:path]; uint8_t h[32]; char x[65];
    if (!d) return nil;
    CC_SHA256(d.bytes, (CC_LONG)d.length, h); nvmtl_recipe_hex(h, 32, x); return @(x);
}
// The recipe of linked_kernel whose linked function is fn, or nil.
static NSDictionary *with_callee(NSArray<NSDictionary *> *rs, NSString *fn) {
    for (NSDictionary *r in rs) { NSArray *l = r[@"linked"]; if ([l isKindOfClass:[NSArray class]] && [[l.firstObject objectForKey:@"function"] isEqual:fn]) return r; }
    return nil;
}

// The route counter file once it contains needle (it is written within a second of a change, nvmtl_route_note), or nil.
static NSString *route_text(NSString *scratch, NSString *needle) {
    NSString *name = [NSString stringWithFormat:@".nvmtl-route.LinkRecipeTests.%u", geteuid()];
    for (int i = 0; i < 50; i++) {
        for (NSString *dir in @[ scratch, @"/private/var/tmp/BigSurfShaderSpool" ]) {
            NSString *t = [NSString stringWithContentsOfFile:[dir stringByAppendingPathComponent:name] encoding:NSUTF8StringEncoding error:nil];
            if ([t containsString:needle]) return t;
        }
        usleep(100000);
    }
    return nil;
}

int main(int argc, char **argv) {
    if (argc != 4 && argc != 5) { fprintf(stderr, "usage: LinkRecipeTests <BigSurfMTLDriver> <library dir> <scratch> [own|none|hit|have|entry|callee|fill|many|nofile]\n"); return 2; }
    const char *mode = argc == 5 ? argv[4] : "store";
    if (strcmp(mode, "store") && strcmp(mode, "own") && strcmp(mode, "none") && strcmp(mode, "hit") && strcmp(mode, "have") &&
        strcmp(mode, "entry") && strcmp(mode, "callee") && strcmp(mode, "fill") && strcmp(mode, "many") && strcmp(mode, "nofile")) {
        fprintf(stderr, "mode: own, none, hit, have, entry, callee, fill, many or nofile\n"); return 2; }
    const BOOL kept = !strcmp(mode, "callee") || !strcmp(mode, "fill");   // on a store run's scratch, its spool kept
    const BOOL warm = !strcmp(mode, "hit") || !strcmp(mode, "have");
    @autoreleasepool {
        NSString *libs = @(argv[2]), *scratch = @(argv[3]), *store = [scratch stringByAppendingPathComponent:@"store"];
        NSString *spool = [store stringByAppendingPathComponent:@"spool"], *root = [scratch stringByAppendingPathComponent:@"root"];
        NSString *sysDir = [root stringByAppendingPathComponent:@"System/Library/BigSurfTest"];
        NSString *kernelLib = [sysDir stringByAppendingPathComponent:@"linked_functions.metallib"];
        NSFileManager *fm = [NSFileManager defaultManager];
        char tmp[PATH_MAX] = "";
        if (!confstr(_CS_DARWIN_USER_TEMP_DIR, tmp, sizeof tmp)) { fprintf(stderr, "no user temp dir\n"); return 3; }
        NSString *own = [@(tmp) stringByAppendingPathComponent:@"BigSurfRecipeSpool"];
        NSString *expect = strcmp(mode, "store") && !warm && !kept ? own : spool;   // where the recipe should land ("none": nowhere)
        [fm removeItemAtPath:own error:nil];
        for (NSString *d in @[ spool, sysDir, [scratch stringByAppendingPathComponent:@"aircache"], [scratch stringByAppendingPathComponent:@"mesa"] ])
            if (![fm createDirectoryAtPath:d withIntermediateDirectories:YES attributes:nil error:nil]) { fprintf(stderr, "cannot create %s\n", d.UTF8String); return 3; }
        if (![fm fileExistsAtPath:kernelLib] &&
            ![fm copyItemAtPath:[libs stringByAppendingPathComponent:@"linked_functions.metallib"] toPath:kernelLib error:nil]) {
            fprintf(stderr, "cannot copy linked_functions.metallib\n"); return 3; }
        NSString *visLib = [sysDir stringByAppendingPathComponent:@"visible_functions.metallib"];   // #722: recordable
        if (![fm fileExistsAtPath:visLib] &&
            ![fm copyItemAtPath:[libs stringByAppendingPathComponent:@"visible_functions.metallib"] toPath:visLib error:nil]) {
            fprintf(stderr, "cannot copy visible_functions.metallib\n"); return 3; }
        if (kept && !with_callee(spooled(spool, @"linked_kernel"), @"edge_fn")) { fprintf(stderr, "%s: run the store mode on this scratch first\n", mode); return 3; }
        NSString *nircache = [scratch stringByAppendingPathComponent:@"nircache"];
        // fill: the containers the store run's pipelines made (named by their key), then none left, and a fresh counter file
        NSSet *storeKeys = [NSSet setWithArray:[fm contentsOfDirectoryAtPath:nircache error:nil] ?: @[]];
        if (!strcmp(mode, "fill")) {
            for (NSString *n in [fm contentsOfDirectoryAtPath:nircache error:nil]) [fm removeItemAtPath:[nircache stringByAppendingPathComponent:n] error:nil];
            [fm removeItemAtPath:[scratch stringByAppendingPathComponent:[NSString stringWithFormat:@".nvmtl-route.LinkRecipeTests.%u", geteuid()]] error:nil];
        }
        NSString *recipes = [store stringByAppendingPathComponent:@"recipes"];
        if (warm) {
            if (!spooled(spool, nil).count && !spooled(recipes, nil).count) { fprintf(stderr, "%s: run the store mode on this scratch first\n", mode); return 3; }
            [fm createDirectoryAtPath:recipes withIntermediateDirectories:YES attributes:nil error:nil];
            for (NSString *n in [fm contentsOfDirectoryAtPath:spool error:nil]) {
                NSString *from = [spool stringByAppendingPathComponent:n], *to = [recipes stringByAppendingPathComponent:n];
                if (!strcmp(mode, "hit")) [fm removeItemAtPath:from error:nil];
                else { [fm removeItemAtPath:to error:nil]; [fm moveItemAtPath:from toPath:to error:nil]; }
            }
            if (!strcmp(mode, "hit")) [fm removeItemAtPath:recipes error:nil];
            [fm removeItemAtPath:[scratch stringByAppendingPathComponent:[NSString stringWithFormat:@".nvmtl-route.LinkRecipeTests.%u", geteuid()]] error:nil];
        }
        setenv("NVMTL_AIRCACHE", [scratch stringByAppendingPathComponent:@"aircache"].fileSystemRepresentation, 1);
        setenv("NVMTL_SHADER_STORE", store.fileSystemRepresentation, 1);
        setenv("NVMTL_RECIPE_LIBRARY_ROOT", root.fileSystemRepresentation, 1);
        setenv("MESA_SHADER_CACHE_DIR", [scratch stringByAppendingPathComponent:@"mesa"].fileSystemRepresentation, 1);
        setenv("NVMTL_LOG_PATH", [scratch stringByAppendingPathComponent:@"nvmtl.log"].fileSystemRepresentation, 0);
        setenv("NVMTL_SHADER_COMPILER", "nir", 1);
        void *bundle = dlopen(argv[1], RTLD_NOW);
        if (!bundle) { fprintf(stderr, "dlopen: %s\n", dlerror()); return 3; }
        id<MTLDevice> dev = class_createInstance(NSClassFromString(@"BigSurfMTLDevice"), 0);   // never initialised
        void **mainDevice = dlsym(bundle, "gNVMTLMainDevice");
        if (!mainDevice) { fprintf(stderr, "no gNVMTLMainDevice\n"); return 3; }
        *mainDevice = (__bridge void *)dev;
        if (![dev newCommandQueue]) { fprintf(stderr, "no queue (Vulkan backend down?)\n"); return 3; }
        if (!strcmp(mode, "entry")) {
            NSString *rel = @"System/Library/Frameworks/VideoToolbox.framework/Versions/A/Resources/default.metallib";
            NSString *vt = [root stringByAppendingPathComponent:rel];
            [fm createDirectoryAtPath:[vt stringByDeletingLastPathComponent] withIntermediateDirectories:YES attributes:nil error:nil];
            if (![fm fileExistsAtPath:vt] && ![fm copyItemAtPath:[@"/" stringByAppendingString:rel] toPath:vt error:nil]) {
                fprintf(stderr, "cannot copy VideoToolbox default.metallib\n"); return 3; }
            NSError *ve = nil;
            id<MTLLibrary> vlib = [dev newLibraryWithURL:[NSURL fileURLWithPath:vt] error:&ve];
            id<MTLFunction> f = [vlib newFunctionWithName:@"VTMTSComputeFunction"];
            CHECK(f != nil); if (!f) { fprintf(stderr, "VTMTSComputeFunction: %s\n", ve.localizedDescription.UTF8String ?: "not made"); return 1; }
            const NSUInteger declared = f.functionConstantsDictionary.count;
            CHECK(declared > 0);   // the #725 shape: constants declared, none given
            NSArray *got = spooled(spool, @"VTMTSComputeFunction");
            NSDictionary *r = got.firstObject;
            CHECK(got.count == 1 && [r[@"kind"] intValue] == 3 && [r[@"stage"] isEqual:@"kernel"] && [r[@"constants"] count] == 0 &&
                  [r[@"library"] isEqual:[@"/" stringByAppendingString:rel]]);
            const NSUInteger total = spooled(spool, nil).count;
            CHECK([vlib newFunctionWithName:@"VTMTSComputeFunction"] != nil && spooled(spool, nil).count == total);   // offered once
            printf("{\"case\":\"link-recipe-entry\",\"declared_constants\":%lu,\"recipes\":%lu,\"kind\":%d}\n", (unsigned long)declared,
                   (unsigned long)got.count, [r[@"kind"] intValue]);
            fprintf(stderr, "link-recipe entry: %s\n", failures ? "FAILED" : "ok");
            fflush(stdout); fflush(stderr);
            _exit(failures ? 1 : 0);
        }
        if (!strcmp(mode, "nofile")) {
            // #721: the same VTMTSComputeFunction from the library's file keeps no AIR; from newLibraryWithData: (a
            // library without a file, as CoreImage's run-time link makes) it spools no recipe, its fn= line reads library
            // "-", and its AIR is kept once as .nvmtl-air.<SHA-256> beside the route counter file.
            NSString *vt = @"/System/Library/Frameworks/VideoToolbox.framework/Versions/A/Resources/default.metallib";
            NSArray<NSString *> *(^airs)(void) = ^NSArray<NSString *> *(void) {
                NSMutableArray *a = [NSMutableArray new];
                for (NSString *d in @[ scratch, @"/private/var/tmp/BigSurfShaderSpool" ])
                    for (NSString *n in [fm contentsOfDirectoryAtPath:d error:nil])
                        if ([n hasPrefix:@".nvmtl-air."]) [a addObject:[d stringByAppendingPathComponent:n]];
                return a;
            };
            NSError *ve = nil;
            id<MTLLibrary> flib = [dev newLibraryWithURL:[NSURL fileURLWithPath:vt] error:&ve];
            CHECK([flib newFunctionWithName:@"VTMTSComputeFunction"] != nil);
            CHECK(route_text(scratch, @"VTMTSComputeFunction") != nil && airs().count == 0);   // a file: nothing kept
            NSData *bytes = [NSData dataWithContentsOfFile:vt];
            dispatch_data_t dd = dispatch_data_create(bytes.bytes, bytes.length, nil, DISPATCH_DATA_DESTRUCTOR_DEFAULT);
            id<MTLLibrary> dlib = [dev newLibraryWithData:dd error:&ve];
            const NSUInteger before = spooled(spool, nil).count;
            CHECK([dlib newFunctionWithName:@"VTMTSComputeFunction"] != nil && [dlib newFunctionWithName:@"VTMTSComputeFunction"] != nil);
            CHECK(spooled(spool, nil).count == before);   // no recipe for a library without a file
            NSString *t = route_text(scratch, @"VTMTSComputeFunction\t-\t");
            NSString *sha12 = nil;
            for (NSString *l in [t componentsSeparatedByString:@"\n"]) {
                NSArray *f = [l componentsSeparatedByString:@"\t"];
                if (f.count == 5 && [f[0] isEqual:@"fn=kernel"] && [f[1] isEqual:@"VTMTSComputeFunction"] && [f[2] isEqual:@"-"]) sha12 = f[3];
            }
            NSArray<NSString *> *kept = airs();
            CHECK(sha12.length == 12 && kept.count == 1);
            NSString *name = kept.firstObject.lastPathComponent;
            NSData *air = [NSData dataWithContentsOfFile:kept.firstObject];
            uint8_t h[32]; char hex[65]; CC_SHA256(air.bytes, (CC_LONG)air.length, h); nvmtl_recipe_hex(h, 32, hex);
            CHECK(sha12 && [name isEqual:[@".nvmtl-air." stringByAppendingString:@(hex)]] && [@(hex) hasPrefix:sha12]);
            printf("{\"case\":\"link-recipe-nofile\",\"kept\":%lu,\"air_bytes\":%lu,\"bitcode_sha12\":\"%s\"}\n", (unsigned long)kept.count,
                   (unsigned long)air.length, sha12.UTF8String ?: "-");
            fprintf(stderr, "link-recipe nofile: %s\n", failures ? "FAILED" : "ok");
            fflush(stdout); fflush(stderr);
            _exit(failures ? 1 : 0);
        }
        if (!strcmp(mode, "many")) {
            NSString *rel = @"System/Library/Frameworks/VideoToolbox.framework/Versions/A/Resources/default.metallib";
            NSString *vt = [root stringByAppendingPathComponent:rel];
            [fm createDirectoryAtPath:[vt stringByDeletingLastPathComponent] withIntermediateDirectories:YES attributes:nil error:nil];
            if (![fm fileExistsAtPath:vt] && ![fm copyItemAtPath:[@"/" stringByAppendingString:rel] toPath:vt error:nil]) {
                fprintf(stderr, "cannot copy VideoToolbox default.metallib\n"); return 3; }
            NSError *ve = nil;
            id<MTLLibrary> vlib = [dev newLibraryWithURL:[NSURL fileURLWithPath:vt] error:&ve];
            id<MTLFunction> f = [vlib newFunctionWithName:@"VTMTSComputeFunction1x1"];
            CHECK(f != nil); if (!f) { fprintf(stderr, "VTMTSComputeFunction1x1: %s\n", ve.localizedDescription.UTF8String ?: "not made"); return 1; }
            NSDictionary<NSString *, MTLFunctionConstant *> *declared = f.functionConstantsDictionary;
            static const uint8_t zero[64];
            // declared, then undeclared indices from 60000 up to total constants
            MTLFunctionConstantValues *(^values)(NSUInteger) = ^MTLFunctionConstantValues *(NSUInteger total) {
                MTLFunctionConstantValues *v = [MTLFunctionConstantValues new];
                for (MTLFunctionConstant *c in declared.allValues) [v setConstantValue:zero type:c.type atIndex:c.index];
                for (NSUInteger i = 0; declared.count + i < total; i++) [v setConstantValue:zero type:MTLDataTypeInt atIndex:60000 + i];
                return v;
            };
            const NSUInteger surface = 242;
            MTLFunctionConstantValues *all = values(surface);
            const NSUInteger before = spooled(spool, @"VTMTSComputeFunction1x1").count;
            id<MTLFunction> k = [vlib newFunctionWithName:@"VTMTSComputeFunction1x1" constantValues:all error:&ve];
            CHECK(k != nil); if (!k) fprintf(stderr, "specialized: %s\n", ve.localizedDescription.UTF8String ?: "?");
            NSArray *got = spooled(spool, @"VTMTSComputeFunction1x1");
            NSDictionary *r = got.count == before + 1 ? got.lastObject : nil;
            for (NSDictionary *x in got) if ([x[@"kind"] intValue] == 1) r = x;
            BOOL same = NO; nvmtl_recipe *sr = r ? strict(spool, r, &same) : NULL;
            CHECK(declared.count > 128 && declared.count <= surface && got.count == before + 1 && r &&
                  [r[@"kind"] intValue] == 1 && [r[@"constants"] count] == surface && sr && same && sr->n_constants == surface);
            MTLFunctionConstantValues *over = values(NVMTL_RECIPE_CONSTANTS_MAX + 1);   // one more than a recipe holds
            const NSUInteger total = spooled(spool, nil).count;
            id<MTLFunction> k2 = [vlib newFunctionWithName:@"VTMTSComputeFunction1x1" constantValues:over error:&ve];
            CHECK(k2 != nil); if (!k2) fprintf(stderr, "over the limit: %s\n", ve.localizedDescription.UTF8String ?: "?");
            NSString *rt = route_text(scratch, @"\nrecipes.too_large=1\n");
            CHECK(spooled(spool, nil).count == total && [rt containsString:@"\nrecipes.too_large=1\n"] && [rt containsString:@"\nrecipes.unspooled=0\n"]);
            printf("{\"case\":\"link-recipe-many\",\"declared_constants\":%lu,\"recorded_constants\":%u,\"too_large_line\":%d}\n",
                   (unsigned long)declared.count, sr ? sr->n_constants : 0, [rt containsString:@"\nrecipes.too_large=1\n"]);
            fprintf(stderr, "link-recipe many: %s\n", failures ? "FAILED" : "ok");
            fflush(stdout); fflush(stderr);
            _exit(failures ? 1 : 0);
        }
        NSError *e = nil;
        id<MTLLibrary> lib = [dev newLibraryWithURL:[NSURL fileURLWithPath:kernelLib] error:&e];
        id<MTLLibrary> vis = lib ? [dev newLibraryWithURL:[NSURL fileURLWithPath:visLib] error:&e] : nil;
        CHECK(lib && vis); if (!lib || !vis) { fprintf(stderr, "library: %s\n", e.localizedDescription.UTF8String); return 1; }
        MTLFunctionConstantValues *cv = [MTLFunctionConstantValues new];
        const uint32_t fc0 = 1; [cv setConstantValue:&fc0 type:MTLDataTypeUInt atIndex:0];
        id<MTLFunction> k = [lib newFunctionWithName:@"linked_kernel" constantValues:cv error:&e];
        MTLFunctionDescriptor *fd = [MTLFunctionDescriptor functionDescriptor];
        fd.name = @"edge_fn"; fd.specializedName = @"custom_fn";
        id<MTLFunction> edge = k ? [vis newFunctionWithDescriptor:fd error:&e] : nil;
        CHECK(k && edge); if (!edge) { fprintf(stderr, "function: %s\n", e.localizedDescription.UTF8String); return 1; }
        if (!kept) CHECK(!spooled(expect, @"linked_kernel").count);   // deferred: no recipe at function creation
        BOOL (^pipe_with)(id<MTLFunction>) = ^BOOL(id<MTLFunction> callee) {
            MTLComputePipelineDescriptor *cd = [MTLComputePipelineDescriptor new];
            cd.computeFunction = k;
            MTLLinkedFunctions *lf = [MTLLinkedFunctions linkedFunctions]; lf.functions = @[ callee ]; cd.linkedFunctions = lf;
            NSError *pe = nil;
            id ps = [dev newComputePipelineStateWithDescriptor:cd options:0 reflection:nil error:&pe];
            if (!ps) fprintf(stderr, "pipeline: %s\n", pe.localizedDescription.UTF8String);
            return ps != nil;
        };
        BOOL (^pipe)(void) = ^BOOL(void) { return pipe_with(edge); };
        NSDictionary *edgeRecipe = kept ? with_callee(spooled(spool, @"linked_kernel"), @"edge_fn") : nil;
        if (!strcmp(mode, "callee")) {   // #722: one constant set with another callee is another recipe
            fd.name = @"other_fn";
            id<MTLFunction> other = [vis newFunctionWithDescriptor:fd error:&e];
            CHECK(other && pipe_with(other));
            NSArray *rs = spooled(spool, @"linked_kernel");
            NSDictionary *o = with_callee(rs, @"other_fn"); BOOL same = NO; nvmtl_recipe *so = o ? strict(spool, o, &same) : NULL;
            CHECK(rs.count == 2 && o && ![o[@"_id"] isEqual:edgeRecipe[@"_id"]] && [o[@"constants"] isEqual:edgeRecipe[@"constants"]] &&
                  [[o[@"linked"] firstObject][@"symbol"] isEqual:@"custom_fn"] && so && same && so->n_linked == 1);
            printf("{\"case\":\"link-recipe-callee\",\"recipes\":%lu,\"ids_differ\":%d}\n", (unsigned long)rs.count,
                   o && ![o[@"_id"] isEqual:edgeRecipe[@"_id"]]);
            fprintf(stderr, "link-recipe callee: %s\n", failures ? "FAILED" : "ok");
            fflush(stdout); fflush(stderr);
            _exit(failures ? 1 : 0);
        }
        if (!strcmp(mode, "fill")) {   // #722: bigsurf-shaderfill's replay of the recipe makes the linked container
            int (*replay)(id<MTLDevice>, const nvmtl_recipe *, char *, size_t) = dlsym(bundle, "nvmtl_fill_replay");
            nvmtl_recipe *sr = strict(spool, edgeRecipe, NULL); char why[512] = "";
            // The libraries are opened where this test copied them (the layout of a copied capture under <scratch>/root).
            char at[NVMTL_RECIPE_PATH_MAX];
            if (sr) { snprintf(at, sizeof at, "%s%s", root.fileSystemRepresentation, sr->library); memcpy(sr->library, at, sizeof at); }
            for (uint32_t i = 0; sr && i < sr->n_linked; i++) {
                snprintf(at, sizeof at, "%s%s", root.fileSystemRepresentation, sr->linked[i].library); memcpy(sr->linked[i].library, at, sizeof at); }
            const int done = replay && sr ? replay(dev, sr, why, sizeof why) : -1;
            if (done != 1) fprintf(stderr, "replay: %d %s\n", done, why);
            NSArray *names = [fm contentsOfDirectoryAtPath:nircache error:nil]; const NSUInteger made = names.count;
            // one compile, its container under a key the recording process's link made
            CHECK(done == 1 && made == 1 && [storeKeys containsObject:names.firstObject] &&
                  route_text(scratch, @"\nnircache.hit=0\nnircache.miss=1\n") != nil);
            printf("{\"case\":\"link-recipe-fill\",\"replayed\":%d,\"nircache_files\":%lu}\n", done, (unsigned long)made);
            fprintf(stderr, "link-recipe fill: %s\n", failures ? "FAILED" : "ok");
            fflush(stdout); fflush(stderr);
            _exit(failures ? 1 : 0);
        }
        CHECK(pipe());
        NSArray *after = spooled(expect, @"linked_kernel");
        if (strcmp(mode, "store") && !warm) CHECK(!spooled(spool, nil).count);   // the refused store spool got nothing
        if (!strcmp(mode, "none")) {
            CHECK(!after.count && !spooled(own, nil).count);
            NSString *got = route_text(scratch, @"\nrecipes.unspooled=1\n");
            CHECK([got containsString:@"\nrecipes.unspooled=1\n"]);
            printf("{\"case\":\"link-recipe-none\",\"recipes\":%lu,\"unspooled_line\":%d}\n", (unsigned long)after.count,
                   [got containsString:@"\nrecipes.unspooled=1\n"]);
            fprintf(stderr, "link-recipe none: %s\n", failures ? "FAILED" : "ok");
            fflush(stdout); fflush(stderr);
            _exit(failures ? 1 : 0);
        }
        if (!strcmp(mode, "have")) {   // the store has it: a hit offers nothing
            CHECK(!after.count && pipe() && !spooled(spool, nil).count && spooled(recipes, @"linked_kernel").count == 1);
            fprintf(stderr, "link-recipe have: %s\n", failures ? "FAILED" : "ok");
            printf("{\"case\":\"link-recipe-have\",\"spooled\":%lu}\n", (unsigned long)spooled(spool, nil).count);
            fflush(stdout); fflush(stderr);
            _exit(failures ? 1 : 0);
        }
        if (warm) CHECK(route_text(scratch, @"\nnircache.miss=0\n") != nil);   // no compile ran: the link hit the nircache
        CHECK(after.count == 1);
        NSDictionary *r = after.firstObject;
        NSArray *c0 = [r[@"constants"] isKindOfClass:[NSArray class]] ? [r[@"constants"] firstObject] : nil;
        CHECK([r[@"kind"] intValue] == 1 && [r[@"stage"] isEqual:@"kernel"] &&
              [r[@"library"] isEqual:@"/System/Library/BigSurfTest/linked_functions.metallib"] && [r[@"constants"] count] == 1 &&
              [c0 isKindOfClass:[NSArray class]] && [c0[0] intValue] == 0 && [c0[1] intValue] == MTLDataTypeUInt && [c0[2] isEqual:@"01000000"]);
        // #722: its linked function, which the strict reader takes and re-encodes to the same bytes
        NSArray *lk = r[@"linked"]; NSDictionary *l0 = [lk isKindOfClass:[NSArray class]] ? lk.firstObject : nil;
        CHECK(lk.count == 1 && [l0[@"symbol"] isEqual:@"custom_fn"] && [l0[@"function"] isEqual:@"edge_fn"] &&
              [l0[@"library"] isEqual:@"/System/Library/BigSurfTest/visible_functions.metallib"] &&
              [l0[@"library_sha256"] isEqual:sha256_hex(visLib)] && [l0[@"bitcode_sha256"] length] == 64);
        BOOL same = NO; nvmtl_recipe *sr = strict(expect, r, &same);
        CHECK(sr && same && sr->n_linked == 1 && !strcmp(sr->linked[0].function, "edge_fn") && sr->n_constants == 1);
        const NSUInteger total = spooled(expect, nil).count;
        CHECK(pipe());   // the same link again: a nircache hit spools nothing
        CHECK(spooled(expect, nil).count == total);
        NSData *cj = [NSJSONSerialization dataWithJSONObject:[r[@"constants"] isKindOfClass:[NSArray class]] ? r[@"constants"] : @[] options:0 error:nil];
        if (!strcmp(mode, "own")) [fm removeItemAtPath:own error:nil];
        printf("{\"case\":\"link-recipe-%s\",\"recipes\":%lu,\"kind\":%d,\"stage\":\"%s\",\"constants\":%s}\n", mode, (unsigned long)after.count,
               [r[@"kind"] intValue], [r[@"stage"] description].UTF8String ?: "", [[NSString alloc] initWithData:cj encoding:NSUTF8StringEncoding].UTF8String ?: "[]");
        fprintf(stderr, "link-recipe: %s\n", failures ? "FAILED" : "ok");
        fflush(stdout); fflush(stderr);
        _exit(failures ? 1 : 0);   // inside the pool: objects of the uninitialised device must not reach their dealloc
    }
}
