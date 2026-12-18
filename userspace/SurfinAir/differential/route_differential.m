// SPIR-V/NIR route differential over recorded shader recipes (#105 N6.1). Built and run by build_differential.py.
//
// SPIR-V route, as the plugin runs it: the AIR bitcode becomes text through the system GPUCompiler libLLVM C API
// (NVMTLLibraryLoad.m nvmtl_air_in_memory: parse, print; its simdgroup-matrix unroll applies only to modules naming
// air.simdgroup_matrix_8x8 and is reported when met), the translator dylib specializes and translates it
// (nvmtl_translate_set_caps(3), nvmtl_translate_fc), nvmtl_addr_post.h lowers buffer addresses (table UBO on, align
// guard on, a render module rebuilt SAFE when its report names a promise: nvmtl_address_shader), and the plugin's
// scanners (copied verbatim into plugin_scanners.inc) read the facts. Reflection comes from nvmtl_reflect_fc.
// NIR route: bsn_compile of the frontend library; the facts are its sidecar. Each fact is compared and recorded.
// An input with "samplers" (sampler index -> the plugin's pixel-coordinate state, #105 N4) is a pixel-sampler variant:
// the translator's nvmtl_translate_samplers on the SPIR-V side, bsn_options.pixel_samplers (nvmtl_bsn_pixel_sampler,
// the plugin's mapping) on the NIR side.
#import <Foundation/Foundation.h>
#include <dlfcn.h>
#include <stdarg.h>
#include <stdatomic.h>
#include "nvmtl_spirv_mask.h"
#include "bsn.h"
#include "nvmtl_shader_route.h"

void nvlog(const char *fmt, ...) {
    if (!getenv("DIFF_VERBOSE")) return;
    va_list ap; va_start(ap, fmt); vfprintf(stderr, fmt, ap); va_end(ap); fputc('\n', stderr);
}
#include "plugin_scanners.inc"

typedef void (*nvmtl_free_fn)(uint8_t *p, size_t len);
typedef int (*nvmtl_lower_fn)(const uint8_t *, size_t, uint8_t **, size_t *, char *, size_t);
typedef int (*nvmtl_lower_ex_fn)(const uint8_t *, size_t, uint32_t, uint8_t **, size_t *, uint32_t *, char *, size_t);
typedef int (*nvmtl_fc_fn)(const char *, const char *, const uint32_t *, const uint32_t *, const uint8_t *const *, size_t,
                           uint8_t **, size_t *, char *, size_t);
static nvmtl_lower_fn xlate_lower; static nvmtl_lower_ex_fn xlate_lower_ex; static nvmtl_free_fn xlate_free;
static nvmtl_fc_fn xlate_fc, xlate_refl_fc;
static int (*xlate_sampler)(const char *, const char *, const char *, uint8_t **, size_t *, char *, size_t);
static NSString *str(id v) { return [v isKindOfClass:[NSString class]] ? v : nil; }
// The plugin's NVMTLShaderRoute.m nvmtl_bsn_pixel_states, without its bias/reduction check (the states here are its own).
static int pixel_options(NSDictionary *states, bsn_options *o) {
    for (NSString *k in states) {
        NSDictionary *st = states[k];
        const char *addr[3] = { str(st[@"address_mode_s"]).UTF8String, str(st[@"address_mode_t"]).UTF8String, str(st[@"address_mode_r"]).UTF8String };
        if (nvmtl_bsn_pixel_sampler(o, (uint32_t)k.integerValue, str(st[@"min_filter"]).UTF8String, str(st[@"mag_filter"]).UTF8String,
                                    str(st[@"mip_filter"]).UTF8String, addr, str(st[@"border_color"]).UTF8String,
                                    str(st[@"compare_function"]).UTF8String, [st[@"max_anisotropy"] unsignedIntValue],
                                    [st[@"lod_min_clamp"] floatValue], [st[@"lod_max_clamp"] floatValue])) return -1;
    }
    return 0;
}
static int nvmtl_xlate_ready(void) { return xlate_lower != NULL; }
static int nvmtl_table_ubo(void) { return 1; }        // ANV: scalarBlockLayout, translator has lower_ex
static int nvmtl_align_guard_on(void) { return 1; }
#include "nvmtl_addr_post.h"
// nvmtl_vk.c nvmtl_address_shader, without its caches: a render module whose report names a promise is built SAFE.
static NSData *render_lowered(const void *data, size_t len, uint32_t info[4]) {
    NSData *d = nvmtl_address_shader_g_uncached(data, len, 0, info);
    if (d && (info[0] || info[2])) d = nvmtl_address_shader_g_uncached(data, len, 1, NULL);
    return d;
}

static void *(*LContextCreate)(void); static void (*LContextDispose)(void *);
static void *(*LBuffer)(const char *, size_t, const char *); static void (*LDisposeBuffer)(void *);
static int (*LParse)(void *, void *, void **); static char *(*LPrint)(void *); static void (*LDisposeModule)(void *);
static void (*LDisposeMessage)(char *);
static NSString *air_text(NSData *air) {
    void *c = LContextCreate(), *b = LBuffer(air.bytes, air.length, "nvmtl-air"), *m = NULL; NSString *r = nil;
    if (b && !LParse(c, b, &m) && m) { char *t = LPrint(m); if (t) { r = @(t); LDisposeMessage(t); } }
    if (m) LDisposeModule(m);
    if (b) LDisposeBuffer(b);
    LContextDispose(c);
    return r;
}

typedef int (*bsn_compile_fn)(const void *, size_t, const char *, uint32_t, const bsn_constant *, uint32_t, const bsn_options *,
                              void **, size_t *, char *, size_t);
static bsn_compile_fn bsn_compile_p; static void (*bsn_free_p)(void *, size_t);

static NSData *unhex(NSString *s) {
    NSMutableData *d = [NSMutableData dataWithLength:s.length / 2]; uint8_t *p = d.mutableBytes;
    for (NSUInteger i = 0; i + 1 < s.length; i += 2) p[i / 2] = (uint8_t)strtoul([[s substringWithRange:NSMakeRange(i, 2)] UTF8String], NULL, 16);
    return d;
}
static NSArray *mask_list(const uint64_t *m, unsigned words) {
    NSMutableArray *a = [NSMutableArray new];
    for (unsigned i = 0; i < words * 64; i++) if ((m[i >> 6] >> (i & 63)) & 1) [a addObject:@(i)];
    return a;
}
static uint32_t spirv_caps(NSData *spv) {
    const uint32_t *w = spv.bytes; size_t n = spv.length / 4; uint32_t caps = 0;
    for (size_t i = 5; i < n; ) {
        uint32_t wc = w[i] >> 16, op = w[i] & 0xffffu; if (!wc || i + wc > n) break;
        if (op == 17 && wc == 2) {
            uint32_t c = w[i + 1];
            caps |= c == 9 ? BSN_CAP_FLOAT16 : c == 4433 ? BSN_CAP_STORAGE16 : c == 4434 ? BSN_CAP_UNIFORM_STORAGE16 :
                    c == 5345 ? BSN_CAP_VK_MEMORY_MODEL : c == 5346 ? BSN_CAP_VK_DEVICE_SCOPE : c == 6022 ? BSN_CAP_COOP_MATRIX :
                    c == 12 ? BSN_CAP_INT64_ATOMICS : 0;
        }
        i += wc;
    }
    return caps;
}

int main(int argc, char **argv) {
    @autoreleasepool {
        if (argc < 6) { fprintf(stderr, "usage: route-differential TRANSLATOR FRONTEND CAPTURE AIR OUT [EXTRA]\n"); return 2; }
        void *t = dlopen(argv[1], RTLD_NOW | RTLD_LOCAL), *f = dlopen(argv[2], RTLD_NOW | RTLD_LOCAL);
        void *l = dlopen("/System/Library/PrivateFrameworks/GPUCompiler.framework/Versions/32023/Libraries/libLLVM.dylib", RTLD_NOW | RTLD_LOCAL);
        if (!t || !f || !l) { fprintf(stderr, "dlopen: %s\n", dlerror()); return 2; }
        xlate_lower = dlsym(t, "nvmtl_lower_buffer_addresses"); xlate_lower_ex = dlsym(t, "nvmtl_lower_buffer_addresses_ex");
        xlate_free = dlsym(t, "nvmtl_translate_free"); xlate_fc = dlsym(t, "nvmtl_translate_fc"); xlate_refl_fc = dlsym(t, "nvmtl_reflect_fc");
        xlate_sampler = dlsym(t, "nvmtl_translate_samplers");
        void (*setcaps)(uint32_t) = dlsym(t, "nvmtl_translate_set_caps"); if (setcaps) setcaps(3u);
        LContextCreate = dlsym(l, "LLVMContextCreate"); LContextDispose = dlsym(l, "LLVMContextDispose");
        LBuffer = dlsym(l, "LLVMCreateMemoryBufferWithMemoryRangeCopy"); LDisposeBuffer = dlsym(l, "LLVMDisposeMemoryBuffer");
        LParse = dlsym(l, "LLVMParseBitcodeInContext2"); LPrint = dlsym(l, "LLVMPrintModuleToString");
        LDisposeModule = dlsym(l, "LLVMDisposeModule"); LDisposeMessage = dlsym(l, "LLVMDisposeMessage");
        bsn_compile_p = dlsym(f, "bsn_compile"); bsn_free_p = dlsym(f, "bsn_free");
        if (!xlate_fc || !xlate_lower_ex || !bsn_compile_p || !LPrint) { fprintf(stderr, "missing symbols\n"); return 2; }

        NSString *capture = @(argv[3]), *airDir = @(argv[4]);
        NSMutableArray *inputs = [NSMutableArray new];
        for (NSString *sub in @[@"recipes", @"spool"]) {
            NSString *dir = [capture stringByAppendingPathComponent:sub];
            for (NSString *name in [[[NSFileManager defaultManager] contentsOfDirectoryAtPath:dir error:NULL] sortedArrayUsingSelector:@selector(compare:)]) {
                if (![name hasSuffix:@".json"]) continue;
                NSDictionary *r = [NSJSONSerialization JSONObjectWithData:[NSData dataWithContentsOfFile:[dir stringByAppendingPathComponent:name]] options:0 error:NULL];
                if (!r) continue;
                NSMutableDictionary *m = [r mutableCopy]; m[@"id"] = [name stringByDeletingPathExtension];
                m[@"air"] = [airDir stringByAppendingPathComponent:[r[@"bitcode_sha256"] stringByAppendingPathExtension:@"air"]];
                [inputs addObject:m];
            }
        }
        if (argc > 6) [inputs addObjectsFromArray:[NSJSONSerialization JSONObjectWithData:[NSData dataWithContentsOfFile:@(argv[6])] options:0 error:NULL]];

        NSMutableArray *results = [NSMutableArray new]; NSMutableDictionary *counts = [NSMutableDictionary new];
        for (NSDictionary *in in inputs) {
            NSMutableDictionary *res = [@{ @"id": in[@"id"], @"entry": in[@"entry"], @"stage": in[@"stage"] } mutableCopy];
            [results addObject:res];
            NSData *bitcode = [NSData dataWithContentsOfFile:in[@"air"]];
            if (!bitcode) { res[@"error"] = @"no bitcode"; continue; }
            const char *stage = [in[@"stage"] UTF8String];
            uint32_t bstage = !strcmp(stage, "vertex") ? BSN_STAGE_VERTEX : !strcmp(stage, "fragment") ? BSN_STAGE_FRAGMENT : BSN_STAGE_KERNEL;
            NSArray *cs = in[@"constants"]; size_t nc = cs.count;
            NSDictionary *samplers = in[@"samplers"];
            uint32_t idx[64], sz[64], type[64]; const uint8_t *pay[64]; NSMutableArray *keep = [NSMutableArray new];
            bsn_constant bc[64];
            for (size_t i = 0; i < nc && i < 64; i++) {
                NSData *d = unhex(cs[i][2]); [keep addObject:d];
                idx[i] = [cs[i][0] unsignedIntValue]; type[i] = [cs[i][1] unsignedIntValue]; sz[i] = (uint32_t)d.length; pay[i] = d.bytes;
                bc[i] = (bsn_constant){ idx[i], type[i], d.bytes, sz[i] };
            }
            static const char needle[] = "air.simdgroup_matrix_8x8";
            if (memmem(bitcode.bytes, bitcode.length, needle, sizeof needle - 1)) res[@"note"] = @"simdgroup matrix: the plugin's unroll pass is not reproduced";
            // SPIR-V route.
            NSString *ll = air_text(bitcode);
            uint8_t *o = NULL; size_t on = 0; char e[1024] = {0};
            NSData *spv = nil, *lowered = nil; uint32_t info[4] = {0}; NSDictionary *refl = nil;
            if (!ll) res[@"spirv_error"] = @"AIR text";
            else if (samplers) {   // the plugin's nvmtl_translate_samplers JSON: states and the constants as byte arrays
                NSMutableDictionary *fc = [NSMutableDictionary new];
                for (size_t i = 0; i < nc; i++) {
                    NSMutableArray *b = [NSMutableArray new];
                    for (uint32_t j = 0; j < sz[i]; j++) [b addObject:@(pay[i][j])];
                    fc[[@(idx[i]) stringValue]] = b;
                }
                NSData *js = [NSJSONSerialization dataWithJSONObject:@{@"samplers": samplers, @"constants": fc} options:NSJSONWritingSortedKeys error:NULL];
                NSString *j = [[NSString alloc] initWithData:js encoding:NSUTF8StringEncoding];
                if (!xlate_sampler) res[@"spirv_error"] = @"no nvmtl_translate_samplers";
                else if (xlate_sampler(ll.UTF8String, stage, j.UTF8String, &o, &on, e, sizeof e)) res[@"spirv_error"] = @(e);
            } else if (xlate_fc(ll.UTF8String, stage, idx, sz, pay, nc, &o, &on, e, sizeof e)) res[@"spirv_error"] = @(e);
            if (o && !res[@"spirv_error"]) {
                spv = [NSData dataWithBytes:o length:on]; xlate_free(o, on);
                if (bstage == BSN_STAGE_KERNEL) lowered = nvmtl_address_shader_g_uncached(spv.bytes, spv.length, 0, info);
                else { lowered = render_lowered(spv.bytes, spv.length, info); }
                if (!lowered) res[@"spirv_error"] = @"address lowering refused";
                if (getenv("DIFF_DUMP")) {   // the translated and the lowered module, for spirv-dis
                    NSString *base = [@(getenv("DIFF_DUMP")) stringByAppendingPathComponent:in[@"id"]];
                    [spv writeToFile:[base stringByAppendingString:@".spv"] atomically:NO];
                    [lowered writeToFile:[base stringByAppendingString:@".lowered.spv"] atomically:NO];
                }
                if (xlate_refl_fc && !xlate_refl_fc(ll.UTF8String, stage, idx, sz, pay, nc, &o, &on, e, sizeof e)) {
                    refl = [NSJSONSerialization JSONObjectWithData:[NSData dataWithBytes:o length:on] options:0 error:NULL]; xlate_free(o, on);
                }
            }
            // NIR route.
            bsn_options opt; memset(&opt, 0, sizeof opt); opt.size = sizeof opt;
            if (bstage == BSN_STAGE_KERNEL) opt.local_size[0] = opt.local_size[1] = opt.local_size[2] = 1;
            NSArray *tgl = in[@"threadgroup_lengths"];   // an extra input's threadgroup(n) byte lengths, as the plugin sets them at dispatch
            for (NSUInteger i = 0; i < tgl.count && i < 32; i++) opt.threadgroup_lengths[i] = [tgl[i] unsignedIntValue];
            if (tgl.count) opt.n_threadgroup_lengths = tgl.count < 32 ? (uint32_t)tgl.count : 32;
            if (samplers && pixel_options(samplers, &opt)) res[@"nir_error"] = @"pixel-coordinate state outside bsn_options";
            void *co = NULL; size_t cn = 0; char ce[1024] = {0};
            int rc = bsn_compile_p(bitcode.bytes, bitcode.length, [in[@"entry"] UTF8String], bstage, bc, (uint32_t)nc, &opt, &co, &cn, ce, sizeof ce);
            if (rc) res[@"nir_error"] = [NSString stringWithFormat:@"%d %s", rc, ce];
            NSData *container = co ? [NSData dataWithBytes:co length:cn] : nil; if (co) bsn_free_p(co, cn);
            if (container && getenv("DIFF_DUMP"))
                [container writeToFile:[[@(getenv("DIFF_DUMP")) stringByAppendingPathComponent:in[@"id"]] stringByAppendingString:@".bsn"] atomically:NO];
            if (!lowered || !container) { counts[@"not_compared"] = @([counts[@"not_compared"] intValue] + 1); continue; }
            const bsn_sidecar *s = NULL;
            bsn_container_view(container.bytes, container.length, NULL, NULL, NULL, NULL, &s);

            NSMutableDictionary *spirvF = [NSMutableDictionary new], *nirF = [NSMutableDictionary new];
            uint64_t m[4]; int ok = nvmtl_spirv_mask(lowered.bytes, lowered.length, m);
            spirvF[@"slot_mask"] = ok ? mask_list(m, 4) : @"unreadable"; nirF[@"slot_mask"] = mask_list(s->slot_mask, 4);
            spirvF[@"stex_hi"] = @(nvmtl_spirv_stex_hi(lowered.bytes, lowered.length)); nirF[@"stex_hi"] = @(s->stex_hi);
            nvmtl_spirv_texel_mask(lowered.bytes, lowered.length, m);
            spirvF[@"texel_mask"] = mask_list(m, 4); nirF[@"texel_mask"] = mask_list(s->texel_mask, 4);
            spirvF[@"index1"] = @(nvmtl_spirv_has_index1(spv.bytes, spv.length)); nirF[@"index1"] = @((s->flags & BSN_SC_INDEX1) != 0);
            spirvF[@"heap_set"] = @(nvmtl_spirv_uses_set(lowered.bytes, lowered.length / 4, 2)); nirF[@"heap_set"] = @((s->flags & BSN_SC_HEAP_SET) != 0);
            spirvF[@"table_ssbo"] = @(nvmtl_spirv_ssbo_table(lowered.bytes, lowered.length)); nirF[@"table_ssbo"] = @0;
            uint32_t pt = 0, cps = 0;
            spirvF[@"tess"] = @(nvmtl_spirv_tess_info(spv.bytes, spv.length, &pt, &cps)); nirF[@"tess"] = @((s->flags & BSN_SC_TESSELLATION) != 0);
            if (bstage == BSN_STAGE_KERNEL) { spirvF[@"linear"] = @(nvmtl_spirv_has_specid(lowered.bytes, lowered.length / 4, 3)); nirF[@"linear"] = @((s->flags & BSN_SC_LINEAR) != 0); }
            if (bstage == BSN_STAGE_VERTEX) {
                uint8_t k[32]; nvmtl_spv_input_kinds(lowered.bytes, lowered.length, k);
                NSMutableArray *a = [NSMutableArray new], *b = [NSMutableArray new];
                for (int i = 0; i < 32; i++) { [a addObject:@(k[i])]; [b addObject:@(s->vertex_input_kind[i])]; }
                spirvF[@"vertex_input_kind"] = a; nirF[@"vertex_input_kind"] = b;
            }
            uint64_t decl[2][8];
            if (nvmtl_spirv_declared(spv, decl)) {  // the plugin reads the translated module, before the pipeline retargets set 0
                spirvF[@"declared"] = mask_list(decl[0], 8); nirF[@"declared"] = mask_list(s->declared[s->set], 8);
                spirvF[@"declared_other_set"] = mask_list(decl[1], 8); nirF[@"declared_other_set"] = mask_list(s->declared[s->set ? 0 : 1], 8);
            }
            spirvF[@"caps"] = @(spirv_caps(lowered)); nirF[@"caps"] = @(s->caps);
            spirvF[@"align"] = @[@(info[0]), @(info[1]), @(info[2]), @(info[3])];
            nirF[@"align"] = @[@(s->align_mask), @(s->align_req), @(s->align_untraceable), @(s->align_accesses)];
            // Constexpr samplers (reflection StaticSampler: metal_index is the sampler slot) and varying names.
            NSMutableArray *rs = [NSMutableArray new], *ns = [NSMutableArray new], *rv = [NSMutableArray new], *nv = [NSMutableArray new];
            for (NSDictionary *b in refl[@"bindings"]) if ([b[@"kind"] isEqual:@"StaticSampler"])
                [rs addObject:[NSString stringWithFormat:@"%@:%@", b[@"metal_index"], b[@"static_sampler"][@"raw_words"][0]]];
            const bsn_sampler *sv = (const bsn_sampler *)((const char *)s + s->samplers_offset);
            for (uint32_t i = 0; i < s->n_samplers; i++) [ns addObject:[NSString stringWithFormat:@"%u:%llu", sv[i].slot, (unsigned long long)sv[i].word0]];
            for (NSDictionary *v in refl[@"varyings"]) { id k = v[@"user_semantic"] ?: v[@"name"]; if (k) [rv addObject:k]; }
            const bsn_varying *vv = (const bsn_varying *)((const char *)s + s->varyings_offset);
            for (uint32_t i = 0; i < s->n_varyings; i++) [nv addObject:@(bsn_sidecar_string(s, vv[i].name_offset))];
            spirvF[@"constexpr_samplers"] = [rs sortedArrayUsingSelector:@selector(compare:)]; nirF[@"constexpr_samplers"] = [ns sortedArrayUsingSelector:@selector(compare:)];
            spirvF[@"varyings"] = [rv sortedArrayUsingSelector:@selector(compare:)]; nirF[@"varyings"] = [nv sortedArrayUsingSelector:@selector(compare:)];
            NSMutableDictionary *diff = [NSMutableDictionary new];
            for (NSString *k in spirvF) if (![spirvF[k] isEqual:nirF[k]]) diff[k] = @{ @"spirv": spirvF[k], @"nir": nirF[k] ?: [NSNull null] };
            for (NSString *k in spirvF) if (!diff[k]) counts[[@"equal:" stringByAppendingString:k]] = @([counts[[@"equal:" stringByAppendingString:k]] intValue] + 1);
            for (NSString *k in diff) counts[[@"differ:" stringByAppendingString:k]] = @([counts[[@"differ:" stringByAppendingString:k]] intValue] + 1);
            res[@"differ"] = diff; res[@"spirv"] = spirvF; res[@"nir"] = nirF;
            if (refl[@"varyings"]) res[@"reflection_varyings"] = refl[@"varyings"];
            counts[@"compared"] = @([counts[@"compared"] intValue] + 1);
            if (!diff.count) counts[@"all_equal"] = @([counts[@"all_equal"] intValue] + 1);
        }
        NSDictionary *report = @{ @"inputs": @(inputs.count), @"counts": counts, @"results": results };
        [[NSJSONSerialization dataWithJSONObject:report options:NSJSONWritingPrettyPrinted | NSJSONWritingSortedKeys error:NULL] writeToFile:@(argv[5]) atomically:YES];
        printf("%s\n", [[[NSString alloc] initWithData:[NSJSONSerialization dataWithJSONObject:counts options:NSJSONWritingSortedKeys error:NULL] encoding:NSUTF8StringEncoding] UTF8String]);
    }
    return 0;
}
