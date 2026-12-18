// #218 / #362: a post-tessellation vertex function under a nir route (loginwindow makes 64 commonprofile_vert* functions
// from AvatarKit's default.metallib on every boot and never builds a pipeline from them). The plugin is loaded as EncodeCostTests loads it, over the xe
// noop shim; the library is a BigSurfMTLLibrary whose entry text carries the !air.vertex node and its air.patch
// operand as an AIR module does (the frontend refuses such an entry, BSN_E_TESSELLATION, frontend/bsn.cpp).
//
// The child process makes the function (newFunctionWithName: and newFunctionWithName:constantValues:error:) and
// builds a render pipeline from it, then exits, which writes the route counter file (.nvmtl-route.*) beside
// NVMTL_LOG_PATH. The parent reads that file:
//   - making the function: an object with no module, the patch type and control-point count of its AIR, no refusal
//     and no fallback counted, no refusal record;
//   - the pipeline: under nir refused ("[tessellation]") and counted once per build (two builds: refusals=2);
//     under nir-fallback the function is made again on the old path at that point (here the stub AIR has no
//     bitcode, so it fails there, the error names that path).
//
// Build:
//   xcrun clang -target x86_64-apple-macos14.4 -fobjc-arc -O1 -Wall -Wextra tests/TessHoldTests.m -o TessHoldTests \
//     -framework Foundation -framework Metal
// Run (one process per route; DIR a new empty folder):
//   ENV="MESA_SHADER_CACHE_DISABLE=true INTEL_STUB_GPU_PLATFORM=lnl DYLD_INSERT_LIBRARIES=<shim>/libbsxe_xe_noop_drm_shim.dylib NVMTL_NO_POOL_REUSE=1"
//   env $ENV NVMTL_SHADER_COMPILER=nir NVMTL_LOG_PATH=DIR/nvmtl.log ./TessHoldTests <bundle>/Contents/MacOS/BigSurfMTLDriver nir DIR
//   env $ENV NVMTL_SHADER_COMPILER=nir-fallback NVMTL_LOG_PATH=DIR/nvmtl.log ./TessHoldTests <bundle>/... nir-fallback DIR
// Exits 0 when every check holds.
#import <Foundation/Foundation.h>
#import <Metal/Metal.h>
#include <dlfcn.h>
#include <sys/wait.h>
#include <unistd.h>
#include <objc/runtime.h>

static int failures;
#define CHECK(c) do { if (!(c)) { fprintf(stderr, "FAILED %s:%d: %s\n", __FILE__, __LINE__, #c); failures++; } } while (0)
static void *ivar(id obj, const char *name) {
    Ivar v = class_getInstanceVariable(object_getClass(obj), name);
    if (!v) { fprintf(stderr, "no ivar %s\n", name); _exit(3); }
    return (uint8_t *)(__bridge void *)obj + ivar_getOffset(v);
}
static void set_obj(id obj, const char *name, id value) {
    object_setIvar(obj, class_getInstanceVariable(object_getClass(obj), name), value);
}

static NSString *const kEntry = @"commonprofile_vert0123";
static NSString *const kOther = @"plain_vert";
// One module, two vertex entries: the post-tessellation one (node !0 lists !7, the air.patch node) and a plain one.
static NSString *air_text(void) {
    NSMutableString *s = [NSMutableString stringWithString:
        @"; ModuleID = 'commonprofile'\n"
         "define <{ <4 x float> }> @commonprofile_vert0123(ptr %patch, <2 x float> %position_in_patch) {\n"
         "entry:\n  ret <{ <4 x float> }> undef\n}\n"
         "define <{ <4 x float> }> @plain_vert(i32 %vid) {\n"
         "entry:\n  ret <{ <4 x float> }> undef\n}\n"
         "!air.vertex = !{!0, !10}\n"
         "!0 = !{ptr @commonprofile_vert0123, !1, !2, !7}\n"
         "!1 = !{!3}\n!2 = !{!4, !8}\n"
         "!3 = !{!\"air.position\", !\"air.arg_type_name\", !\"float4\"}\n"
         "!4 = !{i32 0, !\"air.patch_control_point_input\", !5, !6}\n"
         "!5 = !{!\"air.patch_control_point_function\", ptr @control.MTL_CONTROL_POINT_FN}\n"
         "!6 = !{!\"air.location_index\", i32 0, i32 1, !\"air.arg_type_name\", !\"float3\"}\n"
         "!7 = !{!\"air.patch\", !\"triangle\", !\"air.patch_control_point\", i32 3}\n"
         "!8 = !{i32 1, !\"air.position_in_patch\", !\"air.arg_type_name\", !\"float2\"}\n"
         "!10 = !{ptr @plain_vert, !1, !11}\n!11 = !{}\n"];
    while (s.length < 4200) [s appendString:@"; padding so the text is long enough to be kept with its answers\n"];
    return [s copy];
}

// #362: the same entry as GPUCompiler's reader prints it on the Surface: typed pointers, so the entry node names the
// function after its pointer type (`<{ <4 x float> }> (...)* @name`), not after `ptr`. A quad patch, 16 control points.
static NSString *const kTyped = @"commonprofile_vert4567";
static NSString *air_text_typed(void) {
    NSMutableString *s = [NSMutableString stringWithString:
        @"; ModuleID = 'commonprofile'\n"
         "%struct.patch_t = type { [16 x <3 x float>] }\n"
         "define <{ <4 x float> }> @commonprofile_vert4567(%struct.patch_t addrspace(1)* %patch, <2 x float> %position_in_patch) {\n"
         "entry:\n  ret <{ <4 x float> }> undef\n}\n"
         "!air.vertex = !{!15}\n"
         "!15 = !{<{ <4 x float> }> (%struct.patch_t addrspace(1)*, <2 x float>)* @commonprofile_vert4567, !16, !19, !39}\n"
         "!16 = !{!17}\n!17 = !{!\"air.position\", !\"air.arg_type_name\", !\"float4\"}\n"
         "!19 = !{!20, !21}\n"
         "!20 = !{i32 0, !\"air.patch_control_point_input\", !22, !23}\n"
         "!21 = !{i32 1, !\"air.position_in_patch\", !\"air.arg_type_name\", !\"float2\"}\n"
         "!22 = !{!\"air.patch_control_point_function\", void ()* @control.MTL_CONTROL_POINT_FN}\n"
         "!23 = !{!\"air.location_index\", i32 0, i32 1, !\"air.arg_type_name\", !\"float3\"}\n"
         "!39 = !{!\"air.patch\", !\"quad\", !\"air.patch_control_point\", i32 16}\n"];
    while (s.length < 4200) [s appendString:@"; padding so the text is long enough to be kept with its answers\n"];
    return [s copy];
}

static int child(const char *route) {
    Class D = NSClassFromString(@"BigSurfMTLDevice"), L = NSClassFromString(@"BigSurfMTLLibrary");
    if (!D || !L) { fprintf(stderr, "no BigSurfMTLDevice / BigSurfMTLLibrary\n"); return 3; }
    id<MTLDevice> dev = class_createInstance(D, 0);   // never initialised: no accelerator port
    id lib = [L new];
    NSString *ll = air_text();
    NSData *bc = [NSData dataWithBytes:"BC\xc0\xde" length:4];   // no real bitcode: nothing may be compiled at function time
    set_obj(lib, "_fns", @{ kEntry: bc, kOther: bc, kTyped: bc });
    set_obj(lib, "_stages", @{ kEntry: @"vertex", kOther: @"vertex", kTyped: @"vertex" });
    set_obj(lib, "_airs", @{ kEntry: ll, kOther: ll, kTyped: air_text_typed() });

    id<MTLFunction> f = [lib newFunctionWithName:kEntry];
    CHECK(f != nil);
    CHECK(f && *(BOOL *)ivar(f, "_tessHeld"));
    CHECK(f && *(__strong NSData **)ivar(f, "_spirv") == nil);
    CHECK(f.patchType == MTLPatchTypeTriangle);
    CHECK(f.patchControlPointCount == 3);
    CHECK([f.name isEqualToString:kEntry]);
    NSError *e = nil;
    id<MTLFunction> g = [lib newFunctionWithName:kEntry constantValues:[MTLFunctionConstantValues new] error:&e];
    CHECK(g != nil && e == nil);
    CHECK(g && *(BOOL *)ivar(g, "_tessHeld"));
    id<MTLFunction> t = [lib newFunctionWithName:kTyped];
    CHECK(t && *(BOOL *)ivar(t, "_tessHeld"));
    CHECK(t && *(__strong NSData **)ivar(t, "_spirv") == nil);
    CHECK(t.patchType == MTLPatchTypeQuad);
    CHECK(t.patchControlPointCount == 16);
    e = nil;
    id<MTLFunction> tc = [lib newFunctionWithName:kTyped constantValues:[MTLFunctionConstantValues new] error:&e];
    CHECK(tc && e == nil && *(BOOL *)ivar(tc, "_tessHeld"));

    MTLRenderPipelineDescriptor *d = [MTLRenderPipelineDescriptor new];
    d.vertexFunction = f; d.colorAttachments[0].pixelFormat = MTLPixelFormatBGRA8Unorm;
    for (int i = 0; i < 2; i++) {
        e = nil;
        id ps = [dev newRenderPipelineStateWithDescriptor:d error:&e];
        CHECK(ps == nil && e != nil);
        NSString *why = e.localizedDescription ?: @"";
        if (!strcmp(route, "nir")) CHECK([why rangeOfString:@"[tessellation] post-tessellation vertex function"].location != NSNotFound);
        else CHECK([why rangeOfString:@"could not make the post-tessellation function"].location != NSNotFound);
        if (i == 0) fprintf(stderr, "pipeline: %s\n", why.UTF8String);
    }
    fprintf(stderr, "child %s: %s\n", route, failures ? "FAILED" : "ok");
    fflush(stderr);
    exit(failures ? 1 : 0);   // exit, not _exit: the plugin writes its route counters at exit
}

static long counter(NSString *text, NSString *key) {
    for (NSString *line in [text componentsSeparatedByString:@"\n"])
        if ([line hasPrefix:[key stringByAppendingString:@"="]]) return [[line substringFromIndex:key.length + 1] integerValue];
    return -1;
}

int main(int argc, char **argv) {
    if (argc < 4) { fprintf(stderr, "usage: TessHoldTests <BigSurfMTLDriver> nir|nir-fallback DIR\n"); return 2; }
    const pid_t pid = fork();
    if (pid < 0) return 3;
    if (pid == 0) {
        @autoreleasepool {
            if (!dlopen(argv[1], RTLD_NOW)) { fprintf(stderr, "dlopen: %s\n", dlerror()); _exit(3); }
            return child(argv[2]);
        }
    }
    int st = 0; waitpid(pid, &st, 0);
    CHECK(WIFEXITED(st) && WEXITSTATUS(st) == 0);
    @autoreleasepool {
        NSString *dir = @(argv[3]);
        NSArray *names = [[NSFileManager defaultManager] contentsOfDirectoryAtPath:dir error:nil];
        NSString *stats = nil; BOOL record = NO;
        for (NSString *n in names) {
            if ([n hasPrefix:@".nvmtl-route."]) stats = [NSString stringWithContentsOfFile:[dir stringByAppendingPathComponent:n] encoding:NSUTF8StringEncoding error:nil];
            if ([n hasPrefix:@".nvmtl-fail."]) {
                NSString *r = [NSString stringWithContentsOfFile:[dir stringByAppendingPathComponent:n] encoding:NSUTF8StringEncoding error:nil];
                if (([r rangeOfString:kEntry].location != NSNotFound || [r rangeOfString:kTyped].location != NSNotFound) &&
                    [r rangeOfString:@"post-tessellation"].location != NSNotFound) record = YES;
            }
        }
        CHECK(stats != nil);
        if (!strcmp(argv[2], "nir")) {
            CHECK(counter(stats, @"refusals") == 2);   // the two pipeline builds; none when the functions were made
            CHECK(!record);                              // the hold never reached the frontend
        } else {
            CHECK(counter(stats, @"refusals") <= 0);
        }
        CHECK(counter(stats, @"fallbacks") <= 0);
        fprintf(stderr, "route counters:\n%s\n", [stats substringToIndex:MIN(stats.length, (NSUInteger)600)].UTF8String ?: "(none)");
    }
    fprintf(stderr, "%s: %s\n", argv[2], failures ? "FAILED" : "ok");
    return failures ? 1 : 0;
}
