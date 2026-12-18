// #105 N6.3: the plugin's shader route end to end on the Mac: the Surface's RenderBox library, every recorded recipe
// made into a function with its constants (newFunctionWithName:constantValues:), and a render pipeline per fragment
// recipe with a recorded vertex function, built by ANV over the noop xe shim. Prints one JSON line: the route the
// plugin took, how many functions hold a container or SPIR-V, how many pipelines were built. The cache folders the
// run wrote are compared by the caller (tools/tests/test_metal_shader_route.py: kit 029 against this tree, spirv).
//
// Build: xcrun clang -target x86_64-apple-macos14.4 -fobjc-arc -O1 -Wall -Wextra tests/RouteRunTests.m -o RouteRunTests \
//          -framework Foundation -framework Metal
// Run:   env MESA_SHADER_CACHE_DISABLE=true INTEL_STUB_GPU_PLATFORM=lnl DYLD_INSERT_LIBRARIES=<shim> NVMTL_NO_POOL_REUSE=1 \
//          NVMTL_AIRCACHE=<dir>/aircache NVMTL_LOG_PATH=<dir>/nvmtl.log [NVMTL_SHADER_COMPILER=nir-fallback] \
//          ./RouteRunTests <bundle>/Contents/MacOS/BigSurfMTLDriver <RenderBox default.metallib> <recipes dir>
#import <Foundation/Foundation.h>
#import <Metal/Metal.h>
#include <dirent.h>
#include <dlfcn.h>
#include <unistd.h>
#include <objc/runtime.h>
#include "../plugin/nvmtl_recipe.h"
#include "../../SurfinAir/frontend/bsn.h"

static int blob_kind(id fn)
{
    Ivar iv = class_getInstanceVariable(object_getClass(fn), "_spirv");
    NSData *d = iv ? object_getIvar(fn, iv) : nil;
    uint32_t w = 0; if (d.length >= 4) memcpy(&w, d.bytes, 4);
    return w == 0x07230203u ? 1 : w == 0x434E5342u ? 2 : 0;
}
static int sidecar_has(id fn, uint32_t flag)   // #405 BSN_SC_HEAP_SET (0x80), BSN_SC_TABLE_PUSH (0x100), BSN_SC_SAMPLER_HEAP (0x200)
{
    Ivar iv = class_getInstanceVariable(object_getClass(fn), "_spirv");
    NSData *d = iv ? object_getIvar(fn, iv) : nil; const bsn_sidecar *sc = NULL;
    return d && bsn_container_view(d.bytes, d.length, NULL, NULL, NULL, NULL, &sc) == BSN_OK && (sc->flags & flag);
}
static int set_free(id fn)   // #667: a container that reads nothing from its set 0 / set 1 (no slot, storage texture or texel buffer)
{
    Ivar iv = class_getInstanceVariable(object_getClass(fn), "_spirv");
    NSData *d = iv ? object_getIvar(fn, iv) : nil; const bsn_sidecar *sc = NULL;
    if (!d || bsn_container_view(d.bytes, d.length, NULL, NULL, NULL, NULL, &sc) != BSN_OK) return 0;
    uint64_t any = 0; for (int k = 0; k < 4; k++) any |= sc->slot_mask[k] | sc->texel_mask[k];
    return !any && !sc->stex_hi;
}
static id<MTLFunction> make(id<MTLLibrary> lib, const nvmtl_recipe *r, NSError **e)
{
    MTLFunctionConstantValues *cv = [MTLFunctionConstantValues new];
    for (uint32_t i = 0; i < r->n_constants; i++)
        [cv setConstantValue:r->constants[i].bytes type:(MTLDataType)r->constants[i].type atIndex:r->constants[i].index];
    return [lib newFunctionWithName:@(r->entry) constantValues:cv error:e];
}

int main(int argc, char **argv)
{
    @autoreleasepool {
        if (argc != 4) { fprintf(stderr, "usage: RouteRunTests <BigSurfMTLDriver> <metallib> <recipes dir>\n"); return 2; }
        if (!dlopen(argv[1], RTLD_NOW)) { fprintf(stderr, "dlopen: %s\n", dlerror()); return 3; }
        id<MTLDevice> dev = class_createInstance(NSClassFromString(@"BigSurfMTLDevice"), 0);
        (void)[dev newCommandQueue];   // Vulkan up before any library, as -initWithAcceleratorPort: brings it up
        NSError *e = nil;
        id<MTLLibrary> lib = [dev newLibraryWithURL:[NSURL fileURLWithPath:@(argv[2])] error:&e];
        if (!lib) { fprintf(stderr, "library: %s\n", e.description.UTF8String); return 4; }
        DIR *d = opendir(argv[3]); if (!d) return 5;
        struct dirent *de; NSMutableArray *names = [NSMutableArray new];
        while ((de = readdir(d))) if (de->d_name[0] != '.') [names addObject:@(de->d_name)];
        [names sortUsingSelector:@selector(compare:)];
        unsigned fns = 0, nofn = 0, containers = 0, heap = 0, push = 0, sheap = 0, sfree = 0, sfreep = 0, spirv = 0, pipes = 0, nopipe = 0, pairs = 0;
        id<MTLFunction> vert = nil; NSMutableArray *frags = [NSMutableArray new];
        for (NSString *n in names) {
            nvmtl_recipe r; struct stat st;
            if (nvmtl_recipe_load(dirfd(d), n.fileSystemRepresentation, &r, &st)) continue;
            id<MTLFunction> f = make(lib, &r, &e);
            if (!f) { nofn++; fprintf(stderr, "function %s: %s\n", r.entry, e.localizedDescription.UTF8String); continue; }
            fns++; const int k = blob_kind(f); containers += k == 2; spirv += k == 1; heap += k == 2 && sidecar_has(f, BSN_SC_HEAP_SET);
            push += k == 2 && sidecar_has(f, BSN_SC_TABLE_PUSH);
            sheap += k == 2 && sidecar_has(f, BSN_SC_SAMPLER_HEAP);
            sfree += k == 2 && set_free(f);
            if (!strcmp(r.stage, "vertex") && !strcmp(r.entry, "primitive_image_vertex") && !vert) vert = f;
            if (!strcmp(r.stage, "fragment")) [frags addObject:f];
        }
        closedir(d);
        for (id<MTLFunction> f in frags) {
            if (!vert) break;
            MTLRenderPipelineDescriptor *pd = [MTLRenderPipelineDescriptor new];
            pd.vertexFunction = vert; pd.fragmentFunction = f;
            pd.colorAttachments[0].pixelFormat = MTLPixelFormatBGRA8Unorm;
            pairs++; sfreep += set_free(vert) && set_free(f);
            id<MTLRenderPipelineState> ps = [dev newRenderPipelineStateWithDescriptor:pd error:&e];
            if (ps) pipes++; else { nopipe++; fprintf(stderr, "pipeline %s: %s\n", f.name.UTF8String, e.localizedDescription.UTF8String); }
        }
        printf("{\"functions\": %u, \"function_errors\": %u, \"containers\": %u, \"heap_containers\": %u, \"push_containers\": %u, \"sampler_heap_containers\": %u, \"set_free_containers\": %u, \"set_free_pairs\": %u, \"spirv\": %u, \"pairs\": %u, \"pipelines\": %u, \"pipeline_errors\": %u}\n",
               fns, nofn, containers, heap, push, sheap, sfree, sfreep, spirv, pairs, pipes, nopipe);
        fflush(stdout);
        _exit(0);   // the device instance was never initialised: Metal's dealloc of it would crash at exit
    }
}
