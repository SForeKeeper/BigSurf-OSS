// GPU D4a: a render pipeline whose fragment function holds a nullptr device pointer (a phi of a buffer pointer and
// null, compared with null) is created on the NIR route, with both stages built from containers. Setup Assistant's
// bookend pane hung when textFragment was refused (translator.ptrPhiOf) and its textPipeline was nil.
// The plugin is loaded as PixelRouteTests loads it (noop xe shim, an uninitialised BigSurfMTLDevice); the bool function
// constant at index 0 is made false and true, as Setup Assistant's renderAntialiased.
//
// Build: xcrun clang -target x86_64-apple-macos14.4 -fobjc-arc -O1 -Wall -Wextra tests/NullPointerPipelineTests.m \
//          -o NullPointerPipelineTests -framework Foundation -framework Metal
//        <metal toolchain>/metal -std=metal3.0 -mmacosx-version-min=14.4 tests/NullPointerText.metal -o null_text.metallib
// Run:   env MESA_SHADER_CACHE_DISABLE=true INTEL_STUB_GPU_PLATFORM=lnl DYLD_FALLBACK_LIBRARY_PATH=<userland>/stage/lib \
//          DYLD_INSERT_LIBRARIES=<userland>/stage/lib/libintel_noop_drm_shim.dylib NVMTL_NO_POOL_REUSE=1 \
//          NVMTL_LOG_PATH=<dir>/nvmtl.log NVMTL_SHADER_COMPILER=nir \
//          ./NullPointerPipelineTests <bundle>/Contents/MacOS/BigSurfMTLDriver null_text.metallib null_text_vertex null_text_fragment
// The same run on a private copy of SetupAssistantSupportUI's default.metallib takes textVertex textFragment.
// Exit 0 when every pipeline is created from containers; 1 otherwise.
#import <Foundation/Foundation.h>
#import <Metal/Metal.h>
#include <dlfcn.h>
#include <objc/runtime.h>
#include <string.h>
#include <unistd.h>

static id ivarObj(id obj, const char *name)
{
    Ivar v = obj ? class_getInstanceVariable(object_getClass(obj), name) : NULL;
    return v ? object_getIvar(obj, v) : nil;
}
static const char *kind(id fn)   // the module a function holds: "spirv", "container" or "none"
{
    NSData *d = ivarObj(fn, "_spirv"); uint32_t w = 0;
    if (d.length >= 4) memcpy(&w, d.bytes, 4);
    return w == 0x07230203u ? "spirv" : w == 0x434E5342u ? "container" : "none";
}

int main(int argc, char **argv)
{
    if (argc != 5) { fprintf(stderr, "usage: NullPointerPipelineTests <BigSurfMTLDriver> <metallib> <vertex> <fragment>\n"); return 2; }
    int failures = 0;
    @autoreleasepool {
        void *bundle = dlopen(argv[1], RTLD_NOW);
        if (!bundle) { fprintf(stderr, "dlopen: %s\n", dlerror()); return 3; }
        id<MTLDevice> dev = class_createInstance(NSClassFromString(@"BigSurfMTLDevice"), 0);   // never initialised
        void **mainDevice = dlsym(bundle, "gNVMTLMainDevice");
        if (!mainDevice) { fprintf(stderr, "no gNVMTLMainDevice\n"); return 3; }
        *mainDevice = (__bridge void *)dev;
        if (![dev newCommandQueue]) { fprintf(stderr, "no queue (Vulkan backend down?)\n"); return 3; }
        NSError *e = nil;
        id<MTLLibrary> lib = [dev newLibraryWithURL:[NSURL fileURLWithPath:@(argv[2])] error:&e];
        if (!lib) { fprintf(stderr, "library: %s\n", e.description.UTF8String); return 4; }
        id<MTLFunction> vert = [lib newFunctionWithName:@(argv[3])];
        if (!vert) { fprintf(stderr, "no vertex function %s\n", argv[3]); return 4; }
        for (int antialiased = 0; antialiased < 2; antialiased++) {
            MTLFunctionConstantValues *cv = [MTLFunctionConstantValues new];
            const bool v = antialiased;
            [cv setConstantValue:&v type:MTLDataTypeBool atIndex:0];
            e = nil;
            id<MTLFunction> frag = [lib newFunctionWithName:@(argv[4]) constantValues:cv error:&e];
            const char *kf = kind(frag), *kv = kind(vert);
            MTLRenderPipelineDescriptor *pd = [MTLRenderPipelineDescriptor new];
            pd.vertexFunction = vert; pd.fragmentFunction = frag;
            pd.colorAttachments[0].pixelFormat = MTLPixelFormatBGRA8Unorm;
            e = nil;
            id<MTLRenderPipelineState> ps = frag ? [dev newRenderPipelineStateWithDescriptor:pd error:&e] : nil;
            const int ok = ps && !strcmp(kf, "container") && !strcmp(kv, "container");
            printf("{\"fragment\": \"%s\", \"constant0\": %d, \"vertex_module\": \"%s\", \"fragment_module\": \"%s\", \"pipeline\": %s}\n",
                   argv[4], antialiased, kv, kf, ps ? "true" : "false");
            if (!ok) { failures++; if (e) fprintf(stderr, "  %s\n", e.description.UTF8String); }
        }
        fflush(stdout);
        _exit(failures ? 1 : 0);   // inside the pool: the uninitialised device must not reach its dealloc
    }
}
