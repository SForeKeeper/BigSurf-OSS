// #891: Metal's contract for an entry the translator refuses. newFunctionWithName: returns nil only for a name the
// library does not hold; a back-end failure is reported by the pipeline made from the function, as an NSError in
// MTLLibraryErrorDomain / MTLLibraryErrorCompileFailure (Stats 3.1.0 force-unwraps makeFunction, #869).
// The plugin is loaded as TessHoldTests loads it, over the xe noop shim; the library is a BigSurfMTLLibrary whose
// entries carry AIR text but no real bitcode, so under bigsurf_shader_compiler=nir (the route #891's acceptance names)
// the frontend refuses every one of them. (The SPIR-V route translates the text, and nir-fallback falls back to it.)
//
// Build:
//   xcrun clang -target x86_64-apple-macos14.4 -fobjc-arc -O1 -Wall -Wextra tests/RefusedFunctionTests.m -o RefusedFunctionTests \
//     -framework Foundation -framework Metal
// Run (DIR a new empty folder):
//   ENV="MESA_SHADER_CACHE_DISABLE=true INTEL_STUB_GPU_PLATFORM=lnl DYLD_INSERT_LIBRARIES=<shim>/libintel_noop_drm_shim.dylib NVMTL_NO_POOL_REUSE=1"
//   env $ENV NVMTL_SHADER_COMPILER=nir NVMTL_LOG_PATH=DIR/nvmtl.log ./RefusedFunctionTests <bundle>/Contents/MacOS/BigSurfMTLDriver nir
// Exits 0 when every check holds.
#import <Foundation/Foundation.h>
#import <Metal/Metal.h>
#include <dlfcn.h>
#include <unistd.h>
#include <objc/runtime.h>

static int failures;
#define CHECK(c) do { if (!(c)) { fprintf(stderr, "FAILED %s:%d: %s\n", __FILE__, __LINE__, #c); failures++; } } while (0)
static id get_obj(id obj, const char *name) {
    Ivar v = class_getInstanceVariable(object_getClass(obj), name);
    if (!v) { fprintf(stderr, "no ivar %s\n", name); _exit(3); }
    return object_getIvar(obj, v);
}
static void set_obj(id obj, const char *name, id value) {
    Ivar v = class_getInstanceVariable(object_getClass(obj), name);
    if (!v) { fprintf(stderr, "no ivar %s\n", name); _exit(3); }
    object_setIvar(obj, v, value);
}

static NSString *const kKernel = @"refused_kernel";
static NSString *const kVertex = @"refused_vertex";
static NSString *air_text(void) {
    return @"; ModuleID = 'refused'\n"
            "define void @refused_kernel(float addrspace(1)* %out) {\nentry:\n  ret void\n}\n"
            "define <{ <4 x float> }> @refused_vertex(i32 %vid) {\nentry:\n  ret <{ <4 x float> }> undef\n}\n"
            "!air.kernel = !{!0}\n"
            "!air.vertex = !{!10}\n"
            "!0 = !{void (float addrspace(1)*)* @refused_kernel, !1, !2}\n"
            "!1 = !{}\n"
            "!2 = !{!3}\n"
            "!3 = !{i32 0, !\"air.buffer\", !\"air.location_index\", i32 0, i32 1, !\"air.read_write\", !\"air.address_space\", i32 1, "
            "!\"air.arg_type_size\", i32 4, !\"air.arg_type_align_size\", i32 4, !\"air.arg_type_name\", !\"float\", !\"air.arg_name\", !\"out\"}\n"
            "!10 = !{<{ <4 x float> }> (i32)* @refused_vertex, !11, !12}\n"
            "!11 = !{!13}\n!12 = !{}\n"
            "!13 = !{!\"air.position\", !\"air.arg_type_name\", !\"float4\"}\n"
            "!20 = !{i1* @scale.MTL_FC_INIT_scale, !\"float\", !\"scale\", i32 0, i1 false}\n";
}

static BOOL refusal_error(NSError *e, id fn) {
    NSString *why = fn ? get_obj(fn, "_refusal") : nil;
    return e && [e.domain isEqualToString:MTLLibraryErrorDomain] && e.code == MTLLibraryErrorCompileFailure && why.length &&
           [e.localizedDescription rangeOfString:why].location != NSNotFound;
}

static int run(const char *route) {
    Class D = NSClassFromString(@"BigSurfMTLDevice"), L = NSClassFromString(@"BigSurfMTLLibrary");
    if (!D || !L) { fprintf(stderr, "no BigSurfMTLDevice / BigSurfMTLLibrary\n"); return 3; }
    id<MTLDevice> dev = class_createInstance(D, 0);   // never initialised: no accelerator port
    id<MTLLibrary> lib = [L new];
    NSString *ll = air_text();
    NSData *bc = [NSData dataWithBytes:"BC\xc0\xde" length:4];   // no real bitcode: the translator refuses both entries
    set_obj(lib, "_fns", @{ kKernel: bc, kVertex: bc });
    set_obj(lib, "_stages", @{ kKernel: @"kernel", kVertex: @"vertex" });
    set_obj(lib, "_airs", @{ kKernel: ll, kVertex: ll });

    // A name the library does not hold is the only nil.
    CHECK([lib newFunctionWithName:@"no_such_function"] == nil);
    NSError *e = nil;
    CHECK([lib newFunctionWithName:@"no_such_function" constantValues:[MTLFunctionConstantValues new] error:&e] == nil);
    CHECK(e && [e.domain isEqualToString:MTLLibraryErrorDomain] && e.code == MTLLibraryErrorFunctionNotFound);
    MTLFunctionDescriptor *nd = [MTLFunctionDescriptor functionDescriptor]; nd.name = @"no_such_function";
    e = nil;
    CHECK([lib newFunctionWithDescriptor:nd error:&e] == nil);
    CHECK(e && [e.domain isEqualToString:MTLLibraryErrorDomain] && e.code == MTLLibraryErrorFunctionNotFound);

    // The refused kernel is a function, with its properties from the AIR.
    id<MTLFunction> k = [lib newFunctionWithName:kKernel];
    CHECK(k != nil);
    if (!k) { fprintf(stderr, "%s: FAILED (no function)\n", route); return 1; }
    CHECK(get_obj(k, "_spirv") == nil);
    NSString *why = get_obj(k, "_refusal");
    CHECK(why.length > 0);
    CHECK([why rangeOfString:@"NIR route"].location != NSNotFound);
    fprintf(stderr, "refusal: %s\n", why.UTF8String ?: "(none)");
    CHECK([k.name isEqualToString:kKernel]);
    CHECK(k.functionType == MTLFunctionTypeKernel);
    CHECK(k.options == MTLFunctionOptionNone);
    CHECK(k.patchType == MTLPatchTypeNone && k.patchControlPointCount == -1);
    MTLFunctionConstant *fc = k.functionConstantsDictionary[@"scale"];
    CHECK(fc != nil && fc.index == 0 && fc.type == MTLDataTypeFloat);
    (void)k.vertexAttributes; (void)k.stageInputAttributes; (void)[k newArgumentEncoderWithBufferIndex:0];

    // Compute pipelines fail with the refusal: plain, with reflection, from a descriptor, asynchronously.
    e = nil;
    CHECK([dev newComputePipelineStateWithFunction:k error:&e] == nil);
    CHECK(refusal_error(e, k));
    fprintf(stderr, "pipeline: %s\n", e.localizedDescription.UTF8String ?: "(none)");
    e = nil; MTLComputePipelineReflection *r = (MTLComputePipelineReflection *)@"stale";
    CHECK([dev newComputePipelineStateWithFunction:k options:MTLPipelineOptionBindingInfo reflection:&r error:&e] == nil);
    CHECK(refusal_error(e, k) && r == nil);
    MTLComputePipelineDescriptor *cd = [MTLComputePipelineDescriptor new]; cd.computeFunction = k;
    e = nil; r = (MTLComputePipelineReflection *)@"stale";
    CHECK([dev newComputePipelineStateWithDescriptor:cd options:MTLPipelineOptionNone reflection:&r error:&e] == nil);
    CHECK(refusal_error(e, k) && r == nil);
    __block int handled = 0; __block BOOL asyncOK = YES;
    dispatch_semaphore_t done = dispatch_semaphore_create(0);
    [dev newComputePipelineStateWithFunction:k completionHandler:^(id<MTLComputePipelineState> ps, NSError *he) {
        if (ps || !refusal_error(he, k)) asyncOK = NO;
        handled++; dispatch_semaphore_signal(done); }];
    [dev newComputePipelineStateWithFunction:k options:MTLPipelineOptionNone
                           completionHandler:^(id<MTLComputePipelineState> ps, MTLComputePipelineReflection *hr, NSError *he) {
        if (ps || hr || !refusal_error(he, k)) asyncOK = NO;
        handled++; dispatch_semaphore_signal(done); }];
    [dev newComputePipelineStateWithDescriptor:cd options:MTLPipelineOptionNone
                             completionHandler:^(id<MTLComputePipelineState> ps, MTLComputePipelineReflection *hr, NSError *he) {
        if (ps || hr || !refusal_error(he, k)) asyncOK = NO;
        handled++; dispatch_semaphore_signal(done); }];
    for (int i = 0; i < 3; i++)
        CHECK(dispatch_semaphore_wait(done, dispatch_time(DISPATCH_TIME_NOW, 30 * NSEC_PER_SEC)) == 0);
    CHECK(handled == 3 && asyncOK);

    // The specialized and descriptor variants return the function too, and its pipeline fails the same way.
    e = nil;
    id<MTLFunction> k0 = [lib newFunctionWithName:kKernel constantValues:[MTLFunctionConstantValues new] error:&e];
    CHECK(k0 != nil && e == nil && [get_obj(k0, "_refusal") length] > 0);
    MTLFunctionConstantValues *cv = [MTLFunctionConstantValues new]; float scale = 2.0f;
    [cv setConstantValue:&scale type:MTLDataTypeFloat atIndex:0];
    e = nil;
    id<MTLFunction> ks = [lib newFunctionWithName:kKernel constantValues:cv error:&e];
    CHECK(ks != nil && e == nil && [get_obj(ks, "_refusal") length] > 0);
    e = nil;
    CHECK(ks && [dev newComputePipelineStateWithFunction:ks error:&e] == nil && refusal_error(e, ks));
    MTLFunctionDescriptor *fd = [MTLFunctionDescriptor functionDescriptor]; fd.name = kKernel; fd.constantValues = cv;
    e = nil;
    id<MTLFunction> kd = [lib newFunctionWithDescriptor:fd error:&e];
    CHECK(kd != nil && e == nil);
    e = nil;
    CHECK(kd && [dev newComputePipelineStateWithFunction:kd error:&e] == nil && refusal_error(e, kd));
    __block BOOL viaHandler = NO;
    [lib newFunctionWithName:kKernel constantValues:cv completionHandler:^(id<MTLFunction> hf, NSError *he) { viaHandler = hf && !he; }];
    CHECK(viaHandler);

    // Render pipelines fail with the refusal of their vertex stage.
    id<MTLFunction> v = [lib newFunctionWithName:kVertex];
    CHECK(v != nil && v.functionType == MTLFunctionTypeVertex);
    MTLRenderPipelineDescriptor *rd = [MTLRenderPipelineDescriptor new];
    rd.vertexFunction = v; rd.colorAttachments[0].pixelFormat = MTLPixelFormatBGRA8Unorm;
    e = nil;
    CHECK(v && [dev newRenderPipelineStateWithDescriptor:rd error:&e] == nil && refusal_error(e, v));
    e = nil; MTLRenderPipelineReflection *rr = (MTLRenderPipelineReflection *)@"stale";
    CHECK(v && [dev newRenderPipelineStateWithDescriptor:rd options:MTLPipelineOptionNone reflection:&rr error:&e] == nil &&
          refusal_error(e, v) && rr == nil);
    __block BOOL renderOK = NO;
    [dev newRenderPipelineStateWithDescriptor:rd completionHandler:^(id<MTLRenderPipelineState> ps, NSError *he) {
        renderOK = !ps && refusal_error(he, v); dispatch_semaphore_signal(done); }];
    CHECK(dispatch_semaphore_wait(done, dispatch_time(DISPATCH_TIME_NOW, 30 * NSEC_PER_SEC)) == 0 && renderOK);

    fprintf(stderr, "%s: %s\n", route, failures ? "FAILED" : "ok");
    fflush(stderr);
    _exit(failures ? 1 : 0);   // the never-initialised device is not torn down
}

int main(int argc, char **argv) {
    if (argc < 3) { fprintf(stderr, "usage: RefusedFunctionTests <BigSurfMTLDriver> nir\n"); return 2; }
    if (strcmp(argv[2], "nir")) { fprintf(stderr, "only the nir route refuses these entries\n"); return 2; }
    @autoreleasepool {
        if (!dlopen(argv[1], RTLD_NOW)) { fprintf(stderr, "dlopen: %s\n", dlerror()); return 3; }
        return run(argv[2]);
    }
}
