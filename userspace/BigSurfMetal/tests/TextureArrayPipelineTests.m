// #938 GPU D4a HUD1: render pipelines whose fragment function samples a texture (or sampler) array argument are
// created on the NIR route from containers and draw. Apple's Metal HUD indexes array<texture2d, 3> [[texture(0)]] with
// a per-vertex value; the translator refused it (unsupported pointer) and the HUD drew nothing under nir.
// The plugin is loaded as PixelRouteTests loads it (noop xe shim, an uninitialised BigSurfMTLDevice). The vertex
// function takes the HUD's vertex layout (float2 position, float2 uv, uint colour, uint index; stride 24, buffer 0).
// Each fragment gets one draw with textures 0..4 and samplers 0..1 bound; the noop shim executes nothing.
//
// Build: xcrun clang -target x86_64-apple-macos14.4 -fobjc-arc -O1 -Wall -Wextra tests/TextureArrayPipelineTests.m \
//          -o TextureArrayPipelineTests -framework Foundation -framework Metal
//        <metal toolchain>/metal -std=metal3.0 -mmacosx-version-min=14.4 tests/TextureArrayPipeline.metal -o ta.metallib
// Run:   env MESA_SHADER_CACHE_DISABLE=true INTEL_STUB_GPU_PLATFORM=lnl DYLD_FALLBACK_LIBRARY_PATH=<userland>/stage/lib \
//          DYLD_INSERT_LIBRARIES=<userland>/stage/lib/libintel_noop_drm_shim.dylib NVMTL_NO_POOL_REUSE=1 \
//          NVMTL_LOG_PATH=<dir>/nvmtl.log NVMTL_SHADER_COMPILER=nir \
//          ./TextureArrayPipelineTests <bundle>/Contents/MacOS/BigSurfMTLDriver ta.metallib ta_vertex \
//          ta_varying ta_uniform ta_constant ta_samplers
// A private build of the HUD's own source takes libMTLHud_vertexShader libMTLHud_fragmentShader.
// Exit 0 when every pipeline is created from containers and its draw completes; 1 otherwise.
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
static id<MTLTexture> texture(id<MTLDevice> dev, MTLTextureUsage usage, NSUInteger size)
{
    MTLTextureDescriptor *d = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatBGRA8Unorm width:size height:size mipmapped:NO];
    d.usage = usage; d.storageMode = MTLStorageModePrivate;
    return [dev newTextureWithDescriptor:d];
}

int main(int argc, char **argv)
{
    if (argc < 5) { fprintf(stderr, "usage: TextureArrayPipelineTests <BigSurfMTLDriver> <metallib> <vertex> <fragment>...\n"); return 2; }
    int failures = 0;
    @autoreleasepool {
        void *bundle = dlopen(argv[1], RTLD_NOW);
        if (!bundle) { fprintf(stderr, "dlopen: %s\n", dlerror()); return 3; }
        id<MTLDevice> dev = class_createInstance(NSClassFromString(@"BigSurfMTLDevice"), 0);   // never initialised
        void **mainDevice = dlsym(bundle, "gNVMTLMainDevice");
        if (!mainDevice) { fprintf(stderr, "no gNVMTLMainDevice\n"); return 3; }
        *mainDevice = (__bridge void *)dev;
        id<MTLCommandQueue> queue = [dev newCommandQueue];
        if (!queue) { fprintf(stderr, "no queue (Vulkan backend down?)\n"); return 3; }
        NSError *e = nil;
        id<MTLLibrary> lib = [dev newLibraryWithURL:[NSURL fileURLWithPath:@(argv[2])] error:&e];
        if (!lib) { fprintf(stderr, "library: %s\n", e.description.UTF8String); return 4; }
        id<MTLFunction> vert = [lib newFunctionWithName:@(argv[3])];
        if (!vert) { fprintf(stderr, "no vertex function %s\n", argv[3]); return 4; }
        MTLVertexDescriptor *vd = [MTLVertexDescriptor vertexDescriptor];
        const MTLVertexFormat formats[4] = { MTLVertexFormatFloat2, MTLVertexFormatFloat2, MTLVertexFormatUInt, MTLVertexFormatUInt };
        const NSUInteger offsets[4] = { 0, 8, 16, 20 };
        for (int i = 0; i < 4; i++) { vd.attributes[i].format = formats[i]; vd.attributes[i].offset = offsets[i]; vd.attributes[i].bufferIndex = 0; }
        vd.layouts[0].stride = 24;
        id<MTLTexture> target = texture(dev, MTLTextureUsageRenderTarget, 64);
        id<MTLTexture> images[5];
        for (int i = 0; i < 5; i++) images[i] = texture(dev, MTLTextureUsageShaderRead, 4);
        MTLSamplerDescriptor *sd = [MTLSamplerDescriptor new];
        id<MTLSamplerState> nearest = [dev newSamplerStateWithDescriptor:sd];
        sd.minFilter = sd.magFilter = MTLSamplerMinMagFilterLinear;
        id<MTLSamplerState> linear = [dev newSamplerStateWithDescriptor:sd];
        id<MTLBuffer> vertices = [dev newBufferWithLength:3 * 24 options:MTLResourceStorageModeShared];
        id<MTLBuffer> zeros = [dev newBufferWithLength:4096 options:MTLResourceStorageModeShared];
        for (int f = 4; f < argc; f++) {
            id<MTLFunction> frag = [lib newFunctionWithName:@(argv[f])];
            const char *kf = kind(frag), *kv = kind(vert);
            MTLRenderPipelineDescriptor *pd = [MTLRenderPipelineDescriptor new];
            pd.vertexFunction = vert; pd.fragmentFunction = frag; pd.vertexDescriptor = vd;
            pd.colorAttachments[0].pixelFormat = MTLPixelFormatBGRA8Unorm;
            e = nil;
            id<MTLRenderPipelineState> ps = frag ? [dev newRenderPipelineStateWithDescriptor:pd error:&e] : nil;
            MTLCommandBufferStatus status = MTLCommandBufferStatusNotEnqueued;
            if (ps) {
                id<MTLCommandBuffer> cb = [queue commandBuffer];
                MTLRenderPassDescriptor *rp = [MTLRenderPassDescriptor new];
                rp.colorAttachments[0].texture = target; rp.colorAttachments[0].loadAction = MTLLoadActionClear;
                rp.colorAttachments[0].storeAction = MTLStoreActionStore;
                id<MTLRenderCommandEncoder> enc = [cb renderCommandEncoderWithDescriptor:rp];
                [enc setRenderPipelineState:ps];
                [enc setVertexBuffer:vertices offset:0 atIndex:0];
                for (NSUInteger b = 1; b < 3; b++) [enc setVertexBuffer:zeros offset:0 atIndex:b];
                for (NSUInteger b = 0; b < 3; b++) [enc setFragmentBuffer:zeros offset:0 atIndex:b];
                [enc setFragmentTextures:images withRange:NSMakeRange(0, 5)];
                [enc setFragmentSamplerState:nearest atIndex:0]; [enc setFragmentSamplerState:linear atIndex:1];
                [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
                [enc endEncoding]; [cb commit]; [cb waitUntilCompleted];
                status = cb.status;
            }
            const int ok = ps && !strcmp(kf, "container") && !strcmp(kv, "container") && status == MTLCommandBufferStatusCompleted;
            printf("{\"fragment\": \"%s\", \"vertex_module\": \"%s\", \"fragment_module\": \"%s\", \"pipeline\": %s, \"draw_status\": %ld}\n",
                   argv[f], kv, kf, ps ? "true" : "false", (long)status);
            if (!ok) { failures++; if (e) fprintf(stderr, "  %s\n", e.description.UTF8String); }
        }
        fflush(stdout);
        _exit(failures ? 1 : 0);   // inside the pool: the uninitialised device must not reach its dealloc
    }
}
