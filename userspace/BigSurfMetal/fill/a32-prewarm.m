// Build with xcrun clang -target x86_64-apple-macos14.4 -O2 -fobjc-arc a32-prewarm.m -framework Foundation -framework Metal -o pso
// Standalone exact-record check for clients with a working Vulkan device. WindowServer warms its own
// registered device on the plugin utility queue. Both standalone commands create PSOs only.
#include <dlfcn.h>
#include <unistd.h>
#include "../plugin/nvmtl_a32_record.h"

static void finish(int code, NSString *message) {
    fprintf(code ? stderr : stdout, "%s\n", message.UTF8String);
    fflush(NULL);
    // The standalone probe created this private IOAccel object directly. Its Apple base destructor
    // expects Metal-family registration, which only the system-discovered device has.
    _exit(code);
}

int main(int argc, char **argv) {
    @autoreleasepool {
        if (argc != 4 || (strcmp(argv[1],"check") && strcmp(argv[1],"fill")))
            finish(2,@"usage: pso fill|check DRIVER SHA256.json");
        NSString *file = @(argv[3]);
        NSData *bytes = [NSData dataWithContentsOfFile:file options:NSDataReadingMappedIfSafe error:NULL];
        if (!bytes.length || bytes.length > NVMTL_RECIPE_FILE_MAX ||
            ![nvmtl_a32_sha(bytes) isEqual:file.lastPathComponent.stringByDeletingPathExtension])
            finish(2,@"record name or digest differs");
        NSDictionary *r = [NSJSONSerialization JSONObjectWithData:bytes options:0 error:NULL];
        if (![r isKindOfClass:NSDictionary.class] || ![r[@"version"] isEqual:@1] ||
            ![r[@"vertex_input"] isKindOfClass:NSDictionary.class] || ![r[@"fragment_input"] isKindOfClass:NSDictionary.class])
            finish(2,@"invalid A32 pipeline record");
        MTLRenderPipelineDescriptor *p = nvmtl_a32_descriptor(r);
        if (!p) finish(2,@"invalid Metal pipeline state");
        if (!strcmp(argv[1],"fill")) setenv("NVMTL_A32_PREWARM","1",1);
        else unsetenv("NVMTL_A32_PREWARM");
        void *plugin = dlopen(argv[2],RTLD_NOW|RTLD_LOCAL);
        nvmtl_a32_origin_fn origin = plugin ? (nvmtl_a32_origin_fn)dlsym(plugin,"nvmtl_library_origin") : NULL;
        Class cls = NSClassFromString(@"BigSurfMTLDevice");
        if (!origin || !cls) finish(2,@"BigSurf Metal device unavailable");
        id<MTLDevice> dev = class_createInstance(cls,0);
        (void)[dev newCommandQueue];
        NSMutableDictionary *libraries = [NSMutableDictionary new];
        p.vertexFunction = nvmtl_a32_function(dev,origin,libraries,r[@"vertex_input"],r[@"vertex_sha256"],r[@"vertex"]);
        p.fragmentFunction = nvmtl_a32_function(dev,origin,libraries,r[@"fragment_input"],r[@"fragment_sha256"],r[@"fragment"]);
        if (!p.vertexFunction || !p.fragmentFunction) finish(3,@"library or function container identity differs");
        NSError *error = nil;
        id ps = [dev newRenderPipelineStateWithDescriptor:p error:&error];
        Ivar pair = ps ? class_getInstanceVariable(object_getClass(ps),"_boundRender") : NULL;
        if (!pair || !*(void **)((char *)(__bridge void *)ps + ivar_getOffset(pair)))
            finish(4,error.localizedDescription ?: @"A32 executable unavailable");
        finish(0,[NSString stringWithFormat:@"%s %@ A64+A32 ready",argv[1],file.lastPathComponent]);
    }
}
