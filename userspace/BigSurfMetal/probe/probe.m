// Headless Metal probe: explicit diagnostic and normal discovery routes.
#import <Foundation/Foundation.h>
#import <Metal/Metal.h>
#import <IOKit/IOKitLib.h>
#import <objc/message.h>
#import <objc/runtime.h>
#include <dlfcn.h>
#include <stdint.h>
#include <string.h>
#include <unistd.h>
#include <mach-o/dyld.h>
#include <mach-o/loader.h>
extern int sandbox_check(pid_t, const char *, int, ...);
#include "../../BigSurfXe/vk/bsxe_vk_oracle.h"
#include "../../BigSurfXe/vk/bsxe_sha256.h"
#include "cache_env.h"

static int reader_evidence(void) {
    const char *path="/System/Library/PrivateFrameworks/GPUCompiler.framework/Versions/32023/Libraries/libLLVM.dylib";
    void *h=dlopen(path,RTLD_NOW|RTLD_LOCAL); if(!h) { fprintf(stderr,"reader: %s\n",dlerror()); return 17; }
    const char *names[]={"LLVMContextCreate","LLVMContextDispose","LLVMContextSetDiagnosticHandler","LLVMCreateMemoryBufferWithMemoryRangeCopy","LLVMDisposeMemoryBuffer","LLVMParseBitcodeInContext2","LLVMPrintModuleToString","LLVMDisposeModule","LLVMDisposeMessage","LLVMGetDiagInfoDescription"};
    for(size_t i=0;i<sizeof names/sizeof names[0];i++) if(!dlsym(h,names[i])) { fprintf(stderr,"reader missing: %s\n",names[i]); return 17; }
    Dl_info info; if(!dladdr(dlsym(h,names[0]),&info) || !info.dli_fname) return 17;
    NSMutableString *uuid=[NSMutableString string];
    for(uint32_t i=0;i<_dyld_image_count();i++) if(_dyld_get_image_header(i)==info.dli_fbase) {
        const struct mach_header_64 *m=(const void *)info.dli_fbase; const uint8_t *p=(const void *)(m+1);
        for(uint32_t j=0;j<m->ncmds;j++) { const struct load_command *c=(const void *)p;
            if(c->cmd==LC_UUID) { const struct uuid_command *u=(const void *)p; for(unsigned k=0;k<16;k++) [uuid appendFormat:@"%02x",u->uuid[k]]; } p+=c->cmdsize; }
    }
    NSString *image=[NSString stringWithUTF8String:info.dli_fname];
    return image && uuid.length == 32 && bsmtl_emit_json(stderr,@{ @"reader":image, @"uuid":uuid, @"symbols":@10 }) ? 0 : 17;
}
static int fail(const char *stage, NSString *reason) {
    fprintf(stderr, "probe: %s: %s\n", stage, reason.UTF8String ?: "unknown"); return 3;
}
static BOOL discovery_evidence(FILE *stream, uint64_t ident, uint64_t defaultID, BOOL found, BOOL enabled) {
    return bsmtl_emit_json(stream, @{ @"discovery": @YES, @"registry_id": @(ident),
        @"default_registry_id": @(defaultID), @"enumerated": found ? @YES : @NO,
        @"nvmtl_enable_present": enabled ? @YES : @NO });
}
static id<MTLDevice> device(const char *route, NSString *plugin, int *failure) {
    if (!strcmp(route, "direct")) {
        if (!dlopen(plugin.fileSystemRepresentation, RTLD_NOW | RTLD_LOCAL)) { fprintf(stderr, "probe: dlopen: %s\n", dlerror()); *failure=10; return nil; }
        io_service_t svc = IOServiceGetMatchingService(kIOMainPortDefault, IOServiceMatching("BigSurfAccel"));
        if (!svc) { fprintf(stderr, "probe: service absent\n"); *failure=11; return nil; }
        Class cls = NSClassFromString(@"BigSurfMTLDevice");
        id result = cls ? ((id (*)(id, SEL, mach_port_t))objc_msgSend)([cls alloc], NSSelectorFromString(@"initWithAcceleratorPort:"), svc) : nil;
        IOObjectRelease(svc);
        if (!cls) { fprintf(stderr, "probe: class absent\n"); *failure=12; } else if (!result) { fprintf(stderr, "probe: device init failed\n"); *failure=13; }
        return result;
    }
    if (!strcmp(route, "discovery")) {
        io_service_t svc = IOServiceGetMatchingService(kIOMainPortDefault, IOServiceMatching("BigSurfAccel"));
        if (!svc) { fprintf(stderr, "probe: service absent\n"); *failure=11; return nil; }
        uint64_t ident = 0; kern_return_t kr = IORegistryEntryGetRegistryEntryID(svc, &ident); IOObjectRelease(svc);
        if (kr != KERN_SUCCESS) { *failure=15; return nil; }
        id<MTLDevice> defaultDevice = MTLCreateSystemDefaultDevice();
        NSArray<id<MTLDevice>> *devices = MTLCopyAllDevices();
        id<MTLDevice> found = nil;
        for (id<MTLDevice> item in devices) if (item.registryID == ident) found = item;
        if (!discovery_evidence(stderr, ident, defaultDevice ? defaultDevice.registryID : 0,
                                found != nil, getenv("NVMTL_ENABLE") != NULL)) { *failure=16; return nil; }
        if (found) {
            Method method = class_getInstanceMethod([found class], NSSelectorFromString(@"initWithAcceleratorPort:"));
            Dl_info image = {0};
            if (!method || !dladdr((const void *)method_getImplementation(method), &image) || !image.dli_fname ||
                !bsmtl_emit_json(stderr, @{ @"plugin_image": @(image.dli_fname) })) { *failure=16; return nil; }
            return found;
        }
        fprintf(stderr, "probe: discovery absent\n"); *failure=14; return nil;
    }
    *failure=2; return nil;
}
static int exercise(id<MTLDevice> dev, NSString *library) {
    NSError *error = nil;
    id<MTLLibrary> lib = [dev newLibraryWithURL:[NSURL fileURLWithPath:library] error:&error];
    if (!lib) return fail("library", error.localizedDescription);
    id<MTLFunction> fill = [lib newFunctionWithName:@"bs_fill"];
    id<MTLComputePipelineState> cp = fill ? [dev newComputePipelineStateWithFunction:fill error:&error] : nil;
    if (!cp) return fail("compute pipeline", error.localizedDescription);
    id<MTLBuffer> b = [dev newBufferWithLength:BSXE_COH_N * sizeof(uint32_t) options:MTLResourceStorageModeShared];
    id<MTLCommandQueue> queue = [dev newCommandQueue]; if (!b || !queue || !b.contents) return fail("compute resources", nil);
    memset(b.contents, 0, b.length);
    id<MTLCommandBuffer> cmd = [queue commandBuffer]; id<MTLComputeCommandEncoder> ce = [cmd computeCommandEncoder];
    [ce setComputePipelineState:cp]; [ce setBuffer:b offset:0 atIndex:0];
    [ce dispatchThreads:MTLSizeMake(BSXE_COH_N,1,1) threadsPerThreadgroup:MTLSizeMake(64,1,1)];
    [ce endEncoding]; [cmd commit]; [cmd waitUntilCompleted]; if (cmd.status != MTLCommandBufferStatusCompleted) return fail("compute completion", cmd.error.localizedDescription);
    const uint32_t *values = b.contents; for (uint32_t i = 0; i < BSXE_COH_N; i++) if (values[i] != bsxe_coh_expect(i)) { fprintf(stderr,"compute mismatch %u got %u want %u\n", i, values[i], bsxe_coh_expect(i)); return 4; }
    id<MTLFunction> vs = [lib newFunctionWithName:@"bs_vertex"], fs = [lib newFunctionWithName:@"bs_fragment"];
    MTLRenderPipelineDescriptor *pd = [MTLRenderPipelineDescriptor new]; pd.vertexFunction = vs; pd.fragmentFunction = fs; pd.colorAttachments[0].pixelFormat = MTLPixelFormatRGBA8Unorm;
    id<MTLRenderPipelineState> rp = vs && fs ? [dev newRenderPipelineStateWithDescriptor:pd error:&error] : nil; if (!rp) return fail("render pipeline", error.localizedDescription);
    MTLTextureDescriptor *td = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatRGBA8Unorm width:BSXE_RT_W height:BSXE_RT_H mipmapped:NO]; td.usage = MTLTextureUsageRenderTarget; td.storageMode = MTLStorageModePrivate;
    id<MTLTexture> texture = [dev newTextureWithDescriptor:td]; id<MTLBuffer> readback = [dev newBufferWithLength:BSXE_RT_W*BSXE_RT_H*4 options:MTLResourceStorageModeShared];
    float vertices[BSXE_SCENE_VERTICES*BSXE_VERTEX_FLOATS]; bsxe_scene_vertices(vertices); id<MTLBuffer> vb = [dev newBufferWithBytes:vertices length:sizeof vertices options:MTLResourceStorageModeShared];
    if (!texture || !readback || !vb) return fail("render resources", nil);
    MTLRenderPassDescriptor *pass = [MTLRenderPassDescriptor renderPassDescriptor]; pass.colorAttachments[0].texture=texture; pass.colorAttachments[0].loadAction=MTLLoadActionClear; pass.colorAttachments[0].storeAction=MTLStoreActionStore; pass.colorAttachments[0].clearColor=MTLClearColorMake(0,0,0,1);
    cmd=[queue commandBuffer]; id<MTLRenderCommandEncoder> re=[cmd renderCommandEncoderWithDescriptor:pass]; [re setRenderPipelineState:rp]; [re setVertexBuffer:vb offset:0 atIndex:0]; [re drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:BSXE_SCENE_VERTICES]; [re endEncoding];
    id<MTLBlitCommandEncoder> be=[cmd blitCommandEncoder]; [be copyFromTexture:texture sourceSlice:0 sourceLevel:0 sourceOrigin:MTLOriginMake(0,0,0) sourceSize:MTLSizeMake(BSXE_RT_W,BSXE_RT_H,1) toBuffer:readback destinationOffset:0 destinationBytesPerRow:BSXE_RT_W*4 destinationBytesPerImage:BSXE_RT_W*BSXE_RT_H*4]; [be endEncoding]; [cmd commit]; [cmd waitUntilCompleted]; if(cmd.status!=MTLCommandBufferStatusCompleted) return fail("render completion",cmd.error.localizedDescription);
    uint8_t expected[BSXE_RT_W*BSXE_RT_H*4]; char why[128]; if (bsxe_scene_check(why,sizeof why)) return fail("scene", @(why)); bsxe_render_analytic(expected);
    const uint8_t *actual=readback.contents; for(size_t i=0;i<sizeof expected;i++) if(actual[i]!=expected[i]) { fprintf(stderr,"render mismatch byte %zu got %u want %u\n",i,actual[i],expected[i]); return 4; }
    char compute_hash[65], render_hash[65]; bsxe_sha256_hex(values,BSXE_COH_N*4,compute_hash); bsxe_sha256_hex(actual,sizeof expected,render_hash);
    printf("{\"compute\":\"pass\",\"render\":\"pass\",\"compute_sha256\":\"%s\",\"render_sha256\":\"%s\"}\n",compute_hash,render_hash); return 0;
}
static int oracle(const char *fault) {
    uint32_t *values=calloc(BSXE_COH_N,sizeof *values); uint8_t *pixels=malloc(BSXE_RT_W*BSXE_RT_H*4);
    if(!values || !pixels) { free(values); free(pixels); return 3; }
    char why[128], words_hash[65], pixels_hash[65]; if(bsxe_scene_check(why,sizeof why)) { fprintf(stderr,"scene: %s\n",why); return 3; }
    for(uint32_t i=0;i<BSXE_COH_N;i++) values[i]=bsxe_coh_expect(i);
    bsxe_render_analytic(pixels); bsxe_sha256_hex(values,BSXE_COH_N*4,words_hash); bsxe_sha256_hex(pixels,BSXE_RT_W*BSXE_RT_H*4,pixels_hash);
    if(fault && !strcmp(fault,"compute")) values[17]^=1; if(fault && !strcmp(fault,"pixel")) pixels[23]^=1;
    for(uint32_t i=0;i<BSXE_COH_N;i++) if(values[i]!=bsxe_coh_expect(i)) { fprintf(stderr,"compute mismatch %u\n",i); free(values); free(pixels); return 4; }
    uint8_t *expected=malloc(BSXE_RT_W*BSXE_RT_H*4); if(!expected) return 3; bsxe_render_analytic(expected);
    for(size_t i=0;i<BSXE_RT_W*BSXE_RT_H*4;i++) if(pixels[i]!=expected[i]) { fprintf(stderr,"render mismatch byte %zu\n",i); free(expected); free(values); free(pixels); return 4; }
    printf("{\"scene\":\"pass\",\"compute_sha256\":\"%s\",\"render_sha256\":\"%s\"}\n",words_hash,pixels_hash);
    free(expected); free(values); free(pixels); return 0;
}
int main(int argc, const char **argv) { @autoreleasepool {
    if (argc==2 && !strcmp(argv[1],"discovery-json-control")) {
        return discovery_evidence(stdout, 123, 456, YES, NO) &&
               discovery_evidence(stdout, 123, 456, NO, YES) ? 0 : 16;
    }
    if(argc>=2 && !strcmp(argv[1],"oracle")) return oracle(argc==3 ? argv[2] : NULL);
    if (argc != 4) { fprintf(stderr,"usage: bsmtl-probe direct|discovery PLUGIN METALLIB\n"); return 2; }
    NSString *bundleID=NSBundle.mainBundle.bundleIdentifier ?: @"";
    int sandboxed=sandbox_check(getpid(),NULL,0)!=0;
    BOOL normal = !strcmp(argv[1], "discovery");
    BOOL expectsSandbox=[bundleID isEqualToString:normal ? @"org.bigsurf.MetalDiscoverySandbox" : @"org.bigsurf.MetalProbeSandbox"];
    BOOL expectsPlain=[bundleID isEqualToString:normal ? @"org.bigsurf.MetalDiscovery" : @"org.bigsurf.MetalProbe"];
    NSString *home=[NSString stringWithUTF8String:getenv("HOME") ?: ""];
    if(!home || !bsmtl_emit_json(stderr,@{ @"bundle":bundleID, @"sandboxed":sandboxed ? @YES : @NO, @"home":home })) return 16;
    if((!expectsSandbox && !expectsPlain) || sandboxed != expectsSandbox) return 16;
    NSString *cache=bsmtl_prepare_cache(); if(!cache) { fprintf(stderr,"cache setup failed\n"); return 8; }
    if (normal) unsetenv("NVMTL_ENABLE");
    bsmtl_cache_record(cache,"initial");
    int reader=reader_evidence(); if(reader) return reader;
    int failure=3; id<MTLDevice> dev=device(argv[1],@(argv[2]),&failure); if(!dev) return failure;
    int rc=exercise(dev,@(argv[3])); bsmtl_cache_record(cache,"completed"); return rc;
} }
