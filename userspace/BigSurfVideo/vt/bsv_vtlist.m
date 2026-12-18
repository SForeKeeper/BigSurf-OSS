// bsv-vtlist (#112, #466, #772): VideoToolbox's decoder and encoder lists as this process sees them, one line each.
// The Metal device is created first so that the BigSurf Metal plugin (and through it the decoders it registers,
// e.g. the stub under NVMTL_VTSTUB=1) is loaded before the lists are copied. The last line is Safari's gate for
// VP9 and AV1 (#435): WebKit's GPU process, which cannot map the plugin (its sandbox allows file-map-executable only
// on the system volume), asks VTRegisterSupplementalVideoDecoderIfAvailable(vp09) and then VTIsHardwareDecodeSupported
// for vp09 and av01 once (WebCore VP9UtilitiesCocoa.mm registerSupplementalVP9Decoder, AV1UtilitiesCocoa.mm
// av1HardwareDecoderAvailableInProcess) and offers neither codec when the answer is no. With --no-metal this process
// asks the same as the GPU process does: what the system offers without our decoder. VideoToolbox creates a Metal
// device inside this process by itself (VTCopyVideoDecoderList), which loads the plugin and, with bigsurf-metal-vtdec
// or bigsurf-metal-vtenc set, registers our codecs here after all (the aliases named org.bigsurf, av01 read yes);
// --no-metal therefore sets NVMTL_VTDEC=0, NVMTL_VTENC=0 and NVMTL_VTSTUB=0, which the plugin reads before its
// boot-args (nvmtl_vtdec_decide, nvmtl_vtenc_decide, nvmtl_vtstub_decide).
// The last line counts the org.bigsurf entries VideoToolbox lists after the question, so a reading shows whether our
// decoder was in the process when it answered.
//
//   bsv-vtlist [--no-metal] [--encoder-diagnostic LIBRARY]
//              [--encoder LIBRARY [--encoder-backend sw|va] [--va-lib PATH] [--drm-device PATH]]
// Without --encoder or --encoder-diagnostic, libbsvenc_vt.dylib is never opened or registered, keeping default
// listings unchanged for decoder suites.
#import <Foundation/Foundation.h>
#import <Metal/Metal.h>
#include <VideoToolbox/VideoToolbox.h>
#include "bsv_enc_vt.h"
#include <dlfcn.h>
#include <stdarg.h>
#include <stdio.h>
#include <string.h>

// Exported by VideoToolbox (listed in its .tbd) but not declared in the SDK headers.
extern OSStatus VTCopyVideoDecoderList(CFDictionaryRef options, CFArrayRef *listOut);

static void enc_log(const char *fmt, ...) __attribute__((format(printf, 1, 2)));
static void enc_log(const char *fmt, ...)
{
    va_list a;
    va_start(a, fmt);
    vfprintf(stderr, fmt, a);
    fputc('\n', stderr);
    va_end(a);
}

static void print_list(const char *what, CFArrayRef list)
{
    NSArray *a = (__bridge NSArray *)list;
    printf("%s: %lu\n", what, (unsigned long)a.count);
    for (NSDictionary *d in a) {
        NSMutableArray *kv = [NSMutableArray array];
        for (NSString *k in [d.allKeys sortedArrayUsingSelector:@selector(compare:)]) {
            id v = d[k];
            if ([k isEqualToString:@"CodecType"] && [v respondsToSelector:@selector(unsignedIntValue)]) {
                const unsigned c = [v unsignedIntValue];
                char cc[5] = { (char)(c >> 24), (char)(c >> 16), (char)(c >> 8), (char)c, 0 };
                for (int i = 0; i < 4; i++) if (cc[i] < 32 || cc[i] > 126) cc[i] = '?';
                v = [NSString stringWithUTF8String:cc];
            }
            [kv addObject:[NSString stringWithFormat:@"%@=%@", k, [[v description] stringByReplacingOccurrencesOfString:@"\n" withString:@" "]]];
        }
        printf("  %s\n", [kv componentsJoinedByString:@"  "].UTF8String);
    }
}

int main(int argc, char **argv)
{
    @autoreleasepool {
        BOOL metal = YES;
        const char *diagnostic = NULL;
        const char *encoder_lib = NULL;
        const char *encoder_backend = "sw";
        const char *va_lib = NULL;
        const char *drm_device = NULL;
        for (int i = 1; i < argc; ++i) {
            if (!strcmp(argv[i], "--no-metal")) metal = NO;
            else if (!strcmp(argv[i], "--encoder-diagnostic") && i + 1 < argc && !diagnostic) diagnostic = argv[++i];
            else if (!strcmp(argv[i], "--encoder") && i + 1 < argc && !encoder_lib) encoder_lib = argv[++i];
            else if (!strcmp(argv[i], "--encoder-backend") && i + 1 < argc) encoder_backend = argv[++i];
            else if (!strcmp(argv[i], "--va-lib") && i + 1 < argc) va_lib = argv[++i];
            else if (!strcmp(argv[i], "--drm-device") && i + 1 < argc) drm_device = argv[++i];
            else {
                fprintf(stderr, "usage: bsv-vtlist [--no-metal] [--encoder-diagnostic LIBRARY] "
                                "[--encoder LIBRARY [--encoder-backend sw|va] [--va-lib PATH] [--drm-device PATH]]\n");
                return 2;
            }
        }
        if (diagnostic && encoder_lib) {
            fprintf(stderr, "bsv-vtlist: specify at most one of --encoder-diagnostic or --encoder\n");
            return 2;
        }
        if (!metal) { setenv("NVMTL_VTDEC", "0", 1); setenv("NVMTL_VTENC", "0", 1); setenv("NVMTL_VTSTUB", "0", 1); }
        if (diagnostic) {
            void *library = dlopen(diagnostic, RTLD_NOW | RTLD_LOCAL);
            if (!library) { fprintf(stderr, "encoder diagnostic: %s\n", dlerror()); return 1; }
            const bsv_encvt_api *(*get)(void) = (const bsv_encvt_api *(*)(void))dlsym(library, "BSVEncVT_API");
            const bsv_encvt_api *api = get ? get() : NULL;
            if (!api || api->version != BSV_ENCVT_API_VERSION || !api->register_diagnostic) {
                fprintf(stderr, "encoder diagnostic: incompatible API\n"); return 1;
            }
            OSStatus status = api->register_diagnostic();
            if (status) { fprintf(stderr, "encoder diagnostic registration -> %d\n", status); return 1; }
            printf("encoder diagnostic: backend=none hardware=false library-capable=%s\n",
                   api->backend_available ? "true" : "false");
            // Registration retains code pointers for the process's lifetime.
        }
        if (encoder_lib) {
            int mode = !strcmp(encoder_backend, "va") ? BSV_ENCVT_VA
                     : !strcmp(encoder_backend, "sw") ? BSV_ENCVT_SW : -1;
            if (mode < 0) { fprintf(stderr, "encoder: unknown --encoder-backend %s (expected sw or va)\n", encoder_backend); return 2; }
            void *library = dlopen(encoder_lib, RTLD_NOW | RTLD_LOCAL);
            if (!library) { fprintf(stderr, "encoder: %s\n", dlerror()); return 1; }
            const bsv_encvt_api *(*get)(void) = (const bsv_encvt_api *(*)(void))dlsym(library, "BSVEncVT_API");
            const bsv_encvt_api *api = get ? get() : NULL;
            if (!api || api->version != BSV_ENCVT_API_VERSION || !api->reg) {
                fprintf(stderr, "encoder: incompatible API\n"); return 1;
            }
            int n = api->reg(mode, va_lib, drm_device, enc_log);
            if (n != BSV_ENCVT_CODECS) { fprintf(stderr, "encoder registration -> %d of %d\n", n, BSV_ENCVT_CODECS); return 1; }
            printf("encoder: backend=%s hardware=%s registered=%d\n",
                   encoder_backend, mode == BSV_ENCVT_VA ? "true" : "false", n);
        }
        if (metal) {
            id<MTLDevice> dev = MTLCreateSystemDefaultDevice();
            printf("metal device: %s\n", dev ? dev.name.UTF8String : "none");
        }
        CFArrayRef dec = NULL, enc = NULL;
        const OSStatus ds = VTCopyVideoDecoderList(NULL, &dec);
        if (ds || !dec) { fprintf(stderr, "VTCopyVideoDecoderList -> %d\n", (int)ds); return 1; }
        print_list("decoders", dec);
        CFRelease(dec);
        const OSStatus es = VTCopyVideoEncoderList(NULL, &enc);
        if (es || !enc) { fprintf(stderr, "VTCopyVideoEncoderList -> %d\n", (int)es); return 1; }
        print_list("encoders", enc);
        CFRelease(enc);
        VTRegisterSupplementalVideoDecoderIfAvailable(kCMVideoCodecType_VP9);
        const CMVideoCodecType hw[] = { kCMVideoCodecType_H264, kCMVideoCodecType_HEVC, kCMVideoCodecType_AV1, kCMVideoCodecType_VP9 };
        printf("hardware decode (after the supplemental vp09 registration):");
        for (size_t i = 0; i < sizeof hw / sizeof hw[0]; i++) {
            const unsigned c = hw[i];
            printf(" %c%c%c%c %s", (char)(c >> 24), (char)(c >> 16), (char)(c >> 8), (char)c, VTIsHardwareDecodeSupported(hw[i]) ? "yes" : "no");
        }
        printf("\n");
        CFArrayRef after = NULL;
        if (VTCopyVideoDecoderList(NULL, &after) || !after) { fprintf(stderr, "VTCopyVideoDecoderList -> failed\n"); return 1; }
        unsigned ours = 0;
        for (NSDictionary *d in (__bridge NSArray *)after) {
            id v = d[@"DecoderID"];
            if ([v isKindOfClass:[NSString class]] && [(NSString *)v containsString:@"org.bigsurf."]) ours++;
        }
        CFRelease(after);
        printf("org.bigsurf decoder ids after the question: %u\n", ours);
        return 0;
    }
}
