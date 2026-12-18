// gpubench: a bounded Metal benchmark for the BigSurf graphics stack (#124).
//
// Baseline scenes (fill, tris, draws, tex, passes, compute) and heavy scenes (raymarch, deferred, particles, msaa,
// mix) render one frame per command buffer, --frames-in-flight outstanding, with completion handlers. Each variant has
// a 2 s warm-up and a measured interval (--seconds; default 8 for the baseline scenes, 10 for the heavy ones; mix runs
// 2 x --seconds, default 20), then a deterministic frame is read back and checksummed.
// --mode offscreen (default) renders into a --size WxH BGRA8 texture, no window. --mode window | fullscreen |
// fullscreen-native renders every scene into the drawables of a CAMetalLayer on --display N (a titled window of
// --window-size points, a borderless window covering the display at its mode's pixel size, or AppKit's full-screen
// space) with --sync on|off, and reports presented frames per scene. The present scene (offscreen mode only) opens
// its own borderless window and ramps the fill load with display sync on and off.
// Shaders are compiled at run time from the sources below, or loaded from --metallib PATH (built by build.sh when the
// Metal toolchain is installed), so a translation failure can be told apart from a compile-service failure.
//
// Shader rules: the baseline scenes (kMSL) keep to what BigSurfMetal's AIR translator is known to handle: no bool
// values, branches, ternaries, constant arrays, discard, threadgroup memory, atomics or argument buffers. The heavy
// scenes (kMSLHeavy*) are written the way an application writes them (loops with early exit, branches, bool logic,
// select, constant arrays, discard, helper functions, structs, matrices, texture arrays, cube maps, comparison
// samplers, derivatives, MRT, MSAA, point sprites); each heavy scene compiles its own library, so one that does not
// translate fails alone.
//
// Build: tools/gpubench/build.sh (universal x86_64 + arm64, macOS 13.0 deployment target).
#import <AppKit/AppKit.h>
#import <Foundation/Foundation.h>
#import <Metal/Metal.h>
#import <ImageIO/ImageIO.h>
#import <QuartzCore/QuartzCore.h>
#include <CoreVideo/CoreVideo.h>
#include <mach/mach_time.h>
#include <simd/simd.h>
#include <stdatomic.h>
#include <sys/utsname.h>

#define GPUBENCH_VERSION "2"

static const char *kMSL = R"MSL(#include <metal_stdlib>
using namespace metal;

struct VOut { float4 pos [[position]]; float4 col; float2 uv; };

// Corner of a 6-vertex quad (two triangles) from the vertex id, by bit masks: x bits 0b110010, y bits 0b101100.
static float2 corner(uint vid) { return float2(float((50u >> vid) & 1u), float((44u >> vid) & 1u)); }

static uint mix32(uint x) {
    x ^= x >> 16; x *= 0x7feb352du; x ^= x >> 15; x *= 0x846ca68bu; x ^= x >> 16; return x;
}

// Full-target quad. uv (0,0) is the top left.
vertex VOut full_vs(uint vid [[vertex_id]]) {
    float2 c = corner(vid);
    VOut o; o.pos = float4(c.x * 2.0 - 1.0, 1.0 - c.y * 2.0, 0.0, 1.0); o.col = float4(1.0); o.uv = c; return o;
}

// fill: tinted gradient, alpha-blended (the tint's alpha).
struct FillU { float4 tint; };
vertex VOut fill_vs(uint vid [[vertex_id]], constant FillU &u [[buffer(0)]]) {
    float2 c = corner(vid);
    VOut o; o.pos = float4(c.x * 2.0 - 1.0, 1.0 - c.y * 2.0, 0.0, 1.0); o.col = u.tint; o.uv = c; return o;
}
fragment float4 fill_fs(VOut in [[stage_in]]) {
    return float4(in.uv.x * in.col.r, in.uv.y * in.col.g, (1.0 - in.uv.x) * in.col.b, in.col.a);
}

// tris: one small triangle per grid cell and instance, jittered, with a hashed depth.
struct TrisU { uint4 grid; float4 cell; };
vertex VOut tris_vs(uint vid [[vertex_id]], uint iid [[instance_id]], constant TrisU &u [[buffer(0)]]) {
    uint cx = iid % u.grid.x; uint cy = iid / u.grid.x;
    uint h = mix32(iid * 2654435761u + 12345u);
    float2 c = float2(float(vid & 1u), float(vid >> 1));
    float2 j = float2(float(h & 255u), float((h >> 8) & 255u)) / 255.0;
    float2 p = (float2(float(cx), float(cy)) + c * 1.6 + j * 0.4 - 0.2) * u.cell.xy - 1.0;
    VOut o;
    o.pos = float4(p.x, p.y, float((h >> 16) & 1023u) / 1024.0, 1.0);
    o.col = float4(float(h & 255u) / 255.0, float((h >> 8) & 255u) / 255.0, float((h >> 24) & 255u) / 255.0, 1.0);
    o.uv = c; return o;
}
fragment float4 color_fs(VOut in [[stage_in]]) { return in.col; }

// draws, passes: a pixel-aligned rectangle (rect = x, y, w, h in pixels) in a target of size.xy pixels.
struct RectU { float4 rect; };
struct SizeU { float4 size; };
vertex VOut rect_vs(uint vid [[vertex_id]], constant RectU &u [[buffer(0)]], constant SizeU &g [[buffer(1)]]) {
    float2 c = corner(vid); float2 p = u.rect.xy + c * u.rect.zw;
    VOut o; o.pos = float4(p.x / g.size.x * 2.0 - 1.0, 1.0 - p.y / g.size.y * 2.0, 0.0, 1.0);
    o.col = float4(1.0); o.uv = c; return o;
}
// Nearest sampling at texel centres of a 64x64 tile: exact on any GPU.
fragment float4 draws_fs0(VOut in [[stage_in]], texture2d<float> t [[texture(0)]], sampler s [[sampler(0)]]) {
    return t.sample(s, fract(in.pos.xy / 64.0));
}
fragment float4 draws_fs1(VOut in [[stage_in]], texture2d<float> t [[texture(0)]], sampler s [[sampler(0)]]) {
    return t.sample(s, fract(in.pos.xy / 64.0)).bgra;
}
fragment float4 draws_fs2(VOut in [[stage_in]], texture2d<float> t [[texture(0)]], sampler s [[sampler(0)]]) {
    return t.sample(s, fract(in.pos.xy / 64.0)).gbra;
}
fragment float4 draws_fs3(VOut in [[stage_in]], texture2d<float> t [[texture(0)]], sampler s [[sampler(0)]]) {
    return t.sample(s, fract(in.pos.xy / 64.0)).brga;
}
fragment float4 flat_fs(VOut in [[stage_in]], constant float4 &c [[buffer(0)]]) { return c; }

// tex: trilinear sampling of a large mipmapped texture, added in eighths.
struct TexU { float4 xf; };
fragment float4 tex_fs(VOut in [[stage_in]], constant TexU &u [[buffer(0)]], texture2d<float> t [[texture(0)]],
                       sampler s [[sampler(0)]]) {
    return t.sample(s, in.uv * u.xf.xy + u.xf.zw) * 0.125;
}
// Content of the large textures' level 0 (k.x = texture index).
fragment float4 gen_fs(VOut in [[stage_in]], constant uint4 &k [[buffer(0)]]) {
    uint2 p = uint2(in.pos.xy);
    uint h = mix32((p.x >> 4) * 4099u + (p.y >> 4) * 7u + k.x * 1000003u);
    float3 base = float3(float(h & 255u), float((h >> 8) & 255u), float((h >> 16) & 255u)) / 255.0;
    float g = float((p.x ^ p.y) & 255u) / 255.0;
    return float4(base * 0.75 + g * 0.25, 1.0);
}

// passes: copy the previous pass scaled by integer arithmetic, and place a pass's target 1:1 in the composite.
struct PassU { uint4 sz; };
fragment float4 pass_copy_fs(VOut in [[stage_in]], constant PassU &u [[buffer(0)]], texture2d<float> prev [[texture(0)]]) {
    uint2 p = uint2(in.pos.xy) * u.sz.x / u.sz.y;
    return prev.read(p).gbra;
}
fragment float4 tile_fs(VOut in [[stage_in]], constant float4 &r [[buffer(0)]], texture2d<float> t [[texture(0)]]) {
    return t.read(uint2(in.pos.xy) - uint2(r.xy));
}

// compute: integer mix of a pixel and its lower-right neighbour.
kernel void cs_main(texture2d<float, access::read> src [[texture(0)]], texture2d<float, access::write> dst [[texture(1)]],
                    constant uint4 &u [[buffer(0)]], uint2 gid [[thread_position_in_grid]]) {
    uint4 c = uint4(src.read(gid) * 255.0 + 0.5);
    uint2 q = uint2((gid.x + 1u) % u.x, (gid.y + 1u) % u.y);
    uint4 n = uint4(src.read(q) * 255.0 + 0.5);
    uint4 r = (c + n * 3u + uint4(gid.x, gid.y, gid.x ^ gid.y, 0u)) & 255u;
    dst.write(float4(float3(r.xyz) / 255.0, 1.0), gid);
}
)MSL";

// ---------------------------------------------------------------------------------------------------------------
// Options and globals

static id<MTLDevice> gDev;
static id<MTLCommandQueue> gQ;
static id<MTLLibrary> gLib;
static NSUInteger gW = 2880, gH = 1920, gFIF = 3, gDisplay = 0;
static double gWarm = 2.0, gSeconds = 8.0;
static MTLStorageMode gCpuStorage;  // CPU-visible textures: Shared on unified memory, else Managed
static atomic_long gTotalErrors;
static NSString *gDumpDir, *gDumpName;  // --dump DIR: each readback as DIR/<scene>-<variant>-<size>.png
static id<NSObject> gActivity;  // no App Nap or timer coalescing while measuring

typedef struct { float v[4]; } F4;
typedef struct { uint32_t v[4]; } U4;

static double now(void) { return CACurrentMediaTime(); }
// Unix time of a now() value, for matching the 1 Hz power samples to a scene's measured window.
static double epoch(double t) { return [[NSDate date] timeIntervalSince1970] - now() + t; }
static uint32_t lcg(uint32_t *s) { *s = *s * 1664525u + 1013904223u; return *s >> 8; }

static void die(NSString *m) { fprintf(stderr, "gpubench: %s\n", m.UTF8String); exit(2); }

static id<MTLFunction> fn(NSString *name) {
    id<MTLFunction> f = [gLib newFunctionWithName:name];
    if (!f) die([NSString stringWithFormat:@"function %@ not in the library", name]);
    return f;
}

static id<MTLRenderPipelineState> mkpipe(NSString *vs, NSString *fs, MTLPixelFormat fmt, int blend, BOOL depth,
                                       NSError **err) {
    MTLRenderPipelineDescriptor *d = [MTLRenderPipelineDescriptor new];
    d.label = [NSString stringWithFormat:@"%@+%@", vs, fs];
    d.vertexFunction = fn(vs); d.fragmentFunction = fn(fs);
    d.colorAttachments[0].pixelFormat = fmt;
    if (blend == 1) {  // over: src * a + dst * (1 - a)
        d.colorAttachments[0].blendingEnabled = YES;
        d.colorAttachments[0].sourceRGBBlendFactor = MTLBlendFactorSourceAlpha;
        d.colorAttachments[0].destinationRGBBlendFactor = MTLBlendFactorOneMinusSourceAlpha;
        d.colorAttachments[0].sourceAlphaBlendFactor = MTLBlendFactorOne;
        d.colorAttachments[0].destinationAlphaBlendFactor = MTLBlendFactorOneMinusSourceAlpha;
    } else if (blend == 2) {  // add
        d.colorAttachments[0].blendingEnabled = YES;
        d.colorAttachments[0].sourceRGBBlendFactor = MTLBlendFactorOne;
        d.colorAttachments[0].destinationRGBBlendFactor = MTLBlendFactorOne;
        d.colorAttachments[0].sourceAlphaBlendFactor = MTLBlendFactorOne;
        d.colorAttachments[0].destinationAlphaBlendFactor = MTLBlendFactorOne;
    }
    if (depth) d.depthAttachmentPixelFormat = MTLPixelFormatDepth32Float;
    return [gDev newRenderPipelineStateWithDescriptor:d error:err];
}

static id<MTLTexture> tex2d(MTLPixelFormat f, NSUInteger w, NSUInteger h, NSUInteger mips, MTLStorageMode sm,
                            MTLTextureUsage usage) {
    MTLTextureDescriptor *d = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:f width:w height:h
                                                                             mipmapped:NO];
    d.mipmapLevelCount = mips; d.storageMode = sm; d.usage = usage;
    return [gDev newTextureWithDescriptor:d];
}

static id<MTLTexture> target(NSUInteger w, NSUInteger h) {
    return tex2d(MTLPixelFormatBGRA8Unorm, w, h, 1, MTLStorageModePrivate,
                 MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead);
}

// A CPU-filled texture with LCG content (alpha 255).
static id<MTLTexture> lcg_texture(MTLPixelFormat f, NSUInteger w, NSUInteger h, uint32_t seed, MTLTextureUsage usage) {
    id<MTLTexture> t = tex2d(f, w, h, 1, gCpuStorage, usage);
    uint32_t *px = malloc(w * h * 4);
    for (NSUInteger i = 0; i < w * h; i++) px[i] = lcg(&seed) | 0xff000000u;
    [t replaceRegion:MTLRegionMake2D(0, 0, w, h) mipmapLevel:0 withBytes:px bytesPerRow:w * 4];
    free(px);
    return t;
}

static MTLRenderPassDescriptor *rpd(id<MTLTexture> t, double r, double g, double b) {
    MTLRenderPassDescriptor *d = [MTLRenderPassDescriptor renderPassDescriptor];
    d.colorAttachments[0].texture = t;
    d.colorAttachments[0].loadAction = MTLLoadActionClear;
    d.colorAttachments[0].storeAction = MTLStoreActionStore;
    d.colorAttachments[0].clearColor = MTLClearColorMake(r, g, b, 1.0);
    return d;
}

// ---------------------------------------------------------------------------------------------------------------
// Statistics, readback

static double pct(double *v, long n, double p) {
    if (n <= 0) return 0;
    long i = (long)(p * (double)(n - 1) + 0.5);
    return v[i < 0 ? 0 : i >= n ? n - 1 : i];
}
static int cmpd(const void *a, const void *b) {
    double x = *(const double *)a, y = *(const double *)b; return x < y ? -1 : x > y;
}
static NSDictionary *dist(double *v, long n) {
    double *s = malloc(sizeof(double) * (size_t)(n ? n : 1)); long m = 0;
    for (long i = 0; i < n; i++) if (v[i] > 0) s[m++] = v[i];
    qsort(s, (size_t)m, sizeof(double), cmpd);
    NSDictionary *r = @{@"median": @(round(pct(s, m, 0.5) * 1e4) / 1e4), @"p99": @(round(pct(s, m, 0.99) * 1e4) / 1e4),
                        @"n": @(m)};
    free(s); return r;
}

// Copy level 0 into a CPU-visible texture, then checksum (FNV-1a 64 over rows) and the mean colour per quadrant.
static NSDictionary *readback(id<MTLTexture> t, BOOL exact, NSString *why) {
    NSUInteger w = t.width, h = t.height;
    id<MTLTexture> rb = tex2d(t.pixelFormat, w, h, 1, gCpuStorage, MTLTextureUsageShaderRead);
    id<MTLCommandBuffer> cb = [gQ commandBuffer];
    id<MTLBlitCommandEncoder> be = [cb blitCommandEncoder];
    [be copyFromTexture:t sourceSlice:0 sourceLevel:0 sourceOrigin:MTLOriginMake(0, 0, 0) sourceSize:MTLSizeMake(w, h, 1)
              toTexture:rb destinationSlice:0 destinationLevel:0 destinationOrigin:MTLOriginMake(0, 0, 0)];
    if (gCpuStorage == MTLStorageModeManaged) [be synchronizeResource:rb];
    [be endEncoding];
    [cb commit]; [cb waitUntilCompleted];
    if (cb.status != MTLCommandBufferStatusCompleted) {
        atomic_fetch_add(&gTotalErrors, 1);
        return @{@"error": [NSString stringWithFormat:@"readback command buffer status %ld %@", (long)cb.status,
                            cb.error.localizedDescription ?: @""]};
    }
    uint8_t *px = malloc(w * h * 4);
    [rb getBytes:px bytesPerRow:w * 4 fromRegion:MTLRegionMake2D(0, 0, w, h) mipmapLevel:0];
    uint64_t fnv = 0xcbf29ce484222325ull;
    double q[4][4] = {{0}};
    BOOL bgra = t.pixelFormat == MTLPixelFormatBGRA8Unorm;
    for (NSUInteger y = 0; y < h; y++) {
        const uint8_t *row = px + y * w * 4;
        for (NSUInteger i = 0; i < w * 4; i++) { fnv ^= row[i]; fnv *= 0x100000001b3ull; }
        for (NSUInteger x = 0; x < w; x++) {
            int k = (y >= h / 2) * 2 + (x >= w / 2);
            const uint8_t *p = row + x * 4;
            q[k][0] += bgra ? p[2] : p[0]; q[k][1] += p[1]; q[k][2] += bgra ? p[0] : p[2]; q[k][3] += p[3];
        }
    }
    if (gDumpDir && gDumpName) {
        CGColorSpaceRef cs = CGColorSpaceCreateWithName(kCGColorSpaceSRGB);
        CGBitmapInfo bi = bgra ? (kCGBitmapByteOrder32Little | kCGImageAlphaNoneSkipFirst) : (CGBitmapInfo)kCGImageAlphaNoneSkipLast;
        CGContextRef ctx = CGBitmapContextCreate(px, w, h, 8, w * 4, cs, bi);
        CGImageRef img = ctx ? CGBitmapContextCreateImage(ctx) : NULL;
        NSString *path = [gDumpDir stringByAppendingPathComponent:[NSString stringWithFormat:@"%@-%lux%lu.png", gDumpName,
                                                                   (unsigned long)w, (unsigned long)h]];
        CGImageDestinationRef dst = img ? CGImageDestinationCreateWithURL((__bridge CFURLRef)[NSURL fileURLWithPath:path],
                                                                          CFSTR("public.png"), 1, NULL) : NULL;
        if (dst) { CGImageDestinationAddImage(dst, img, NULL); CGImageDestinationFinalize(dst); CFRelease(dst); }
        else fprintf(stderr, "gpubench: --dump: cannot write %s\n", path.UTF8String);
        if (img) CGImageRelease(img);
        if (ctx) CGContextRelease(ctx);
        CGColorSpaceRelease(cs);
    }
    free(px);
    NSMutableArray *qa = [NSMutableArray array];
    for (int k = 0; k < 4; k++) {
        double n = (double)((w / 2 + (k & 1) * (w & 1)) * (h / 2 + (k >> 1) * (h & 1)));
        [qa addObject:@[@(round(q[k][0] / n * 100) / 100), @(round(q[k][1] / n * 100) / 100),
                        @(round(q[k][2] / n * 100) / 100), @(round(q[k][3] / n * 100) / 100)]];
    }
    return @{@"checksum": [NSString stringWithFormat:@"%016llx", (unsigned long long)fnv], @"exact_expected": @(exact),
             @"exact_why": why, @"quadrant_mean_rgba": qa, @"quadrant_tolerance": @(exact ? 0 : 3.0),
             @"readback_size": [NSString stringWithFormat:@"%lux%lu", (unsigned long)w, (unsigned long)h]};
}


// ---------------------------------------------------------------------------------------------------------------
// Heavy scenes' shaders. Common part: compiled into each heavy library (and printed once by --print-msl).

static const char *kMSLHeavyCommon = R"MSL(
#include <metal_stdlib>
using namespace metal;

struct FsqOut { float4 pos [[position]]; float2 uv; };
constant float2 kFsqTri[3] = { float2(-1.0, -1.0), float2(3.0, -1.0), float2(-1.0, 3.0) };

// One triangle covering the target. uv (0,0) is the top left.
vertex FsqOut fsq_vs(uint vid [[vertex_id]]) {
    float2 p = kFsqTri[vid];
    FsqOut o;
    o.pos = float4(p, 0.0, 1.0);
    o.uv = float2(p.x * 0.5 + 0.5, 0.5 - p.y * 0.5);
    return o;
}

static inline uint hb_hash(uint x) {
    x ^= x >> 16; x *= 0x7feb352du; x ^= x >> 15; x *= 0x846ca68bu; x ^= x >> 16;
    return x;
}
static inline float hb_rand(uint x) { return float(hb_hash(x) >> 8) * (1.0 / 16777216.0); }
static inline float3 hb_rand3(uint x) { return float3(hb_rand(x * 3u), hb_rand(x * 3u + 1u), hb_rand(x * 3u + 2u)); }
static inline float3 hb_hsv(float h, float s, float v) {
    float3 k = fract(float3(h) + float3(1.0, 2.0 / 3.0, 1.0 / 3.0)) * 6.0 - 3.0;
    return v * mix(float3(1.0), saturate(abs(k) - 1.0), s);
}
static inline float3 hb_aces(float3 x) { return saturate((x * (2.51 * x + 0.03)) / (x * (2.43 * x + 0.59) + 0.14)); }
static inline float3 hb_srgb(float3 c) {
    c = saturate(c);
    return select(1.055 * pow(c, float3(1.0 / 2.4)) - 0.055, c * 12.92, c <= float3(0.0031308));
}
static inline float hb_luma(float3 c) { return dot(c, float3(0.2126, 0.7152, 0.0722)); }

constexpr sampler kLinClamp(coord::normalized, filter::linear, address::clamp_to_edge);

// Tone mapping of an HDR target (plus bloom) into the BGRA8 output: k = exposure, bloom strength, vignette, dither.
struct ToneU { float4 k; };
fragment float4 tonemap_fs(FsqOut in [[stage_in]], constant ToneU &u [[buffer(0)]],
                           texture2d<float> hdr [[texture(0)]], texture2d<float> bloom [[texture(1)]]) {
    float3 c = hdr.sample(kLinClamp, in.uv).rgb;
    if (u.k.y > 0.0) c += bloom.sample(kLinClamp, in.uv).rgb * u.k.y;
    c = hb_aces(c * u.k.x);
    float2 d = in.uv - 0.5;
    c *= 1.0 - u.k.z * smoothstep(0.2, 0.8, dot(d, d) * 2.0);
    float3 o = hb_srgb(c);
    uint2 px = uint2(in.pos.xy);
    o += (hb_rand(px.x * 7919u + px.y * 104729u) - 0.5) * u.k.w / 255.0;
    return float4(o, 1.0);
}
)MSL";

// raymarch: a signed-distance-field scene, repeated primitives, soft shadows, AO and reflections; all fragment ALU.
static const char *kMSLRay = R"MSL(
struct RayU { float4 eye; float4 fwd; float4 right; float4 up; float4 res; uint4 cfg; float4 time; };
// cfg: march steps, shadow steps, AO samples, bounces (1 + reflections)
struct RmHit { float d; int mat; };

constant float3 kRmAlbedo[4] = { float3(0.55, 0.55, 0.5), float3(0.9, 0.25, 0.2), float3(0.2, 0.55, 0.9),
                                 float3(0.95, 0.75, 0.25) };
constant float3 kRmTet[4] = { float3(1.0, -1.0, -1.0), float3(-1.0, -1.0, 1.0), float3(-1.0, 1.0, -1.0),
                              float3(1.0, 1.0, 1.0) };

static float rm_box(float3 p, float3 b) {
    float3 q = abs(p) - b;
    return length(max(q, 0.0)) + min(max(q.x, max(q.y, q.z)), 0.0);
}
static float rm_torus(float3 p, float2 t) { float2 q = float2(length(p.xz) - t.x, p.y); return length(q) - t.y; }
static float rm_smin(float a, float b, float k) {
    float h = clamp(0.5 + 0.5 * (b - a) / k, 0.0, 1.0);
    return mix(b, a, h) - k * h * (1.0 - h);
}
static float2 rm_rot(float2 p, float a) { float c = cos(a), s = sin(a); return float2x2(c, s, -s, c) * p; }

static RmHit rm_map(float3 p, float t) {
    RmHit h; h.d = p.y; h.mat = 0;
    float2 cell = floor(p.xz * 0.25 + 0.5);
    float3 q = p; q.xz = p.xz - cell * 4.0;
    uint id = uint(int(cell.x) + 1000) * 2003u + uint(int(cell.y) + 1000);
    float k = hb_rand(id);
    float3 c = q - float3(0.0, 1.1 + 0.3 * sin(t * 1.3 + k * 6.2831), 0.0);
    float d; int m;
    if (k < 0.33) {
        d = length(c) - 0.9; m = 1;
    } else if (k < 0.66) {
        float3 r = c; r.xz = rm_rot(r.xz, t * 0.5 + k * 3.0); r.xy = rm_rot(r.xy, t * 0.3);
        d = rm_box(r, float3(0.65)) - 0.12; m = 2;
    } else {
        float3 r = c; r.yz = rm_rot(r.yz, t * 0.7 + k);
        d = rm_torus(r, float2(0.75, 0.22)); m = 3;
    }
    d = rm_smin(d, length(q - float3(1.3, 0.25, 1.3)) - 0.3, 0.35);
    if (d < h.d) { h.d = d; h.mat = m; }
    return h;
}
static float3 rm_normal(float3 p, float t) {
    float3 n = float3(0.0);
    for (int i = 0; i < 4; i++) n += kRmTet[i] * rm_map(p + kRmTet[i] * 0.0015, t).d;
    return normalize(n);
}
static bool rm_march(float3 ro, float3 rd, uint steps, float t, thread float &dist, thread int &mat) {
    float s = 0.01;
    for (uint i = 0; i < steps; i++) {
        RmHit h = rm_map(ro + rd * s, t);
        if (abs(h.d) < 0.0006 * s) { dist = s; mat = h.mat; return true; }
        s += h.d * 0.85;
        if (s > 90.0) break;
    }
    dist = s; mat = -1;
    return false;
}
static float rm_shadow(float3 ro, float3 rd, uint steps, float t) {
    float res = 1.0, s = 0.03;
    for (uint i = 0; i < steps; i++) {
        float h = rm_map(ro + rd * s, t).d;
        res = min(res, 10.0 * h / s);
        s += clamp(h, 0.03, 0.6);
        if (res < 0.003 || s > 25.0) break;
    }
    return smoothstep(0.0, 1.0, clamp(res, 0.0, 1.0));
}
static float rm_ao(float3 p, float3 n, uint samples, float t) {
    float occ = 0.0, sca = 1.0;
    for (uint i = 0; i < samples; i++) {
        float hr = 0.02 + 0.13 * float(i);
        occ += (hr - rm_map(p + n * hr, t).d) * sca;
        sca *= 0.9;
        if (occ > 0.4) break;
    }
    return clamp(1.0 - 2.5 * occ, 0.0, 1.0);
}
static float3 rm_sky(float3 rd, float3 sun) {
    float3 c = mix(float3(0.75, 0.82, 0.95), float3(0.18, 0.32, 0.62), pow(saturate(rd.y), 0.6));
    return c + float3(1.0, 0.85, 0.6) * pow(saturate(dot(rd, sun)), 300.0) * 6.0;
}
fragment float4 ray_fs(FsqOut in [[stage_in]], constant RayU &u [[buffer(0)]]) {
    float2 ndc = float2(in.uv.x * 2.0 - 1.0, 1.0 - in.uv.y * 2.0);
    ndc.x *= u.res.x * u.res.w;
    float t = u.time.x;
    float3 sun = normalize(float3(0.55, 0.6, 0.35));
    float3 ro = u.eye.xyz;
    float3 rd = normalize(u.fwd.xyz * 1.7 + u.right.xyz * ndc.x + u.up.xyz * ndc.y);
    float3 col = float3(0.0), thr = float3(1.0);
    for (uint b = 0; b < u.cfg.w; b++) {
        float d; int m;
        if (!rm_march(ro, rd, u.cfg.x, t, d, m)) { col += thr * rm_sky(rd, sun); break; }
        float3 p = ro + rd * d;
        float3 n = rm_normal(p, t);
        float3 alb = kRmAlbedo[m];
        if (m == 0) {
            float2 g = floor(p.xz);
            bool odd = ((int(g.x) + int(g.y)) & 1) != 0;
            alb = odd ? float3(0.75) : float3(0.25);
        }
        float sh = rm_shadow(p + n * 0.02, sun, u.cfg.y, t);
        float ao = rm_ao(p, n, u.cfg.z, t);
        float3 hv = normalize(sun - rd);
        float dif = saturate(dot(n, sun)) * sh;
        float spe = pow(saturate(dot(n, hv)), 64.0) * dif;
        float fre = pow(1.0 - saturate(dot(n, -rd)), 5.0);
        float3 c = alb * (dif * float3(1.4, 1.25, 1.05) + ao * float3(0.22, 0.27, 0.35)) + spe * 2.0;
        c = mix(c, rm_sky(rd, sun), 1.0 - exp(-0.0006 * d * d));
        float refl = (m == 0) ? 0.12 + 0.3 * fre : 0.25 + 0.6 * fre;
        col += thr * c * (1.0 - refl);
        thr *= refl * mix(float3(1.0), alb, 0.5);
        if (max(thr.x, max(thr.y, thr.z)) < 0.02) break;
        ro = p + n * 0.02;
        rd = reflect(rd, n);
    }
    return float4(hb_srgb(hb_aces(col)), 1.0);
}
)MSL";

// deferred and msaa: instanced spheres and boxes on a ground plane, a shadow map, point lights, bloom.
static const char *kMSLDef = R"MSL(
struct SceneU {
    float4x4 viewProj; float4x4 invViewProj; float4x4 lightViewProj;
    float4 eye; float4 sunDir; float4 sunColor; float4 res;   // res: w, h, 1/w, 1/h
    uint4 cfg;     // point lights, grid, shadow map size, PCF radius
    float4 time;   // t, shadow bias, ambient, -
};
struct ObjU { uint4 k; };   // k.x: first grid cell (cells step by 2), k.y: kind (0 sphere, 1 box, 2 ground)
struct PointLight { float4 posRadius; float4 color; };
struct DVIn { float3 pos [[attribute(0)]]; float3 nrm [[attribute(1)]]; };
struct DVOut { float4 pos [[position]]; float3 wpos; float3 nrm; float3 albedo; float2 rm; uint layer [[flat]]; };
struct ShOut { float4 pos [[position]]; };
struct GBufOut { float4 albedo [[color(0)]]; float4 normal [[color(1)]]; };
struct Inst { float4x4 m; float3 albedo; float2 rm; uint layer; };

static Inst def_instance(uint cell, uint kind, uint grid, float t) {
    Inst o;
    if (kind == 2u) {
        o.m = float4x4(1.0); o.albedo = float3(0.8); o.rm = float2(0.85, 0.0); o.layer = 3u;
        return o;
    }
    uint gx = cell % grid, gz = cell / grid;
    float3 h = hb_rand3(cell * 7u + kind * 13u + 1u);
    float s = 0.55 + 0.45 * h.x;
    float a = t * (0.2 + h.y) + h.z * 6.2831;
    float ca = cos(a), sa = sin(a);
    float half_ = float(grid) * 0.5;
    float3 tr = float3((float(gx) - half_ + 0.5) * 3.0, s + 0.35 * (0.5 + 0.5 * sin(t * 1.7 + h.x * 6.2831)),
                       (float(gz) - half_ + 0.5) * 3.0);
    o.m = float4x4(float4(ca * s, 0.0, -sa * s, 0.0), float4(0.0, s, 0.0, 0.0), float4(sa * s, 0.0, ca * s, 0.0),
                   float4(tr, 1.0));
    o.albedo = hb_hsv(h.y, 0.55, 0.9);
    o.rm = float2(0.2 + 0.7 * h.z, h.x > 0.7 ? 1.0 : 0.0);
    o.layer = hb_hash(cell + 77u) % 3u;
    return o;
}

vertex DVOut gbuf_vs(DVIn v [[stage_in]], uint iid [[instance_id]], constant SceneU &u [[buffer(1)]],
                     constant ObjU &o [[buffer(2)]]) {
    Inst in = def_instance(o.k.x + 2u * iid, o.k.y, u.cfg.y, u.time.x);
    float4 w = in.m * float4(v.pos, 1.0);
    DVOut r;
    r.pos = u.viewProj * w;
    r.wpos = w.xyz;
    r.nrm = normalize((in.m * float4(v.nrm, 0.0)).xyz);
    r.albedo = in.albedo; r.rm = in.rm; r.layer = in.layer;
    return r;
}
vertex ShOut shadow_vs(DVIn v [[stage_in]], uint iid [[instance_id]], constant SceneU &u [[buffer(1)]],
                       constant ObjU &o [[buffer(2)]]) {
    Inst in = def_instance(o.k.x + 2u * iid, o.k.y, u.cfg.y, u.time.x);
    ShOut r; r.pos = u.lightViewProj * (in.m * float4(v.pos, 1.0));
    return r;
}

// Material: tri-planar detail from a texture array; the ground gets a derivative-filtered checker.
static GBufOut def_material(DVOut in, texture2d_array<float> detail, sampler s) {
    float3 n = normalize(in.nrm);
    float3 an = abs(n);
    float2 uv = (an.y > an.x && an.y > an.z) ? in.wpos.xz : ((an.x > an.z) ? in.wpos.zy : in.wpos.xy);
    float2 p = in.wpos.xz * 0.5;
    float2 w = fwidth(p) + 1e-4;
    float3 alb = in.albedo * (0.55 + 0.45 * detail.sample(s, uv * 0.5, in.layer).rgb);
    if (in.layer == 3u) {
        float2 i = 2.0 * (abs(fract((p - 0.5 * w) * 0.5) - 0.5) - abs(fract((p + 0.5 * w) * 0.5) - 0.5)) / w;
        float chk = 0.5 - 0.5 * i.x * i.y;
        alb = mix(float3(0.18), float3(0.7), chk) * (0.7 + 0.3 * detail.sample(s, uv * 0.125, 3u).rgb);
    }
    GBufOut o;
    o.albedo = float4(alb, in.rm.x);
    o.normal = float4(n, in.rm.y);
    return o;
}
fragment GBufOut gbuf_fs(DVOut in [[stage_in]], texture2d_array<float> detail [[texture(0)]], sampler s [[sampler(0)]]) {
    return def_material(in, detail, s);
}

static float3 def_brdf(float3 n, float3 v, float3 l, float3 alb, float rough, float metal) {
    float3 h = normalize(l + v);
    float nl = saturate(dot(n, l)), nv = max(dot(n, v), 1e-3), nh = saturate(dot(n, h)), vh = saturate(dot(v, h));
    float a = rough * rough, a2 = a * a;
    float dd = nh * nh * (a2 - 1.0) + 1.0;
    float D = a2 / (M_PI_F * dd * dd + 1e-5);
    float k = (rough + 1.0) * (rough + 1.0) * 0.125;
    float G = (nv / (nv * (1.0 - k) + k)) * (nl / (nl * (1.0 - k) + k));
    float3 f0 = mix(float3(0.04), alb, metal);
    float3 F = f0 + (1.0 - f0) * pow(1.0 - vh, 5.0);
    float3 kd = (1.0 - F) * (1.0 - metal);
    return (kd * alb / M_PI_F + D * G * F / (4.0 * nv * nl + 1e-4)) * nl;
}
static float def_shadow(depth2d<float> sm, sampler cs, float4x4 lvp, float3 p, float3 n, float texel, int r, float bias) {
    float4 lp = lvp * float4(p + n * 0.04, 1.0);
    float3 lc = lp.xyz / lp.w;
    float2 suv = float2(lc.x * 0.5 + 0.5, 0.5 - lc.y * 0.5);
    if (any(suv < 0.0) || any(suv > 1.0) || lc.z > 1.0) return 1.0;
    float sum = 0.0;
    int taps = 0;
    for (int y = -r; y <= r; y++)
        for (int x = -r; x <= r; x++) {
            sum += sm.sample_compare(cs, suv + float2(x, y) * texel, lc.z - bias);
            taps++;
        }
    return sum / float(taps);
}
static float3 def_shade(float3 p, float3 n, float4 albedoRough, float metal, constant SceneU &u,
                        device const PointLight *lights, depth2d<float> sm, sampler cs, texturecube<float> env, sampler es) {
    float3 v = normalize(u.eye.xyz - p);
    float3 alb = albedoRough.rgb;
    float rough = clamp(albedoRough.a, 0.05, 1.0);
    float3 f0 = mix(float3(0.04), alb, metal);
    float3 col = env.sample(es, n).rgb * alb * u.time.z;
    col += env.sample(es, reflect(-v, n), level(rough * 6.0)).rgb * f0 * u.time.z;
    float sh = def_shadow(sm, cs, u.lightViewProj, p, n, 1.0 / float(u.cfg.z), int(u.cfg.w), u.time.y);
    col += def_brdf(n, v, u.sunDir.xyz, alb, rough, metal) * u.sunColor.rgb * sh;
    for (uint i = 0; i < u.cfg.x; i++) {
        float3 L = lights[i].posRadius.xyz - p;
        float d2 = dot(L, L), r2 = lights[i].posRadius.w * lights[i].posRadius.w;
        if (d2 >= r2) continue;
        float att = 1.0 - d2 / r2;
        att *= att;
        col += def_brdf(n, v, L * rsqrt(d2), alb, rough, metal) * lights[i].color.rgb * att;
    }
    return col;
}

fragment float4 light_fs(FsqOut in [[stage_in]], constant SceneU &u [[buffer(0)]],
                         device const PointLight *lights [[buffer(1)]], texture2d<float> gAlb [[texture(0)]],
                         texture2d<float> gNrm [[texture(1)]], depth2d<float> gDepth [[texture(2)]],
                         depth2d<float> sm [[texture(3)]], texturecube<float> env [[texture(4)]],
                         sampler cs [[sampler(0)]], sampler es [[sampler(1)]]) {
    uint2 px = uint2(in.pos.xy);
    float z = gDepth.read(px);
#ifdef GPB_DEBUG_SKY_DEPTH
    return float4(z, z >= 1.0 ? 1.0 : 0.0, isnan(z) ? 1.0 : 0.0, 1.0);
#endif
    float2 ndc = float2(in.pos.x * u.res.z * 2.0 - 1.0, 1.0 - in.pos.y * u.res.w * 2.0);
    float4 wp = u.invViewProj * float4(ndc, z, 1.0);
    float3 p = wp.xyz / wp.w;
    if (z >= 1.0) return float4(env.sample(es, normalize(p - u.eye.xyz)).rgb, 1.0);
    float4 a = gAlb.read(px);
    float4 nn = gNrm.read(px);
    return float4(def_shade(p, normalize(nn.xyz), a, nn.w, u, lights, sm, cs, env, es), 1.0);
}
fragment float4 fwd_fs(DVOut in [[stage_in]], constant SceneU &u [[buffer(0)]], device const PointLight *lights [[buffer(1)]],
                       texture2d_array<float> detail [[texture(0)]], depth2d<float> sm [[texture(3)]],
                       texturecube<float> env [[texture(4)]], sampler cs [[sampler(0)]], sampler es [[sampler(1)]],
                       sampler ds [[sampler(2)]]) {
    GBufOut g = def_material(in, detail, ds);
    return float4(def_shade(in.wpos, g.normal.xyz, g.albedo, g.normal.w, u, lights, sm, cs, env, es), 1.0);
}

kernel void lights_cs(device PointLight *lights [[buffer(0)]], constant SceneU &u [[buffer(1)]],
                      uint i [[thread_position_in_grid]]) {
    if (i >= u.cfg.x) return;
    float3 h = hb_rand3(i * 31u + 5u);
    float extent = float(u.cfg.y) * 1.5;
    float ang = u.time.x * (0.15 + 0.5 * h.x) * (h.y > 0.5 ? 1.0 : -1.0) + h.z * 6.2831;
    float rad = extent * sqrt(hb_rand(i * 31u + 9u));
    lights[i].posRadius = float4(cos(ang) * rad, 0.4 + 2.2 * h.x, sin(ang) * rad, 3.0 + 5.0 * h.y);
    lights[i].color = float4(hb_hsv(h.z, 0.75, 1.0) * (1.5 + 2.5 * h.x), 1.0);
}

// Bloom: 13-tap downsample (bright pass on the first), 9-tap separable blur, tent upsample (added by blending).
struct BloomU { float4 texel; uint4 mode; };   // texel: 1/src w, 1/src h, threshold or scatter, knee; mode: bright, vertical
constant float2 kDown13[13] = { float2(-2.0, 2.0), float2(0.0, 2.0), float2(2.0, 2.0), float2(-2.0, 0.0), float2(0.0, 0.0),
                                float2(2.0, 0.0), float2(-2.0, -2.0), float2(0.0, -2.0), float2(2.0, -2.0), float2(-1.0, 1.0),
                                float2(1.0, 1.0), float2(-1.0, -1.0), float2(1.0, -1.0) };
constant float kDown13W[13] = { 0.03125, 0.0625, 0.03125, 0.0625, 0.125, 0.0625, 0.03125, 0.0625, 0.03125,
                                0.125, 0.125, 0.125, 0.125 };
constant float kGauss[5] = { 0.227027, 0.1945946, 0.1216216, 0.054054, 0.016216 };

fragment float4 bloom_down_fs(FsqOut in [[stage_in]], constant BloomU &u [[buffer(0)]], texture2d<float> src [[texture(0)]]) {
    float3 c = float3(0.0);
    for (int i = 0; i < 13; i++) c += src.sample(kLinClamp, in.uv + kDown13[i] * u.texel.xy).rgb * kDown13W[i];
    if (u.mode.x != 0u) {
        float l = hb_luma(c);
        float soft = clamp(l - u.texel.z + u.texel.w, 0.0, 2.0 * u.texel.w);
        soft = soft * soft / (4.0 * u.texel.w + 1e-4);
        c *= max(soft, l - u.texel.z) / max(l, 1e-4);
    }
    return float4(c, 1.0);
}
fragment float4 bloom_blur_fs(FsqOut in [[stage_in]], constant BloomU &u [[buffer(0)]], texture2d<float> src [[texture(0)]]) {
    float2 dir = u.mode.y == 0u ? float2(u.texel.x, 0.0) : float2(0.0, u.texel.y);
    float3 c = src.sample(kLinClamp, in.uv).rgb * kGauss[0];
    for (int i = 1; i < 5; i++) {
        c += src.sample(kLinClamp, in.uv + dir * float(i)).rgb * kGauss[i];
        c += src.sample(kLinClamp, in.uv - dir * float(i)).rgb * kGauss[i];
    }
    return float4(c, 1.0);
}
fragment float4 bloom_up_fs(FsqOut in [[stage_in]], constant BloomU &u [[buffer(0)]], texture2d<float> src [[texture(0)]]) {
    float3 c = float3(0.0);
    for (int y = -1; y <= 1; y++)
        for (int x = -1; x <= 1; x++)
            c += src.sample(kLinClamp, in.uv + float2(x, y) * u.texel.xy).rgb * (float((2 - abs(x)) * (2 - abs(y))) / 16.0);
    return float4(c * u.texel.z, 1.0);
}
)MSL";

// particles: a compute pass integrates position/velocity buffers, then additive point sprites into an HDR target.
static const char *kMSLPart = R"MSL(
struct PartU { float4x4 viewProj; float4 eye; float4 res; uint4 cfg; float4 sim; };   // cfg: count, sprite px, frame
constant float4 kAttractors[4] = { float4(3.0, 0.0, 0.0, 4.0), float4(-3.0, 1.0, 1.0, 3.0), float4(0.0, -2.0, -3.0, 5.0),
                                   float4(0.0, 3.0, 2.0, 2.5) };

static void part_spawn(uint i, uint frame, thread float4 &p, thread float4 &v) {
    float3 h = hb_rand3(i * 2654435761u ^ (frame * 40503u));
    float th = h.x * 6.2831, ph = acos(2.0 * h.y - 1.0);
    float3 d = float3(sin(ph) * cos(th), cos(ph), sin(ph) * sin(th));
    p = float4(d * (0.5 + 5.5 * h.z), 2.0 + 6.0 * hb_rand(i ^ (frame * 7919u)));
    v = float4(cross(d, float3(0.0, 1.0, 0.0)) * 1.5, 0.0);
}
kernel void part_init_cs(device float4 *pos [[buffer(0)]], device float4 *vel [[buffer(1)]], constant PartU &u [[buffer(2)]],
                         uint i [[thread_position_in_grid]]) {
    if (i >= u.cfg.x) return;
    float4 p, v;
    part_spawn(i, 0u, p, v);
    pos[i] = p; vel[i] = v;
}
kernel void part_update_cs(device float4 *pos [[buffer(0)]], device float4 *vel [[buffer(1)]], constant PartU &u [[buffer(2)]],
                           uint i [[thread_position_in_grid]]) {
    if (i >= u.cfg.x) return;
    float4 p = pos[i], v = vel[i];
    float dt = u.sim.x, t = u.sim.y;
    float3 acc = float3(0.0, -0.3, 0.0);
    for (int k = 0; k < 4; k++) {
        float3 c = kAttractors[k].xyz * (1.0 + 0.3 * sin(t * (0.5 + 0.2 * float(k))));
        float3 d = c - p.xyz;
        float r2 = dot(d, d) + 0.25;
        acc += d * (kAttractors[k].w * rsqrt(r2) / r2);
    }
    acc += float3(sin(p.y * 1.7 + t), sin(p.z * 1.3 + t * 1.1), sin(p.x * 1.9 - t * 0.9)) * 0.8;
    v.xyz = (v.xyz + acc * dt) * 0.996;
    p.xyz += v.xyz * dt;
    p.w -= dt;
    bool dead = p.w <= 0.0 || dot(p.xyz, p.xyz) > 400.0 || any(isnan(p.xyz));
    if (dead) part_spawn(i, u.cfg.z + 1u, p, v);
    pos[i] = p; vel[i] = v;
}
struct PartV { float4 pos [[position]]; float size [[point_size]]; float4 col; };
vertex PartV part_vs(uint vid [[vertex_id]], device const float4 *pos [[buffer(0)]], device const float4 *vel [[buffer(1)]],
                     constant PartU &u [[buffer(2)]]) {
    float4 p = pos[vid], v = vel[vid];
    PartV o;
    o.pos = u.viewProj * float4(p.xyz, 1.0);
    float3 c = mix(float3(0.15, 0.35, 1.0), float3(1.0, 0.45, 0.1), smoothstep(0.5, 4.0, length(v.xyz)));
    float fade = smoothstep(0.0, 0.8, p.w);
    o.col = float4(c * 0.035 * fade, fade);
    o.size = float(u.cfg.y);
    return o;
}
fragment float4 part_fs(PartV in [[stage_in]], float2 pc [[point_coord]]) {
    float2 d = pc * 2.0 - 1.0;
    float r2 = dot(d, d);
    if (r2 > 1.0) discard_fragment();
    float a = 1.0 - r2;
    a *= a;
    return float4(in.col.rgb * a, a * in.col.a * 0.05);
}
)MSL";

// ---------------------------------------------------------------------------------------------------------------
// Run options beyond the baseline ones, the presenter's state

static NSString *gMode = @"offscreen";
static BOOL gPresented, gSync = YES, gSecondsSet, gAbort, gMetallibMode;
static double gWinW = 1280, gWinH = 800, gHeavySeconds = 10.0, gMixSeconds = 20.0;
static const double kStallSeconds = 10.0;  // no command buffer completing for this long: the GPU is stuck
static NSArray<NSNumber *> *gSteps, *gLights, *gShadow, *gParticles, *gSamples;
static NSUInteger gGrid = 24, gSprite = 4;
// --debug-sky-depth (hidden, #124): light_fs writes (z, z >= 1, isnan(z)) of the G-buffer depth instead of shading;
// the deferred variant is tagged "+skydepth", so its checksum and dump never stand in for the normal scene.
static BOOL gDebugSkyDepth;
static NSMutableDictionary *gLibs, *gLibMs;

static NSWindow *gWin;
static CAMetalLayer *gML;
static double gHz, gPeriod;
static NSDictionary *gPresInfo;
enum { DLCAP = 1 << 18 };
static double *gDLT;  // display-link vsync times (host seconds), the fallback when presentedTime stays 0
static atomic_long gDLN;
static CVDisplayLinkRef gDL;
static mach_timebase_info_data_t gTB;

static void pump(double seconds) {
    double end = now() + seconds;
    do {
        NSEvent *ev;
        while ((ev = [NSApp nextEventMatchingMask:NSEventMaskAny untilDate:nil inMode:NSDefaultRunLoopMode dequeue:YES]))
            [NSApp sendEvent:ev];
        if (seconds > 0) [[NSRunLoop currentRunLoop] runUntilDate:[NSDate dateWithTimeIntervalSinceNow:0.01]];
    } while (now() < end);
}

// ---------------------------------------------------------------------------------------------------------------
// A scene variant: what it renders per frame, into the presenter's drawable (out) or its own target (out == nil).
// The readback renders `settle` frames (numbers 0..settle-1, after `reset`) into the own target; settle 0 in
// offscreen mode reads the last measured frame (the baseline scenes: every frame is the same).

typedef void (^EncodeTo)(id<MTLCommandBuffer> cb, id<MTLTexture> out, uint32_t frame);

@interface Bench : NSObject
@property(copy) NSString *scene, *variant, *unit, *why;
@property(copy) NSDictionary *params;
@property(copy) EncodeTo encode;
@property(copy) void (^reset)(id<MTLCommandBuffer> cb);
@property uint32_t settle;
@property(strong) id<MTLTexture> target, readTex;
@property BOOL exact;
@property double work;
@property(strong) NSMutableDictionary *extra;
@property(copy) NSDictionary *early;
@end
@implementation Bench
@end

static Bench *bench(NSString *scene, NSString *variant, NSDictionary *params) {
    Bench *b = [Bench new];
    b.scene = scene; b.variant = variant; b.params = params; b.extra = [NSMutableDictionary dictionary];
    b.unit = @"Mpixel/s"; b.why = @"";
    return b;
}
static NSString *errs(NSString *what, NSError *e) {
    return [NSString stringWithFormat:@"%@: %@", what, e.localizedDescription ?: @"nil"];
}
static Bench *bench_fail(Bench *b, NSString *what) {
    atomic_fetch_add(&gTotalErrors, 1);
    if (what.length > 1200) what = [[what substringToIndex:1200] stringByAppendingString:@" ..."];
    b.early = @{@"scene": b.scene, @"variant": b.variant, @"params": b.params, @"error": what};
    return b;
}
static Bench *bench_skip(Bench *b, NSString *why, BOOL unsupported) {
    NSMutableDictionary *d = [@{@"scene": b.scene, @"variant": b.variant, @"params": b.params, @"skipped": why} mutableCopy];
    if (unsupported) d[@"unsupported"] = @YES;
    b.early = d;
    return b;
}

// ---------------------------------------------------------------------------------------------------------------
// The measured loop: warm-up, then `seconds` of frames, --frames-in-flight command buffers outstanding. Presented:
// one drawable per frame (no drawable: frame skipped; none for 3 s: scene stopped). A command buffer error stops the
// scene (not the run); no completion for kStallSeconds stops the run.

typedef struct {
    long frames, errors, warm_frames, gpu_zero, no_drawable, size_mismatch;
    double elapsed, start;
    double *enc, *gpu, *done, *pres, *dwait;
    BOOL stalled;
    NSString *firstError, *stopped;
} LoopOut;

static LoopOut run_bench(Bench *b, double warm, double seconds) {
    enum { CAP = 1 << 20 };
    LoopOut o = {0};
    o.enc = calloc(CAP, sizeof(double)); o.gpu = calloc(CAP, sizeof(double)); o.done = calloc(CAP, sizeof(double));
    o.pres = calloc(CAP, sizeof(double)); o.dwait = calloc(CAP, sizeof(double));
    double *gpu = o.gpu, *done = o.done, *pres = o.pres;
    __block atomic_long errors = 0;
    __block NSString *firstError = nil;
    dispatch_semaphore_t sem = dispatch_semaphore_create((long)gFIF);
    EncodeTo enc = b.encode;
    NSUInteger W = gW, H = gH;
    double t0 = now(), tStart = t0 + warm, tEnd = tStart + seconds, nilSince = 0;
    long n = 0, warmN = 0;
    uint32_t frame = 0;
    NSString *stopped = nil;
    dispatch_time_t (^deadline)(void) = ^{ return dispatch_time(DISPATCH_TIME_NOW, (int64_t)(kStallSeconds * NSEC_PER_SEC)); };
    for (;;) {
        if (now() >= tEnd || n >= CAP) break;
        if (atomic_load(&errors)) { stopped = @"command buffer error: scene stopped"; break; }
        if (gPresented) {
            pump(0);
            if (!gWin.visible) { stopped = @"window no longer visible: scene stopped"; break; }
        }
        if (dispatch_semaphore_wait(sem, deadline())) { o.stalled = YES; break; }
        BOOL skipped = NO;
        @autoreleasepool {
            double a = now(), dw = 0;
            id<CAMetalDrawable> dr = nil;
            id<MTLTexture> out = nil;
            if (gPresented) {
                dr = [gML nextDrawable];
                double a2 = now();
                dw = (a2 - a) * 1e3; a = a2;
                if (!dr) {
                    o.no_drawable++; skipped = YES;
                    if (nilSince == 0) nilSince = a;
                } else {
                    nilSince = 0;
                    out = dr.texture;
                    if (out.width != W || out.height != H) {
                        o.size_mismatch++; skipped = YES;
                        gML.drawableSize = CGSizeMake(W, H);
                    }
                }
            }
            if (!skipped) {
                long slot = a >= tStart ? n++ : -1;
                if (slot < 0) warmN++;
                id<MTLCommandBuffer> cb = [gQ commandBuffer];
                enc(cb, out, frame++);
                if (dr) {
                    if (slot >= 0) [dr addPresentedHandler:^(id<MTLDrawable> d) { pres[slot] = d.presentedTime; }];
                    [cb presentDrawable:dr];
                }
                [cb addCompletedHandler:^(id<MTLCommandBuffer> c) {
                    if (c.status == MTLCommandBufferStatusError || c.error) {
                        if (atomic_fetch_add(&errors, 1) == 0)
                            firstError = [NSString stringWithFormat:@"status %ld: %@", (long)c.status,
                                          c.error.localizedDescription ?: @"(no error object)"];
                    }
                    if (slot >= 0) { gpu[slot] = (c.GPUEndTime - c.GPUStartTime) * 1e3; done[slot] = now(); }
                    dispatch_semaphore_signal(sem);
                }];
                [cb commit];
                if (slot >= 0) { o.enc[slot] = (now() - a) * 1e3; o.dwait[slot] = dw; }
            }
        }
        if (skipped) {
            dispatch_semaphore_signal(sem);
            if (nilSince > 0 && now() - nilSince > 3.0) { stopped = @"no drawable for 3 s: scene stopped"; break; }
        }
    }
    NSUInteger got = 0;
    for (; got < gFIF && !o.stalled; got++)
        if (dispatch_semaphore_wait(sem, deadline())) o.stalled = YES;
    if (!o.stalled) for (NSUInteger i = 0; i < gFIF; i++) dispatch_semaphore_signal(sem);  // a semaphore is released at its start value
    if (o.stalled) {
        (void)CFBridgingRetain(sem);  // outstanding handlers still signal it: never released
        (void)CFBridgingRetain(b);
        stopped = [NSString stringWithFormat:@"no command buffer completed within %.0f s: run stopped", kStallSeconds];
        gAbort = YES;
        atomic_fetch_add(&gTotalErrors, 1);
    }
    if (gPresented) pump(0.15);  // presented handlers of the last frames
    double last = tStart;
    for (long i = 0; i < n; i++) { if (done[i] > last) last = done[i]; if (gpu[i] <= 0) o.gpu_zero++; }
    o.frames = n; o.warm_frames = warmN; o.elapsed = last - tStart; o.start = tStart; o.errors = errors;
    o.firstError = firstError; o.stopped = stopped;
    atomic_fetch_add(&gTotalErrors, errors);
    return o;
}

// Presented frames of a measured interval: presentedTime of each drawable, or (when every one is 0) the first
// display-link vsync at or after the frame's GPU completion.
static NSDictionary *present_stats(LoopOut *o) {
    long n = o->frames, m = 0;
    double *pt = malloc(sizeof(double) * (size_t)(n ? n : 1));
    for (long i = 0; i < n; i++) if (o->pres[i] > 0) pt[m++] = o->pres[i];
    NSString *src = @"MTLDrawable addPresentedHandler presentedTime";
    long nv = (long)atomic_load(&gDLN) - 1;
    if (nv > DLCAP) nv = DLCAP;
    if (m < 2) {
        m = 0;
        if (nv >= 2) {
            for (long i = 0; i < n; i++) {
                double d = o->done[i];
                if (d <= 0) continue;
                long lo = 0, hi = nv;
                while (lo < hi) { long mid = (lo + hi) / 2; if (gDLT[mid] < d) lo = mid + 1; else hi = mid; }
                if (lo < nv) pt[m++] = gDLT[lo];
            }
            src = @"display link: first vsync at or after GPU completion (estimate; presentedTime was 0)";
        } else {
            src = @"none: presentedTime was 0 and the display link gave no vsyncs (fps_completed only)";
        }
    }
    qsort(pt, (size_t)m, sizeof(double), cmpd);
    long u = 0;
    for (long i = 0; i < m; i++) if (u == 0 || pt[i] > pt[u - 1] + 1e-6) pt[u++] = pt[i];
    m = u;
    long iv = m > 1 ? m - 1 : 0, within = 0;
    double *ivl = malloc(sizeof(double) * (size_t)(iv ? iv : 1));
    for (long i = 0; i < iv; i++) { ivl[i] = (pt[i + 1] - pt[i]) * 1e3; if (ivl[i] <= gPeriod * 1.5e3) within++; }
    double span = m > 1 ? pt[m - 1] - pt[0] : 0;
    long vc = 0;
    double vf = 0, vl = 0;
    for (long i = 0; i < nv; i++) {
        double t = gDLT[i];
        if (t < o->start || t > o->start + o->elapsed) continue;
        if (!vc) vf = t;
        vl = t; vc++;
    }
    NSMutableDictionary *r = [gPresInfo mutableCopy];
    [r addEntriesFromDictionary:@{
        @"presented": @(m), @"fps_presented": @(span > 0 ? round((m - 1) / span * 100) / 100 : 0),
        @"fps_completed": @(o->elapsed > 0 ? round(n / o->elapsed * 100) / 100 : 0),
        @"interval_ms": dist(ivl, iv), @"within_one_period": @(iv ? round((double)within / iv * 10000) / 10000 : 0),
        @"within_rule": @"presented-time spacing <= 1.5 refresh periods", @"timing_source": src,
        @"vsync_hz_measured": @(vc > 1 && vl > vf ? round((vc - 1) / (vl - vf) * 100) / 100 : 0),
        @"no_drawable": @(o->no_drawable), @"size_mismatch": @(o->size_mismatch), @"drawable_wait_ms": dist(o->dwait, n),
    }];
    free(pt); free(ivl);
    return r;
}

static NSMutableDictionary *loop_result(Bench *b, LoopOut o) {
    double fps = o.elapsed > 0 ? (double)o.frames / o.elapsed : 0;
    NSDictionary *g = dist(o.gpu, o.frames), *e = dist(o.enc, o.frames);
    double gmed = [g[@"median"] doubleValue];
    NSMutableDictionary *r = [@{
        @"scene": b.scene, @"variant": b.variant, @"params": b.params,
        @"size": [NSString stringWithFormat:@"%lux%lu", (unsigned long)gW, (unsigned long)gH],
        @"frames": @(o.frames), @"warmup_frames": @(o.warm_frames), @"seconds": @(round(o.elapsed * 1000) / 1000),
        @"epoch_start": @(round(epoch(o.start) * 1000) / 1000), @"epoch_end": @(round(epoch(o.start + o.elapsed) * 1000) / 1000),
        @"fps": @(round(fps * 100) / 100), @"encode_ms": e, @"gpu_ms": g, @"gpu_time_zero": @(o.gpu_zero),
        @"cb_errors": @(o.errors), @"rate_unit": b.unit,
        @"rate": @(round(b.work * fps * 100) / 100),
        @"rate_from_gpu_median": @(gmed > 0 ? round(b.work / (gmed / 1e3) * 100) / 100 : 0),
    } mutableCopy];
    if (o.firstError) r[@"first_error"] = o.firstError;
    if (o.stopped) r[@"stopped"] = o.stopped;
    if (gPresented) r[@"present"] = present_stats(&o);
    if (!o.stalled) { free(o.enc); free(o.gpu); free(o.done); free(o.dwait); }  // pres stays: a late handler may write it
    return r;
}

static NSDictionary *bench_readback(Bench *b) {
    gDumpName = [[NSString stringWithFormat:@"%@-%@", b.scene, b.variant] stringByReplacingOccurrencesOfString:@"/" withString:@"_"];
    if (b.settle == 0 && !gPresented) return readback(b.readTex ?: b.target, b.exact, b.why);
    uint32_t k = b.settle ? b.settle : 1;
    id<MTLCommandBuffer> cb = nil;
    for (uint32_t i = 0; i < k; i++) {  // one command buffer per frame, as measured
        cb = [gQ commandBuffer];
        if (i == 0 && b.reset) b.reset(cb);
        b.encode(cb, nil, i);
        [cb commit];
    }
    [cb waitUntilCompleted];
    if (cb.status != MTLCommandBufferStatusCompleted) {
        atomic_fetch_add(&gTotalErrors, 1);
        return @{@"error": [NSString stringWithFormat:@"readback frames: command buffer status %ld %@", (long)cb.status,
                            cb.error.localizedDescription ?: @""]};
    }
    NSMutableDictionary *r = [readback(b.readTex ?: b.target, b.exact, b.why) mutableCopy];
    r[@"readback_frames"] = @(k);
    return r;
}

static NSDictionary *run_and_report(Bench *b, double warm, double seconds) {
    if (b.early) return b.early;
    if (gAbort) return @{@"scene": b.scene, @"variant": b.variant, @"params": b.params,
                         @"skipped": @"not run: an earlier scene stalled the GPU"};
    LoopOut o = run_bench(b, warm, seconds);
    BOOL stalled = o.stalled;
    NSMutableDictionary *r = loop_result(b, o);
    [r addEntriesFromDictionary:b.extra];
    if (!stalled) r[@"correctness"] = bench_readback(b);
    return r;
}

static NSString *pstr(NSDictionary *p) {
    NSMutableArray *a = [NSMutableArray array];
    for (NSString *k in [p.allKeys sortedArrayUsingSelector:@selector(compare:)]) [a addObject:[NSString stringWithFormat:@"%@=%@", k, p[k]]];
    return [a componentsJoinedByString:@" "];
}

static void summary(NSDictionary *r) {
    if (r[@"skipped"] || r[@"error"]) {
        printf("%-8s %-22s %s\n", [r[@"scene"] UTF8String], pstr(r[@"params"] ?: @{}).UTF8String,
               [[NSString stringWithFormat:@"%@ %@", r[@"skipped"] ? @"SKIPPED" : @"ERROR", r[@"skipped"] ?: r[@"error"]] UTF8String]);
        return;
    }
    NSDictionary *c = r[@"correctness"];
    printf("%-8s %-8s %s %8.2f fps %12.1f %-11s enc %.3f/%.3f ms gpu %.3f/%.3f ms err %ld crc %s%s\n",
           [r[@"scene"] UTF8String], [r[@"variant"] UTF8String], [r[@"size"] UTF8String], [r[@"fps"] doubleValue],
           [r[@"rate"] doubleValue], [r[@"rate_unit"] UTF8String],
           [r[@"encode_ms"][@"median"] doubleValue], [r[@"encode_ms"][@"p99"] doubleValue],
           [r[@"gpu_ms"][@"median"] doubleValue], [r[@"gpu_ms"][@"p99"] doubleValue], [r[@"cb_errors"] longValue],
           [c[@"checksum"] ?: c[@"error"] ?: @"-" UTF8String], [c[@"exact_expected"] boolValue] ? " (exact)" : "");
    if (r[@"stopped"]) printf("         stopped: %s\n", [r[@"stopped"] UTF8String]);
    NSDictionary *p = r[@"present"];
    if (p)
        printf("         %s sync=%s %s@%.0fHz: %d presented, %.2f fps presented, %.1f%% within one period, interval "
               "%.2f/%.2f ms, no drawable %ld, mismatch %ld [%s]\n",
               [p[@"mode"] UTF8String], [p[@"sync"] boolValue] ? "on" : "off", [p[@"drawable"] UTF8String],
               [p[@"refresh_hz"] doubleValue], [p[@"presented"] intValue], [p[@"fps_presented"] doubleValue],
               [p[@"within_one_period"] doubleValue] * 100, [p[@"interval_ms"][@"median"] doubleValue],
               [p[@"interval_ms"][@"p99"] doubleValue], [p[@"no_drawable"] longValue], [p[@"size_mismatch"] longValue],
               [p[@"timing_source"] hasPrefix:@"MTLDrawable"] ? "presentedTime" : [p[@"timing_source"] UTF8String]);
    fflush(stdout);
}

// ---------------------------------------------------------------------------------------------------------------
// Baseline scenes (shaders and commands as in version 1; the final pass targets the drawable when presented)

static Bench *build_fill(NSUInteger N) {
    Bench *b = bench(@"fill", [NSString stringWithFormat:@"N=%lu", (unsigned long)N], @{@"quads": @(N)});
    NSError *e = nil;
    id<MTLRenderPipelineState> ps = mkpipe(@"fill_vs", @"fill_fs", MTLPixelFormatBGRA8Unorm, 1, NO, &e);
    if (!ps) return bench_fail(b, errs(@"pipeline", e));
    id<MTLTexture> t = target(gW, gH);
    NSMutableData *tintD = [NSMutableData dataWithLength:sizeof(F4) * N];
    F4 *tint = tintD.mutableBytes;
    uint32_t s = 0x6a09e667u;
    for (NSUInteger i = 0; i < N; i++)
        tint[i] = (F4){{(lcg(&s) & 255) / 255.0f, (lcg(&s) & 255) / 255.0f, (lcg(&s) & 255) / 255.0f, 0.25f}};
    b.encode = ^(id<MTLCommandBuffer> cb, id<MTLTexture> out, uint32_t frame) {
        const F4 *tt = tintD.bytes;
        id<MTLRenderCommandEncoder> re = [cb renderCommandEncoderWithDescriptor:rpd(out ?: t, 0.1, 0.1, 0.1)];
        [re setRenderPipelineState:ps];
        for (NSUInteger i = 0; i < N; i++) {
            [re setVertexBytes:&tt[i] length:sizeof(F4) atIndex:0];
            [re drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:6];
        }
        [re endEncoding];
    };
    b.target = t; b.work = (double)N * gW * gH / 1e6;
    b.why = @"unorm8 blending rounds differently across GPUs";
    return b;
}

static Bench *build_tris(NSUInteger approx) {
    NSUInteger cols = (NSUInteger)llround(sqrt((double)approx * gW / gH)), rows = (NSUInteger)llround((double)approx / cols);
    NSUInteger tris = cols * rows;
    Bench *b = bench(@"tris", [NSString stringWithFormat:@"%.2fM", tris / 1e6],
                     @{@"triangles": @(tris), @"grid": [NSString stringWithFormat:@"%lux%lu", (unsigned long)cols, (unsigned long)rows]});
    NSError *e = nil;
    id<MTLRenderPipelineState> ps = mkpipe(@"tris_vs", @"color_fs", MTLPixelFormatBGRA8Unorm, 0, YES, &e);
    if (!ps) return bench_fail(b, errs(@"pipeline", e));
    MTLDepthStencilDescriptor *dd = [MTLDepthStencilDescriptor new];
    dd.depthCompareFunction = MTLCompareFunctionLess; dd.depthWriteEnabled = YES;
    id<MTLDepthStencilState> ds = [gDev newDepthStencilStateWithDescriptor:dd];
    id<MTLTexture> t = target(gW, gH);
    id<MTLTexture> z = tex2d(MTLPixelFormatDepth32Float, gW, gH, 1, MTLStorageModePrivate, MTLTextureUsageRenderTarget);
    struct { U4 grid; F4 cell; } u = {{{(uint32_t)cols, (uint32_t)rows, 0, 0}}, {{2.0f / cols, 2.0f / rows, 0, 0}}};
    b.encode = ^(id<MTLCommandBuffer> cb, id<MTLTexture> out, uint32_t frame) {
        MTLRenderPassDescriptor *d = rpd(out ?: t, 0, 0, 0);
        d.depthAttachment.texture = z; d.depthAttachment.loadAction = MTLLoadActionClear;
        d.depthAttachment.storeAction = MTLStoreActionDontCare; d.depthAttachment.clearDepth = 1.0;
        id<MTLRenderCommandEncoder> re = [cb renderCommandEncoderWithDescriptor:d];
        [re setRenderPipelineState:ps]; [re setDepthStencilState:ds];
        [re setVertexBytes:&u length:sizeof(u) atIndex:0];
        [re drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3 instanceCount:tris];
        [re endEncoding];
    };
    b.target = t; b.work = (double)tris / 1e6; b.unit = @"Mtriangle/s";
    b.why = @"sub-pixel vertices: rasterization and depth precision differ across GPUs";
    return b;
}

static Bench *build_draws(NSUInteger D) {
    Bench *b = bench(@"draws", [NSString stringWithFormat:@"%lu", (unsigned long)D],
                     @{@"draws": @(D), @"textures": @16, @"pipelines": @4, @"pipeline_change_every": @64});
    NSError *e = nil;
    NSMutableArray<id<MTLRenderPipelineState>> *ps = [NSMutableArray array];
    for (int i = 0; i < 4; i++) {
        id<MTLRenderPipelineState> q = mkpipe(@"rect_vs", [NSString stringWithFormat:@"draws_fs%d", i], MTLPixelFormatBGRA8Unorm, 0, NO, &e);
        if (!q) return bench_fail(b, errs(@"pipeline", e));
        [ps addObject:q];
    }
    NSMutableArray<id<MTLTexture>> *tx = [NSMutableArray array];
    for (int i = 0; i < 16; i++) [tx addObject:lcg_texture(MTLPixelFormatRGBA8Unorm, 64, 64, 1000u + (uint32_t)i, MTLTextureUsageShaderRead)];
    MTLSamplerDescriptor *sd = [MTLSamplerDescriptor new];
    sd.minFilter = sd.magFilter = MTLSamplerMinMagFilterNearest; sd.mipFilter = MTLSamplerMipFilterNotMipmapped;
    sd.sAddressMode = sd.tAddressMode = MTLSamplerAddressModeClampToEdge;
    id<MTLSamplerState> smp = [gDev newSamplerStateWithDescriptor:sd];
    id<MTLTexture> t = target(gW, gH);
    NSMutableData *rectD = [NSMutableData dataWithLength:sizeof(F4) * D], *tiD = [NSMutableData dataWithLength:D];
    F4 *rect = rectD.mutableBytes;
    uint8_t *ti = tiD.mutableBytes;
    uint32_t s = 0xbb67ae85u;
    for (NSUInteger i = 0; i < D; i++) {
        float w = 8 + lcg(&s) % 57, h = 8 + lcg(&s) % 57;
        rect[i] = (F4){{(float)(lcg(&s) % (gW - 64)), (float)(lcg(&s) % (gH - 64)), w, h}};
        ti[i] = (uint8_t)(lcg(&s) & 15);
    }
    F4 size = {{(float)gW, (float)gH, 0, 0}};
    b.encode = ^(id<MTLCommandBuffer> cb, id<MTLTexture> out, uint32_t frame) {
        const F4 *rc = rectD.bytes;
        const uint8_t *tix = tiD.bytes;
        id<MTLRenderCommandEncoder> re = [cb renderCommandEncoderWithDescriptor:rpd(out ?: t, 0.2, 0.2, 0.2)];
        [re setVertexBytes:&size length:sizeof(size) atIndex:1];
        [re setFragmentSamplerState:smp atIndex:0];
        for (NSUInteger i = 0; i < D; i++) {
            if (i % 64 == 0) [re setRenderPipelineState:ps[(i / 64) & 3]];
            [re setFragmentTexture:tx[tix[i]] atIndex:0];
            [re setVertexBytes:&rc[i] length:sizeof(F4) atIndex:0];
            [re drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:6];
        }
        [re endEncoding];
    };
    b.target = t; b.work = (double)D; b.unit = @"draws/s"; b.exact = YES;
    b.why = @"pixel-aligned rectangles, nearest sampling at texel centres, no blending";
    return b;
}

static Bench *build_tex(void) {
    Bench *b = bench(@"tex", @"8x4096^2", @{@"quads": @8, @"texture": @"4096x4096 RGBA8 13 mips", @"filter": @"trilinear"});
    NSError *e = nil;
    id<MTLRenderPipelineState> gen = mkpipe(@"full_vs", @"gen_fs", MTLPixelFormatRGBA8Unorm, 0, NO, &e);
    if (!gen) return bench_fail(b, errs(@"pipeline gen", e));
    id<MTLRenderPipelineState> ps = mkpipe(@"full_vs", @"tex_fs", MTLPixelFormatBGRA8Unorm, 2, NO, &e);
    if (!ps) return bench_fail(b, errs(@"pipeline", e));
    NSMutableArray<id<MTLTexture>> *big = [NSMutableArray array];
    double g0 = now();
    for (uint32_t i = 0; i < 8; i++) {
        id<MTLTexture> bt = tex2d(MTLPixelFormatRGBA8Unorm, 4096, 4096, 13, MTLStorageModePrivate,
                                  MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead);
        if (!bt) return bench_fail(b, errs(@"4096x4096 mipmapped texture", nil));
        [big addObject:bt];
        id<MTLCommandBuffer> cb = [gQ commandBuffer];
        id<MTLRenderCommandEncoder> re = [cb renderCommandEncoderWithDescriptor:rpd(big[i], 0, 0, 0)];
        U4 k = {{i, 0, 0, 0}};
        [re setRenderPipelineState:gen]; [re setFragmentBytes:&k length:sizeof(k) atIndex:0];
        [re drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:6];
        [re endEncoding];
        id<MTLBlitCommandEncoder> be = [cb blitCommandEncoder];
        [be generateMipmapsForTexture:big[i]];
        [be endEncoding];
        [cb commit]; [cb waitUntilCompleted];
        if (cb.status != MTLCommandBufferStatusCompleted) return bench_fail(b, errs(@"texture generation", cb.error));
    }
    b.extra[@"setup_ms"] = @(round((now() - g0) * 1e3));
    MTLSamplerDescriptor *sd = [MTLSamplerDescriptor new];
    sd.minFilter = sd.magFilter = MTLSamplerMinMagFilterLinear; sd.mipFilter = MTLSamplerMipFilterLinear;
    sd.sAddressMode = sd.tAddressMode = MTLSamplerAddressModeRepeat;
    id<MTLSamplerState> smp = [gDev newSamplerStateWithDescriptor:sd];
    id<MTLTexture> t = target(gW, gH);
    NSMutableData *xfD = [NSMutableData dataWithLength:sizeof(F4) * 8];
    F4 *xf = xfD.mutableBytes;
    for (int i = 0; i < 8; i++) xf[i] = (F4){{0.5f + 0.25f * i, (0.5f + 0.25f * i) * (float)gH / gW, 0.0625f * i, 0.03125f * i}};
    b.encode = ^(id<MTLCommandBuffer> cb, id<MTLTexture> out, uint32_t frame) {
        const F4 *x = xfD.bytes;
        id<MTLRenderCommandEncoder> re = [cb renderCommandEncoderWithDescriptor:rpd(out ?: t, 0, 0, 0)];
        [re setRenderPipelineState:ps]; [re setFragmentSamplerState:smp atIndex:0];
        for (int i = 0; i < 8; i++) {
            [re setFragmentBytes:&x[i] length:sizeof(F4) atIndex:0];
            [re setFragmentTexture:big[i] atIndex:0];
            [re drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:6];
        }
        [re endEncoding];
    };
    b.target = t; b.work = 8.0 * gW * gH / 1e6;
    b.why = @"mipmap generation and trilinear filtering differ across GPUs";
    return b;
}

static Bench *build_passes(void) {
    enum { P = 50 };
    Bench *b = bench(@"passes", @"50+1", @{@"passes": @(P), @"draws_per_pass": @4, @"offscreen": @"512..1024 square",
                                          @"composite_tiles": @(P)});
    NSError *e = nil;
    id<MTLRenderPipelineState> copy = mkpipe(@"full_vs", @"pass_copy_fs", MTLPixelFormatBGRA8Unorm, 0, NO, &e);
    if (!copy) return bench_fail(b, errs(@"pipeline copy", e));
    id<MTLRenderPipelineState> flat = mkpipe(@"rect_vs", @"flat_fs", MTLPixelFormatBGRA8Unorm, 0, NO, &e);
    if (!flat) return bench_fail(b, errs(@"pipeline flat", e));
    id<MTLRenderPipelineState> tile = mkpipe(@"rect_vs", @"tile_fs", MTLPixelFormatBGRA8Unorm, 0, NO, &e);
    if (!tile) return bench_fail(b, errs(@"pipeline tile", e));
    id<MTLTexture> seed = lcg_texture(MTLPixelFormatRGBA8Unorm, 1024, 1024, 77u, MTLTextureUsageShaderRead);
    NSMutableArray<id<MTLTexture>> *off = [NSMutableArray array];
    NSMutableData *szD = [NSMutableData dataWithLength:sizeof(uint32_t) * P], *rcD = [NSMutableData dataWithLength:sizeof(F4) * 3 * P],
                  *clD = [NSMutableData dataWithLength:sizeof(F4) * 3 * P], *tlD = [NSMutableData dataWithLength:sizeof(F4) * P];
    uint32_t *sz = szD.mutableBytes;
    F4 (*rects)[3] = rcD.mutableBytes, (*cols)[3] = clD.mutableBytes, *tiles = tlD.mutableBytes;
    uint32_t s = 0x3c6ef372u;
    for (int k = 0; k < P; k++) {
        sz[k] = 512 + 128 * (k % 5);
        [off addObject:target(sz[k], sz[k])];
        for (int j = 0; j < 3; j++) {
            float w = 32 + lcg(&s) % 256, h = 32 + lcg(&s) % 256;
            rects[k][j] = (F4){{(float)(lcg(&s) % (sz[k] - 288)), (float)(lcg(&s) % (sz[k] - 288)), w, h}};
            cols[k][j] = (F4){{(lcg(&s) & 255) / 255.0f, (lcg(&s) & 255) / 255.0f, (lcg(&s) & 255) / 255.0f, 1.0f}};
        }
        uint32_t mx = gW > sz[k] / 2 ? (uint32_t)gW - sz[k] / 2 : 1, my = gH > sz[k] / 2 ? (uint32_t)gH - sz[k] / 2 : 1;
        tiles[k] = (F4){{(float)(lcg(&s) % mx), (float)(lcg(&s) % my), (float)sz[k], (float)sz[k]}};
    }
    id<MTLTexture> t = target(gW, gH);
    F4 full = {{(float)gW, (float)gH, 0, 0}};
    b.encode = ^(id<MTLCommandBuffer> cb, id<MTLTexture> out, uint32_t frame) {
        const uint32_t *z = szD.bytes;
        const F4 (*rc)[3] = rcD.bytes, (*cl)[3] = clD.bytes, *tl = tlD.bytes;
        for (int k = 0; k < P; k++) {
            id<MTLRenderCommandEncoder> re = [cb renderCommandEncoderWithDescriptor:rpd(off[k], 0, 0, 0)];
            U4 pu = {{k ? z[k - 1] : 1024u, z[k], 0, 0}};
            [re setRenderPipelineState:copy];
            [re setFragmentBytes:&pu length:sizeof(pu) atIndex:0];
            [re setFragmentTexture:k ? off[k - 1] : seed atIndex:0];
            [re drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:6];
            F4 g = {{(float)z[k], (float)z[k], 0, 0}};
            [re setRenderPipelineState:flat];
            [re setVertexBytes:&g length:sizeof(g) atIndex:1];
            for (int j = 0; j < 3; j++) {
                [re setVertexBytes:&rc[k][j] length:sizeof(F4) atIndex:0];
                [re setFragmentBytes:&cl[k][j] length:sizeof(F4) atIndex:0];
                [re drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:6];
            }
            [re endEncoding];
        }
        id<MTLRenderCommandEncoder> re = [cb renderCommandEncoderWithDescriptor:rpd(out ?: t, 0.05, 0.05, 0.08)];
        [re setRenderPipelineState:tile];
        [re setVertexBytes:&full length:sizeof(full) atIndex:1];
        for (int k = 0; k < P; k++) {
            [re setVertexBytes:&tl[k] length:sizeof(F4) atIndex:0];
            [re setFragmentBytes:&tl[k] length:sizeof(F4) atIndex:0];
            [re setFragmentTexture:off[k] atIndex:0];
            [re drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:6];
        }
        [re endEncoding];
    };
    b.target = t; b.work = (double)(P + 1); b.unit = @"passes/s"; b.exact = YES;
    b.why = @"integer texel reads, pixel-aligned rectangles, no blending or filtering";
    return b;
}

static Bench *build_compute(void) {
    enum { ITER = 8 };
    Bench *b = bench(@"compute", @"8x16x16", @{@"dispatches": @(ITER), @"threadgroup": @"16x16", @"format": @"RGBA8Unorm"});
    if (gW % 16 || gH % 16) return bench_skip(b, @"--size is not a multiple of 16", NO);
    if (gDev.maxThreadsPerThreadgroup.width * gDev.maxThreadsPerThreadgroup.height < 256 ||
        gDev.maxThreadsPerThreadgroup.width < 16 || gDev.maxThreadsPerThreadgroup.height < 16)
        return bench_skip(b, @"device maxThreadsPerThreadgroup below 16x16", NO);
    NSError *e = nil;
    id<MTLComputePipelineState> cs = [gDev newComputePipelineStateWithFunction:fn(@"cs_main") error:&e];
    if (!cs) return bench_skip(b, [NSString stringWithFormat:@"no compute pipeline: %@", e.localizedDescription], NO);
    if (cs.maxTotalThreadsPerThreadgroup < 256) return bench_skip(b, @"pipeline maxTotalThreadsPerThreadgroup below 256", NO);
    id<MTLRenderPipelineState> show = nil;  // presented: rect_vs + tile_fs copy the result into the drawable
    if (gPresented) {
        show = mkpipe(@"rect_vs", @"tile_fs", MTLPixelFormatBGRA8Unorm, 0, NO, &e);
        if (!show) return bench_fail(b, errs(@"pipeline tile (present copy)", e));
    }
    id<MTLTexture> src = lcg_texture(MTLPixelFormatRGBA8Unorm, gW, gH, 4242u, MTLTextureUsageShaderRead);
    MTLTextureUsage rw = MTLTextureUsageShaderRead | MTLTextureUsageShaderWrite;
    id<MTLTexture> ta = tex2d(MTLPixelFormatRGBA8Unorm, gW, gH, 1, MTLStorageModePrivate, rw);
    id<MTLTexture> tb = tex2d(MTLPixelFormatRGBA8Unorm, gW, gH, 1, MTLStorageModePrivate, rw);
    U4 u = {{(uint32_t)gW, (uint32_t)gH, 0, 0}};
    NSUInteger W = gW, H = gH;
    b.encode = ^(id<MTLCommandBuffer> cb, id<MTLTexture> out, uint32_t frame) {
        for (int i = 0; i < ITER; i++) {
            id<MTLComputeCommandEncoder> ce = [cb computeCommandEncoder];
            [ce setComputePipelineState:cs];
            [ce setTexture:i == 0 ? src : (i & 1) ? ta : tb atIndex:0];
            [ce setTexture:(i & 1) ? tb : ta atIndex:1];
            [ce setBytes:&u length:sizeof(u) atIndex:0];
            [ce dispatchThreadgroups:MTLSizeMake(W / 16, H / 16, 1) threadsPerThreadgroup:MTLSizeMake(16, 16, 1)];
            [ce endEncoding];
        }
        if (out) {
            MTLRenderPassDescriptor *d = rpd(out, 0, 0, 0);
            d.colorAttachments[0].loadAction = MTLLoadActionDontCare;
            id<MTLRenderCommandEncoder> re = [cb renderCommandEncoderWithDescriptor:d];
            F4 rect = {{0, 0, (float)W, (float)H}}, size = {{(float)W, (float)H, 0, 0}};
            [re setRenderPipelineState:show];
            [re setVertexBytes:&rect length:sizeof(rect) atIndex:0];
            [re setVertexBytes:&size length:sizeof(size) atIndex:1];
            [re setFragmentBytes:&rect length:sizeof(rect) atIndex:0];
            [re setFragmentTexture:tb atIndex:0];
            [re drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:6];
            [re endEncoding];
        }
    };
    b.readTex = tb; b.work = (double)ITER * gW * gH / 1e6; b.exact = YES;
    b.why = @"integer arithmetic on unorm8 values";
    return b;
}

// ---------------------------------------------------------------------------------------------------------------
// Heavy scenes: libraries, pipelines, matrices

static id<MTLLibrary> heavy_lib(NSString *name, const char *src, NSString **err) {
    if (*err) return nil;
    if (gMetallibMode) return gLib;
    if (gLibs[name]) return gLibs[name];
    MTLCompileOptions *co = [MTLCompileOptions new];
    co.languageVersion = MTLLanguageVersion2_4;
    NSError *e = nil;
    double c0 = now();
    const char *pre = gDebugSkyDepth && src == kMSLDef ? "#define GPB_DEBUG_SKY_DEPTH 1\n" : "";
    id<MTLLibrary> l = [gDev newLibraryWithSource:[NSString stringWithFormat:@"%s%s\n%s", pre, kMSLHeavyCommon, src] options:co error:&e];
    gLibMs[name] = @(round((now() - c0) * 1e3));
    if (!l) { *err = [NSString stringWithFormat:@"library %@: %@", name, e.localizedDescription ?: @"nil"]; return nil; }
    gLibs[name] = l;
    return l;
}

typedef struct { MTLPixelFormat c0, c1, depth; int blend; NSUInteger samples; BOOL points; } PCfg;

static void set_blend(MTLRenderPipelineColorAttachmentDescriptor *a, int blend) {
    if (!blend) return;
    a.blendingEnabled = YES;
    a.sourceRGBBlendFactor = blend == 1 ? MTLBlendFactorSourceAlpha : MTLBlendFactorOne;
    a.destinationRGBBlendFactor = blend == 1 ? MTLBlendFactorOneMinusSourceAlpha : MTLBlendFactorOne;
    a.sourceAlphaBlendFactor = MTLBlendFactorOne;
    a.destinationAlphaBlendFactor = blend == 1 ? MTLBlendFactorOneMinusSourceAlpha : MTLBlendFactorOne;
}

static id<MTLRenderPipelineState> hpipe(id<MTLLibrary> lib, NSString *vs, NSString *fs, PCfg c, MTLVertexDescriptor *vd,
                                        NSString **err) {
    if (*err || !lib) return nil;
    MTLRenderPipelineDescriptor *d = [MTLRenderPipelineDescriptor new];
    d.label = [NSString stringWithFormat:@"%@+%@", vs, fs ?: @"-"];
    d.vertexFunction = [lib newFunctionWithName:vs];
    if (!d.vertexFunction) { *err = [NSString stringWithFormat:@"function %@ not in the library", vs]; return nil; }
    if (fs) {
        d.fragmentFunction = [lib newFunctionWithName:fs];
        if (!d.fragmentFunction) { *err = [NSString stringWithFormat:@"function %@ not in the library", fs]; return nil; }
    }
    if (c.c0) { d.colorAttachments[0].pixelFormat = c.c0; set_blend(d.colorAttachments[0], c.blend); }
    if (c.c1) d.colorAttachments[1].pixelFormat = c.c1;
    if (c.depth) d.depthAttachmentPixelFormat = c.depth;
    d.rasterSampleCount = c.samples ? c.samples : 1;
    if (c.points) d.inputPrimitiveTopology = MTLPrimitiveTopologyClassPoint;
    if (vd) d.vertexDescriptor = vd;
    NSError *e = nil;
    id<MTLRenderPipelineState> ps = [gDev newRenderPipelineStateWithDescriptor:d error:&e];
    if (!ps) *err = [NSString stringWithFormat:@"pipeline %@: %@", d.label, e.localizedDescription ?: @"nil"];
    return ps;
}

static id<MTLComputePipelineState> hcomp(id<MTLLibrary> lib, NSString *name, NSString **err) {
    if (*err || !lib) return nil;
    id<MTLFunction> f = [lib newFunctionWithName:name];
    if (!f) { *err = [NSString stringWithFormat:@"function %@ not in the library", name]; return nil; }
    NSError *e = nil;
    id<MTLComputePipelineState> cs = [gDev newComputePipelineStateWithFunction:f error:&e];
    if (!cs) *err = [NSString stringWithFormat:@"compute pipeline %@: %@", name, e.localizedDescription ?: @"nil"];
    return cs;
}

static MTLPixelFormat hdr_format(void) {
    static MTLPixelFormat f;
    if (!f) f = tex2d(MTLPixelFormatRGBA16Float, 64, 64, 1, MTLStorageModePrivate,
                      MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead) ? MTLPixelFormatRGBA16Float : MTLPixelFormatRGBA8Unorm;
    return f;
}
static NSString *fmt_name(MTLPixelFormat f) { return f == MTLPixelFormatRGBA16Float ? @"RGBA16Float" : @"RGBA8Unorm"; }

static id<MTLTexture> rt(MTLPixelFormat f, NSUInteger w, NSUInteger h) {
    return tex2d(f, w, h, 1, MTLStorageModePrivate, MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead);
}

static id<MTLRenderCommandEncoder> fs_begin(id<MTLCommandBuffer> cb, id<MTLTexture> dst, MTLLoadAction load) {
    MTLRenderPassDescriptor *d = [MTLRenderPassDescriptor renderPassDescriptor];
    d.colorAttachments[0].texture = dst;
    d.colorAttachments[0].loadAction = load;
    d.colorAttachments[0].storeAction = MTLStoreActionStore;
    d.colorAttachments[0].clearColor = MTLClearColorMake(0, 0, 0, 1);
    return [cb renderCommandEncoderWithDescriptor:d];
}

// One full-target triangle: fragment bytes at 0, src at texture 0.
static void fs_pass(id<MTLCommandBuffer> cb, id<MTLTexture> dst, MTLLoadAction load, id<MTLRenderPipelineState> ps,
                    id<MTLTexture> src, const void *bytes, NSUInteger len) {
    id<MTLRenderCommandEncoder> re = fs_begin(cb, dst, load);
    [re setRenderPipelineState:ps];
    [re setFragmentBytes:bytes length:len atIndex:0];
    [re setFragmentTexture:src atIndex:0];
    [re drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
    [re endEncoding];
}

typedef struct { simd_float4 k; } ToneU;
static void tonemap(id<MTLCommandBuffer> cb, id<MTLTexture> dst, id<MTLRenderPipelineState> ps, id<MTLTexture> hdr,
                    id<MTLTexture> bloom, float exposure, float bloomStrength, float vignette) {
    ToneU u = {{exposure, bloomStrength, vignette, 1.0f}};
    id<MTLRenderCommandEncoder> re = fs_begin(cb, dst, MTLLoadActionDontCare);
    [re setRenderPipelineState:ps];
    [re setFragmentBytes:&u length:sizeof(u) atIndex:0];
    [re setFragmentTexture:hdr atIndex:0];
    [re setFragmentTexture:bloom atIndex:1];
    [re drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
    [re endEncoding];
}

static simd_float4x4 m_persp(float fovy, float aspect, float zn, float zf) {
    float ys = 1.0f / tanf(fovy * 0.5f), xs = ys / aspect, zs = zf / (zn - zf);
    return simd_matrix((simd_float4){xs, 0, 0, 0}, (simd_float4){0, ys, 0, 0}, (simd_float4){0, 0, zs, -1},
                       (simd_float4){0, 0, zs * zn, 0});
}
static simd_float4x4 m_look(simd_float3 eye, simd_float3 at, simd_float3 up) {
    simd_float3 f = simd_normalize(at - eye), s = simd_normalize(simd_cross(f, up)), u = simd_cross(s, f);
    return simd_matrix((simd_float4){s.x, u.x, -f.x, 0}, (simd_float4){s.y, u.y, -f.y, 0}, (simd_float4){s.z, u.z, -f.z, 0},
                       (simd_float4){-simd_dot(s, eye), -simd_dot(u, eye), simd_dot(f, eye), 1});
}
static simd_float4x4 m_ortho(float l, float r, float b, float t, float n, float f) {
    return simd_matrix((simd_float4){2 / (r - l), 0, 0, 0}, (simd_float4){0, 2 / (t - b), 0, 0},
                       (simd_float4){0, 0, 1 / (n - f), 0}, (simd_float4){(l + r) / (l - r), (t + b) / (b - t), n / (n - f), 1});
}

// ---------------------------------------------------------------------------------------------------------------
// raymarch

typedef struct { simd_float4 eye, fwd, right, up, res; simd_uint4 cfg; simd_float4 time; } RayU;

static RayU ray_uniforms(uint32_t frame, NSUInteger W, NSUInteger H, NSUInteger steps) {
    float t = frame / 120.0f;
    simd_float3 eye = {0.5f + 1.1f * t, 2.4f + 0.5f * sinf(0.4f * t), -2.0f + 0.8f * t};
    simd_float3 fwd = simd_normalize((simd_float3){0.55f + 0.2f * sinf(0.21f * t), -0.28f, 0.8f});
    simd_float3 right = simd_normalize(simd_cross(fwd, (simd_float3){0, 1, 0})), up = simd_cross(right, fwd);
    RayU u;
    memset(&u, 0, sizeof u);
    u.eye = (simd_float4){eye.x, eye.y, eye.z, 1};
    u.fwd = (simd_float4){fwd.x, fwd.y, fwd.z, 0};
    u.right = (simd_float4){right.x, right.y, right.z, 0};
    u.up = (simd_float4){up.x, up.y, up.z, 0};
    u.res = (simd_float4){(float)W, (float)H, 1.0f / W, 1.0f / H};
    u.cfg = (simd_uint4){(uint32_t)steps, (uint32_t)MAX(steps / 4, 8u), 5, 3};
    u.time = (simd_float4){t, 0, 0, 0};
    return u;
}

static Bench *build_raymarch(NSUInteger steps) {
    Bench *b = bench(@"raymarch", [NSString stringWithFormat:@"steps=%lu", (unsigned long)steps],
                     @{@"steps": @(steps), @"shadow_steps": @(MAX(steps / 4, 8u)), @"ao_samples": @5, @"bounces": @3});
    b.extra[@"uses"] = @[@"loops with early exit and break", @"bool function results", @"thread reference parameters",
                         @"if/else chains", @"ternaries", @"constant arrays", @"struct returns", @"float2x2",
                         @"normalize reflect pow smoothstep exp", @"select"];
    NSString *err = nil;
    id<MTLLibrary> lib = heavy_lib(@"raymarch", kMSLRay, &err);
    id<MTLRenderPipelineState> ps = hpipe(lib, @"fsq_vs", @"ray_fs", (PCfg){.c0 = MTLPixelFormatBGRA8Unorm}, nil, &err);
    if (err) return bench_fail(b, err);
    id<MTLTexture> t = target(gW, gH);
    NSUInteger W = gW, H = gH;
    b.encode = ^(id<MTLCommandBuffer> cb, id<MTLTexture> out, uint32_t frame) {
        RayU u = ray_uniforms(frame, W, H, steps);
        id<MTLRenderCommandEncoder> re = fs_begin(cb, out ?: t, MTLLoadActionDontCare);
        [re setRenderPipelineState:ps];
        [re setFragmentBytes:&u length:sizeof(u) atIndex:0];
        [re drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
        [re endEncoding];
    };
    b.target = t; b.settle = 1; b.work = (double)W * H / 1e6;
    b.why = @"transcendental float ALU (sin, pow, exp, sqrt) rounds differently across GPUs";
    return b;
}

// ---------------------------------------------------------------------------------------------------------------
// deferred, msaa: shared geometry (instanced spheres and boxes, a ground plane), shadow map, lights, textures

typedef struct {
    simd_float4x4 viewProj, invViewProj, lightViewProj;
    simd_float4 eye, sunDir, sunColor, res;
    simd_uint4 cfg;
    simd_float4 time;
} SceneU;
typedef struct { simd_uint4 k; } ObjU;
typedef struct { simd_float4 texel; simd_uint4 mode; } BloomU;

@interface DefRes : NSObject {
@public
    id<MTLBuffer> vb[3], ib[3];  // 0 sphere, 1 box, 2 ground
    NSUInteger nidx[3], ninst[3], grid, nlights, shadowSize, tris;
    MTLVertexDescriptor *vd;
    id<MTLTexture> detail, env, shadow;
    id<MTLSamplerState> detailSmp, cmpSmp, envSmp;
    id<MTLBuffer> lights;
    id<MTLComputePipelineState> lightsCS;
    id<MTLRenderPipelineState> shadowPS;
    id<MTLDepthStencilState> dsLess;
}
@end
@implementation DefRes
@end

static void put_v(NSMutableData *v, float px, float py, float pz, float nx, float ny, float nz) {
    float a[6] = {px, py, pz, nx, ny, nz};
    [v appendBytes:a length:sizeof a];
}
static void put_i(NSMutableData *ix, uint16_t a, uint16_t b, uint16_t c) {
    uint16_t t[3] = {a, b, c};
    [ix appendBytes:t length:sizeof t];
}
static void mesh_sphere(int seg, int rings, NSMutableData *v, NSMutableData *ix) {
    for (int r = 0; r <= rings; r++)
        for (int s = 0; s <= seg; s++) {
            float th = (float)M_PI * r / rings, ph = 2.0f * (float)M_PI * s / seg;
            float x = sinf(th) * cosf(ph), y = cosf(th), z = sinf(th) * sinf(ph);
            put_v(v, x, y, z, x, y, z);
        }
    for (int r = 0; r < rings; r++)
        for (int s = 0; s < seg; s++) {
            uint16_t a = (uint16_t)(r * (seg + 1) + s), b = (uint16_t)(a + seg + 1);
            put_i(ix, a, b, (uint16_t)(a + 1));
            put_i(ix, (uint16_t)(a + 1), b, (uint16_t)(b + 1));
        }
}
static void mesh_box(NSMutableData *v, NSMutableData *ix) {
    static const float n[6][3] = {{1, 0, 0}, {-1, 0, 0}, {0, 1, 0}, {0, -1, 0}, {0, 0, 1}, {0, 0, -1}};
    for (int f = 0; f < 6; f++) {
        float nx = n[f][0], ny = n[f][1], nz = n[f][2];
        float ux = nx != 0 ? 0 : 1, uy = nx != 0 ? 1 : 0, uz = 0;  // a tangent: y for the x faces, else x
        float vx = ny * uz - nz * uy, vy = nz * ux - nx * uz, vz = nx * uy - ny * ux;
        uint16_t base = (uint16_t)(f * 4);
        for (int c = 0; c < 4; c++) {
            float su = (c & 1) ? 1 : -1, sv = (c & 2) ? 1 : -1;
            put_v(v, nx + su * ux + sv * vx, ny + su * uy + sv * vy, nz + su * uz + sv * vz, nx, ny, nz);
        }
        put_i(ix, base, (uint16_t)(base + 1), (uint16_t)(base + 2));
        put_i(ix, (uint16_t)(base + 2), (uint16_t)(base + 1), (uint16_t)(base + 3));
    }
}
static void mesh_ground(float e, NSMutableData *v, NSMutableData *ix) {
    put_v(v, -e, 0, -e, 0, 1, 0); put_v(v, e, 0, -e, 0, 1, 0); put_v(v, -e, 0, e, 0, 1, 0); put_v(v, e, 0, e, 0, 1, 0);
    put_i(ix, 0, 2, 1); put_i(ix, 1, 2, 3);
}

// Procedural content of the detail array (4 layers) and the environment cube.
static void detail_texel(int layer, uint32_t x, uint32_t y, uint8_t *p) {
    uint32_t h = (x >> 4) * 2654435761u ^ (y >> 4) * 40503u, v;
    if (layer == 0) { h ^= h >> 13; h *= 0x5bd1e995u; v = 160 + ((h >> 8) % 96); }
    else if (layer == 1) v = (((x + y) >> 3) & 1) ? 230 : 140;
    else if (layer == 2) {
        uint32_t row = y >> 4, off = (row & 1) * 16;
        v = ((y & 15) < 2 || ((x + off) & 31) < 2) ? 90 : 170 + ((((x + off) >> 5) * 31 + row * 17) % 70);
    } else { uint32_t s = x * 1664525u + y * 1013904223u; s ^= s >> 15; v = 180 + (s % 76); }
    p[0] = (uint8_t)v; p[1] = (uint8_t)(v * 0.95); p[2] = (uint8_t)(v * 0.9); p[3] = 255;
}
static void env_texel(int face, int x, int y, int S, uint8_t *p) {
    float u = 2.0f * (x + 0.5f) / S - 1, v = 2.0f * (y + 0.5f) / S - 1;
    simd_float3 d;
    switch (face) {
        case 0: d = (simd_float3){1, -v, -u}; break;
        case 1: d = (simd_float3){-1, -v, u}; break;
        case 2: d = (simd_float3){u, 1, v}; break;
        case 3: d = (simd_float3){u, -1, -v}; break;
        case 4: d = (simd_float3){u, -v, 1}; break;
        default: d = (simd_float3){-u, -v, -1}; break;
    }
    d = simd_normalize(d);
    simd_float3 sun = simd_normalize((simd_float3){0.45f, 0.8f, 0.35f}), c;
    if (d.y >= 0) c = simd_mix((simd_float3){0.75f, 0.82f, 0.95f}, (simd_float3){0.2f, 0.35f, 0.7f}, simd_make_float3(sqrtf(d.y)));
    else c = simd_mix((simd_float3){0.4f, 0.37f, 0.33f}, (simd_float3){0.18f, 0.16f, 0.14f}, simd_make_float3(sqrtf(-d.y)));
    float s = powf(fmaxf(simd_dot(d, sun), 0), 200.0f);
    c += (simd_float3){1.0f, 0.9f, 0.7f} * s;
    for (int i = 0; i < 3; i++) p[i] = (uint8_t)lrintf(fminf(c[i], 1.0f) * 255);
    p[3] = 255;
}

static DefRes *def_common(id<MTLLibrary> lib, NSUInteger grid, NSUInteger nlights, NSUInteger shadowSize, NSString **err) {
    if (*err || !lib) return nil;
    DefRes *R = [DefRes new];
    R->grid = grid; R->nlights = nlights; R->shadowSize = shadowSize;
    for (int k = 0; k < 3; k++) {
        NSMutableData *v = [NSMutableData data], *ix = [NSMutableData data];
        if (k == 0) mesh_sphere(32, 24, v, ix);
        else if (k == 1) mesh_box(v, ix);
        else mesh_ground(grid * 1.5f + 12, v, ix);
        R->vb[k] = [gDev newBufferWithBytes:v.bytes length:v.length options:MTLResourceStorageModeShared];
        R->ib[k] = [gDev newBufferWithBytes:ix.bytes length:ix.length options:MTLResourceStorageModeShared];
        R->nidx[k] = ix.length / sizeof(uint16_t);
    }
    R->ninst[0] = (grid * grid + 1) / 2; R->ninst[1] = grid * grid / 2; R->ninst[2] = 1;
    R->tris = R->ninst[0] * R->nidx[0] / 3 + R->ninst[1] * R->nidx[1] / 3 + 2;
    MTLVertexDescriptor *vd = [MTLVertexDescriptor vertexDescriptor];
    vd.attributes[0].format = MTLVertexFormatFloat3; vd.attributes[0].offset = 0; vd.attributes[0].bufferIndex = 0;
    vd.attributes[1].format = MTLVertexFormatFloat3; vd.attributes[1].offset = 12; vd.attributes[1].bufferIndex = 0;
    vd.layouts[0].stride = 24;
    R->vd = vd;

    MTLTextureDescriptor *td = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatRGBA8Unorm width:256
                                                                                height:256 mipmapped:YES];
    td.textureType = MTLTextureType2DArray; td.arrayLength = 4; td.storageMode = gCpuStorage; td.usage = MTLTextureUsageShaderRead;
    R->detail = [gDev newTextureWithDescriptor:td];
    MTLTextureDescriptor *cd = [MTLTextureDescriptor textureCubeDescriptorWithPixelFormat:MTLPixelFormatRGBA8Unorm size:64
                                                                                mipmapped:YES];
    cd.storageMode = gCpuStorage; cd.usage = MTLTextureUsageShaderRead;
    R->env = [gDev newTextureWithDescriptor:cd];
    R->shadow = tex2d(MTLPixelFormatDepth32Float, shadowSize, shadowSize, 1, MTLStorageModePrivate,
                      MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead);
    R->lights = [gDev newBufferWithLength:MAX(nlights, 1u) * 32 options:MTLResourceStorageModePrivate];
    if (!R->detail || !R->env || !R->shadow || !R->lights) { *err = @"texture or buffer allocation failed"; return nil; }
    uint8_t *px = malloc(256 * 256 * 4);
    for (int l = 0; l < 4; l++) {
        for (uint32_t y = 0; y < 256; y++)
            for (uint32_t x = 0; x < 256; x++) detail_texel(l, x, y, px + (y * 256 + x) * 4);
        [R->detail replaceRegion:MTLRegionMake2D(0, 0, 256, 256) mipmapLevel:0 slice:(NSUInteger)l withBytes:px
                     bytesPerRow:256 * 4 bytesPerImage:256 * 256 * 4];
    }
    for (int f = 0; f < 6; f++) {
        for (int y = 0; y < 64; y++)
            for (int x = 0; x < 64; x++) env_texel(f, x, y, 64, px + (y * 64 + x) * 4);
        [R->env replaceRegion:MTLRegionMake2D(0, 0, 64, 64) mipmapLevel:0 slice:(NSUInteger)f withBytes:px
                  bytesPerRow:64 * 4 bytesPerImage:64 * 64 * 4];
    }
    free(px);
    id<MTLCommandBuffer> cb = [gQ commandBuffer];
    id<MTLBlitCommandEncoder> be = [cb blitCommandEncoder];
    [be generateMipmapsForTexture:R->detail];
    [be generateMipmapsForTexture:R->env];
    [be endEncoding];
    [cb commit]; [cb waitUntilCompleted];
    if (cb.status != MTLCommandBufferStatusCompleted) { *err = errs(@"mipmap generation", cb.error); return nil; }

    MTLSamplerDescriptor *sd = [MTLSamplerDescriptor new];
    sd.minFilter = sd.magFilter = MTLSamplerMinMagFilterLinear; sd.mipFilter = MTLSamplerMipFilterLinear;
    sd.sAddressMode = sd.tAddressMode = MTLSamplerAddressModeRepeat; sd.maxAnisotropy = 4;
    R->detailSmp = [gDev newSamplerStateWithDescriptor:sd];
    sd = [MTLSamplerDescriptor new];
    sd.minFilter = sd.magFilter = MTLSamplerMinMagFilterLinear; sd.mipFilter = MTLSamplerMipFilterLinear;
    sd.sAddressMode = sd.tAddressMode = sd.rAddressMode = MTLSamplerAddressModeClampToEdge;
    R->envSmp = [gDev newSamplerStateWithDescriptor:sd];
    sd = [MTLSamplerDescriptor new];
    sd.minFilter = sd.magFilter = MTLSamplerMinMagFilterLinear; sd.mipFilter = MTLSamplerMipFilterNotMipmapped;
    sd.sAddressMode = sd.tAddressMode = MTLSamplerAddressModeClampToEdge; sd.compareFunction = MTLCompareFunctionLessEqual;
    R->cmpSmp = [gDev newSamplerStateWithDescriptor:sd];
    MTLDepthStencilDescriptor *dd = [MTLDepthStencilDescriptor new];
    dd.depthCompareFunction = MTLCompareFunctionLess; dd.depthWriteEnabled = YES;
    R->dsLess = [gDev newDepthStencilStateWithDescriptor:dd];
    R->lightsCS = hcomp(lib, @"lights_cs", err);
    R->shadowPS = hpipe(lib, @"shadow_vs", nil, (PCfg){.depth = MTLPixelFormatDepth32Float}, vd, err);
    return *err ? nil : R;
}

static SceneU def_uniforms(DefRes *R, uint32_t frame, NSUInteger W, NSUInteger H) {
    float t = frame / 120.0f, g = (float)R->grid;
    float rad = g * 1.55f + 6, ang = 0.7f + 0.12f * t;
    simd_float3 eye = {rad * cosf(ang), g * 0.5f + 4.0f, rad * sinf(ang)}, up = {0, 1, 0};
    simd_float4x4 view = m_look(eye, (simd_float3){0, 0.5f, 0}, up);
    simd_float4x4 proj = m_persp(50.0f * (float)M_PI / 180.0f, (float)W / H, 0.3f, rad * 4);
    SceneU u;
    memset(&u, 0, sizeof u);
    u.viewProj = simd_mul(proj, view);
    u.invViewProj = simd_inverse(u.viewProj);
    simd_float3 sun = simd_normalize((simd_float3){0.45f, 0.8f, 0.35f});
    float e = g * 1.5f * 1.42f + 4;
    u.lightViewProj = simd_mul(m_ortho(-e, e, -e, e, 0.1f, e * 4), m_look(sun * (e * 2), (simd_float3){0, 0, 0}, up));
    u.eye = (simd_float4){eye.x, eye.y, eye.z, 1};
    u.sunDir = (simd_float4){sun.x, sun.y, sun.z, 0};
    u.sunColor = (simd_float4){1.7f, 1.6f, 1.45f, 0};
    u.res = (simd_float4){(float)W, (float)H, 1.0f / W, 1.0f / H};
    u.cfg = (simd_uint4){(uint32_t)R->nlights, (uint32_t)R->grid, (uint32_t)R->shadowSize, 2};
    u.time = (simd_float4){t, 0.0015f, 0.25f, 0};
    return u;
}

static void def_draw(DefRes *R, id<MTLRenderCommandEncoder> re, SceneU *u, BOOL ground) {
    [re setVertexBytes:u length:sizeof *u atIndex:1];
    for (int k = ground ? 2 : 0; ; k = k == 2 ? 0 : k + 1) {
        ObjU o = {{k == 1 ? 1u : 0u, (uint32_t)k, 0, 0}};
        [re setVertexBytes:&o length:sizeof o atIndex:2];
        [re setVertexBuffer:R->vb[k] offset:0 atIndex:0];
        [re drawIndexedPrimitives:MTLPrimitiveTypeTriangle indexCount:R->nidx[k] indexType:MTLIndexTypeUInt16
                      indexBuffer:R->ib[k] indexBufferOffset:0 instanceCount:R->ninst[k]];
        if (k == 1) break;
    }
}

// Light animation (compute) and the shadow map (depth-only pass).
static void def_prepass(DefRes *R, id<MTLCommandBuffer> cb, SceneU *u) {
    id<MTLComputeCommandEncoder> ce = [cb computeCommandEncoder];
    [ce setComputePipelineState:R->lightsCS];
    [ce setBuffer:R->lights offset:0 atIndex:0];
    [ce setBytes:u length:sizeof *u atIndex:1];
    [ce dispatchThreadgroups:MTLSizeMake((R->nlights + 63) / 64, 1, 1) threadsPerThreadgroup:MTLSizeMake(64, 1, 1)];
    [ce endEncoding];
    MTLRenderPassDescriptor *d = [MTLRenderPassDescriptor renderPassDescriptor];
    d.depthAttachment.texture = R->shadow; d.depthAttachment.loadAction = MTLLoadActionClear;
    d.depthAttachment.storeAction = MTLStoreActionStore; d.depthAttachment.clearDepth = 1.0;
    id<MTLRenderCommandEncoder> re = [cb renderCommandEncoderWithDescriptor:d];
    [re setRenderPipelineState:R->shadowPS];
    [re setDepthStencilState:R->dsLess];
    [re setDepthBias:1.0f slopeScale:2.0f clamp:0.01f];
    def_draw(R, re, u, NO);
    [re endEncoding];
}

// The shading resources of light_fs and fwd_fs (buffer 0/1, textures 3/4, samplers 0/1).
static void def_bind_shading(DefRes *R, id<MTLRenderCommandEncoder> re, SceneU *u) {
    [re setFragmentBytes:u length:sizeof *u atIndex:0];
    [re setFragmentBuffer:R->lights offset:0 atIndex:1];
    [re setFragmentTexture:R->shadow atIndex:3];
    [re setFragmentTexture:R->env atIndex:4];
    [re setFragmentSamplerState:R->cmpSmp atIndex:0];
    [re setFragmentSamplerState:R->envSmp atIndex:1];
}

static NSUInteger gpuTrisPerFrame(DefRes *R) { return R->tris * 2 - 2; }  // shadow pass (no ground) + main pass

static Bench *build_deferred(NSUInteger nlights, NSUInteger shadowSize) {
    MTLPixelFormat hdr = hdr_format(), nrmF = hdr == MTLPixelFormatRGBA16Float ? MTLPixelFormatRGBA16Float : MTLPixelFormatRGBA8Snorm;
    Bench *b = bench(@"deferred", [NSString stringWithFormat:@"L%lu/S%lu%s", (unsigned long)nlights, (unsigned long)shadowSize,
                                   gDebugSkyDepth ? "+skydepth" : ""],
                     @{@"lights": @(nlights), @"shadow_map": @(shadowSize), @"grid": @(gGrid), @"pcf": @"5x5 comparison taps",
                       @"bloom": @"5 downsamples, 9-tap blur, 4 upsamples", @"hdr_format": fmt_name(hdr),
                       @"gbuffer": [NSString stringWithFormat:@"MRT 2 colour (RGBA8Unorm albedo, %@ normal) + Depth32Float",
                                    nrmF == MTLPixelFormatRGBA16Float ? @"RGBA16Float" : @"RGBA8Snorm"]});
    b.extra[@"uses"] = @[@"MRT (2 colour targets)", @"vertex descriptor", @"instanced indexed draws", @"depth-only pipeline",
                         @"comparison sampler (sample_compare)", @"texture2d_array", @"texturecube with level()",
                         @"depth2d read", @"fwidth", @"constexpr sampler", @"constant arrays", @"loop with continue",
                         @"compute with early return", @"float4x4 math", @"additive blending", @"RGBA16Float targets"];
    NSString *err = nil;
    id<MTLLibrary> lib = heavy_lib(@"deferred", kMSLDef, &err);
    DefRes *R = def_common(lib, gGrid, nlights, shadowSize, &err);
    id<MTLRenderPipelineState> gbufPS = hpipe(lib, @"gbuf_vs", @"gbuf_fs", (PCfg){.c0 = MTLPixelFormatRGBA8Unorm, .c1 = nrmF,
                                              .depth = MTLPixelFormatDepth32Float}, R ? R->vd : nil, &err);
    id<MTLRenderPipelineState> lightPS = hpipe(lib, @"fsq_vs", @"light_fs", (PCfg){.c0 = hdr}, nil, &err);
    id<MTLRenderPipelineState> downPS = hpipe(lib, @"fsq_vs", @"bloom_down_fs", (PCfg){.c0 = hdr}, nil, &err);
    id<MTLRenderPipelineState> blurPS = hpipe(lib, @"fsq_vs", @"bloom_blur_fs", (PCfg){.c0 = hdr}, nil, &err);
    id<MTLRenderPipelineState> upPS = hpipe(lib, @"fsq_vs", @"bloom_up_fs", (PCfg){.c0 = hdr, .blend = 2}, nil, &err);
    id<MTLRenderPipelineState> tonePS = hpipe(lib, @"fsq_vs", @"tonemap_fs", (PCfg){.c0 = MTLPixelFormatBGRA8Unorm}, nil, &err);
    if (err) return bench_fail(b, err);
    NSUInteger W = gW, H = gH;
    id<MTLTexture> t = target(W, H), gA = rt(MTLPixelFormatRGBA8Unorm, W, H), gN = rt(nrmF, W, H),
                   gD = rt(MTLPixelFormatDepth32Float, W, H), hdrT = rt(hdr, W, H);
    NSMutableArray<id<MTLTexture>> *bl = [NSMutableArray array];
    for (int k = 1; k <= 5; k++) {
        id<MTLTexture> x = rt(hdr, MAX(W >> k, 1u), MAX(H >> k, 1u));
        if (x) [bl addObject:x];
    }
    id<MTLTexture> tmp = rt(hdr, MAX(W >> 5, 1u), MAX(H >> 5, 1u));
    if (!t || !gA || !gN || !gD || !hdrT || bl.count != 5 || !tmp) return bench_fail(b, @"G-buffer or bloom texture allocation failed");
    b.extra[@"scene_triangles"] = @(R->tris);
    b.extra[@"triangles_per_frame"] = @(gpuTrisPerFrame(R));
    b.encode = ^(id<MTLCommandBuffer> cb, id<MTLTexture> out, uint32_t frame) {
        SceneU u = def_uniforms(R, frame, W, H);
        def_prepass(R, cb, &u);
        MTLRenderPassDescriptor *d = [MTLRenderPassDescriptor renderPassDescriptor];
        id<MTLTexture> col[2] = {gA, gN};
        for (int i = 0; i < 2; i++) {
            d.colorAttachments[i].texture = col[i]; d.colorAttachments[i].loadAction = MTLLoadActionClear;
            d.colorAttachments[i].storeAction = MTLStoreActionStore; d.colorAttachments[i].clearColor = MTLClearColorMake(0, 0, 0, 0);
        }
        d.depthAttachment.texture = gD; d.depthAttachment.loadAction = MTLLoadActionClear;
        d.depthAttachment.storeAction = MTLStoreActionStore; d.depthAttachment.clearDepth = 1.0;
        id<MTLRenderCommandEncoder> re = [cb renderCommandEncoderWithDescriptor:d];
        [re setRenderPipelineState:gbufPS];
        [re setDepthStencilState:R->dsLess];
        [re setFragmentTexture:R->detail atIndex:0];
        [re setFragmentSamplerState:R->detailSmp atIndex:0];
        def_draw(R, re, &u, YES);
        [re endEncoding];
        re = fs_begin(cb, hdrT, MTLLoadActionDontCare);
        [re setRenderPipelineState:lightPS];
        def_bind_shading(R, re, &u);
        [re setFragmentTexture:gA atIndex:0];
        [re setFragmentTexture:gN atIndex:1];
        [re setFragmentTexture:gD atIndex:2];
        [re drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
        [re endEncoding];
        for (int k = 0; k < 5; k++) {
            id<MTLTexture> src = k ? bl[k - 1] : hdrT;
            BloomU bu = {{1.0f / src.width, 1.0f / src.height, 1.0f, 0.5f}, {k == 0, 0, 0, 0}};
            fs_pass(cb, bl[k], MTLLoadActionDontCare, downPS, src, &bu, sizeof bu);
        }
        BloomU hb = {{1.0f / bl[4].width, 1.0f / bl[4].height, 0, 0}, {0, 0, 0, 0}};
        fs_pass(cb, tmp, MTLLoadActionDontCare, blurPS, bl[4], &hb, sizeof hb);
        hb.mode.y = 1;
        fs_pass(cb, bl[4], MTLLoadActionDontCare, blurPS, tmp, &hb, sizeof hb);
        for (int k = 4; k >= 1; k--) {
            BloomU bu = {{1.0f / bl[k].width, 1.0f / bl[k].height, 0.7f, 0}, {0, 0, 0, 0}};
            fs_pass(cb, bl[k - 1], MTLLoadActionLoad, upPS, bl[k], &bu, sizeof bu);
        }
        tonemap(cb, out ?: t, tonePS, hdrT, bl[0], 1.0f, 0.08f, 0.35f);
    };
    b.target = t; b.settle = 1; b.work = (double)W * H / 1e6;
    b.why = @"float shading, filtering and blending differ across GPUs";
    return b;
}

static Bench *build_msaa(NSUInteger samples) {
    NSUInteger nl = [gLights[0] unsignedIntegerValue], ss = [gShadow[0] unsignedIntegerValue];
    MTLPixelFormat hdr = hdr_format();
    Bench *b = bench(@"msaa", [NSString stringWithFormat:@"%lux/L%lu", (unsigned long)samples, (unsigned long)nl],
                     @{@"samples": @(samples), @"lights": @(nl), @"shadow_map": @(ss), @"grid": @(gGrid),
                       @"shading": @"forward, per pixel", @"hdr_format": fmt_name(hdr)});
    b.extra[@"uses"] = @[@"rasterSampleCount", @"2DMultisample colour and depth", @"MultisampleResolve store action",
                         @"the deferred scene's shading functions in a forward pass"];
    if (![gDev supportsTextureSampleCount:samples])
        return bench_skip(b, [NSString stringWithFormat:@"unsupported: supportsTextureSampleCount:%lu answered NO", (unsigned long)samples], YES);
    NSString *err = nil;
    id<MTLLibrary> lib = heavy_lib(@"deferred", kMSLDef, &err);
    DefRes *R = def_common(lib, gGrid, nl, ss, &err);
    id<MTLRenderPipelineState> fwdPS = hpipe(lib, @"gbuf_vs", @"fwd_fs", (PCfg){.c0 = hdr, .depth = MTLPixelFormatDepth32Float,
                                             .samples = samples}, R ? R->vd : nil, &err);
    id<MTLRenderPipelineState> tonePS = hpipe(lib, @"fsq_vs", @"tonemap_fs", (PCfg){.c0 = MTLPixelFormatBGRA8Unorm}, nil, &err);
    if (err) return bench_fail(b, err);
    NSUInteger W = gW, H = gH;
    MTLTextureDescriptor *md = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:hdr width:W height:H mipmapped:NO];
    md.textureType = MTLTextureType2DMultisample; md.sampleCount = samples; md.storageMode = MTLStorageModePrivate;
    md.usage = MTLTextureUsageRenderTarget;
    id<MTLTexture> msC = [gDev newTextureWithDescriptor:md];
    md.pixelFormat = MTLPixelFormatDepth32Float;
    id<MTLTexture> msD = [gDev newTextureWithDescriptor:md];
    id<MTLTexture> res = rt(hdr, W, H), t = target(W, H);
    if (!msC || !msD || !res || !t) return bench_fail(b, @"multisample texture allocation failed");
    b.extra[@"triangles_per_frame"] = @(gpuTrisPerFrame(R));
    b.encode = ^(id<MTLCommandBuffer> cb, id<MTLTexture> out, uint32_t frame) {
        SceneU u = def_uniforms(R, frame, W, H);
        def_prepass(R, cb, &u);
        MTLRenderPassDescriptor *d = [MTLRenderPassDescriptor renderPassDescriptor];
        d.colorAttachments[0].texture = msC; d.colorAttachments[0].resolveTexture = res;
        d.colorAttachments[0].loadAction = MTLLoadActionClear; d.colorAttachments[0].storeAction = MTLStoreActionMultisampleResolve;
        d.colorAttachments[0].clearColor = MTLClearColorMake(0.3, 0.4, 0.6, 1);
        d.depthAttachment.texture = msD; d.depthAttachment.loadAction = MTLLoadActionClear;
        d.depthAttachment.storeAction = MTLStoreActionDontCare; d.depthAttachment.clearDepth = 1.0;
        id<MTLRenderCommandEncoder> re = [cb renderCommandEncoderWithDescriptor:d];
        [re setRenderPipelineState:fwdPS];
        [re setDepthStencilState:R->dsLess];
        def_bind_shading(R, re, &u);
        [re setFragmentTexture:R->detail atIndex:0];
        [re setFragmentSamplerState:R->detailSmp atIndex:2];
        def_draw(R, re, &u, YES);
        [re endEncoding];
        tonemap(cb, out ?: t, tonePS, res, res, 1.0f, 0.0f, 0.35f);
    };
    b.target = t; b.settle = 1; b.work = (double)W * H / 1e6;
    b.why = @"float shading and multisample resolve differ across GPUs";
    return b;
}

// ---------------------------------------------------------------------------------------------------------------
// particles

typedef struct { simd_float4x4 viewProj; simd_float4 eye, res; simd_uint4 cfg; simd_float4 sim; } PartU;

static PartU part_uniforms(uint32_t frame, NSUInteger W, NSUInteger H, NSUInteger N) {
    float t = frame / 120.0f, a = 0.3f + 0.1f * t;
    simd_float3 eye = {15 * cosf(a), 4.5f, 15 * sinf(a)};
    PartU u;
    memset(&u, 0, sizeof u);
    u.viewProj = simd_mul(m_persp(55.0f * (float)M_PI / 180.0f, (float)W / H, 0.1f, 100.0f),
                          m_look(eye, (simd_float3){0, 0, 0}, (simd_float3){0, 1, 0}));
    u.eye = (simd_float4){eye.x, eye.y, eye.z, 1};
    u.res = (simd_float4){(float)W, (float)H, 1.0f / W, 1.0f / H};
    u.cfg = (simd_uint4){(uint32_t)N, (uint32_t)gSprite, frame, 0};
    u.sim = (simd_float4){1.0f / 120.0f, t, 0, 0};
    return u;
}

static Bench *build_particles(double millions) {
    NSUInteger N = ((NSUInteger)llround(millions * 1e6) + 255) / 256 * 256;
    MTLPixelFormat hdr = hdr_format();
    Bench *b = bench(@"particles", [NSString stringWithFormat:@"%.2gM", N / 1e6],
                     @{@"particles": @(N), @"sprite_px": @(gSprite), @"blend": @"additive", @"hdr_format": fmt_name(hdr),
                       @"compute": @"integrate position/velocity (4 attractors, respawn)"});
    b.extra[@"uses"] = @[@"compute kernels with early return", @"device buffers read/write", @"point sprites (point_size, point_coord)",
                         @"discard_fragment", @"bool logic with isnan/any", @"thread reference parameters", @"constant arrays",
                         @"additive blending into RGBA16Float"];
    NSString *err = nil;
    id<MTLLibrary> lib = heavy_lib(@"particles", kMSLPart, &err);
    id<MTLComputePipelineState> initCS = hcomp(lib, @"part_init_cs", &err), updCS = hcomp(lib, @"part_update_cs", &err);
    id<MTLRenderPipelineState> partPS = hpipe(lib, @"part_vs", @"part_fs", (PCfg){.c0 = hdr, .blend = 2, .points = YES}, nil, &err);
    id<MTLRenderPipelineState> tonePS = hpipe(lib, @"fsq_vs", @"tonemap_fs", (PCfg){.c0 = MTLPixelFormatBGRA8Unorm}, nil, &err);
    if (err) return bench_fail(b, err);
    NSUInteger W = gW, H = gH;
    id<MTLBuffer> pos = [gDev newBufferWithLength:N * 16 options:MTLResourceStorageModePrivate];
    id<MTLBuffer> vel = [gDev newBufferWithLength:N * 16 options:MTLResourceStorageModePrivate];
    id<MTLTexture> hdrT = rt(hdr, W, H), t = target(W, H);
    if (!pos || !vel || !hdrT || !t) return bench_fail(b, @"particle buffer or target allocation failed");
    NSUInteger tg = MIN(MIN(initCS.maxTotalThreadsPerThreadgroup, updCS.maxTotalThreadsPerThreadgroup), 256u);
    MTLSize groups = MTLSizeMake((N + tg - 1) / tg, 1, 1), per = MTLSizeMake(tg, 1, 1);
    b.reset = ^(id<MTLCommandBuffer> cb) {
        PartU u = part_uniforms(0, W, H, N);
        id<MTLComputeCommandEncoder> ce = [cb computeCommandEncoder];
        [ce setComputePipelineState:initCS];
        [ce setBuffer:pos offset:0 atIndex:0]; [ce setBuffer:vel offset:0 atIndex:1];
        [ce setBytes:&u length:sizeof u atIndex:2];
        [ce dispatchThreadgroups:groups threadsPerThreadgroup:per];
        [ce endEncoding];
    };
    id<MTLCommandBuffer> cb0 = [gQ commandBuffer];
    b.reset(cb0);
    [cb0 commit]; [cb0 waitUntilCompleted];
    if (cb0.status != MTLCommandBufferStatusCompleted) return bench_fail(b, errs(@"particle init", cb0.error));
    b.encode = ^(id<MTLCommandBuffer> cb, id<MTLTexture> out, uint32_t frame) {
        PartU u = part_uniforms(frame, W, H, N);
        id<MTLComputeCommandEncoder> ce = [cb computeCommandEncoder];
        [ce setComputePipelineState:updCS];
        [ce setBuffer:pos offset:0 atIndex:0]; [ce setBuffer:vel offset:0 atIndex:1];
        [ce setBytes:&u length:sizeof u atIndex:2];
        [ce dispatchThreadgroups:groups threadsPerThreadgroup:per];
        [ce endEncoding];
        id<MTLRenderCommandEncoder> re = fs_begin(cb, hdrT, MTLLoadActionClear);
        [re setRenderPipelineState:partPS];
        [re setVertexBuffer:pos offset:0 atIndex:0]; [re setVertexBuffer:vel offset:0 atIndex:1];
        [re setVertexBytes:&u length:sizeof u atIndex:2];
        [re drawPrimitives:MTLPrimitiveTypePoint vertexStart:0 vertexCount:N];
        [re endEncoding];
        tonemap(cb, out ?: t, tonePS, hdrT, hdrT, 1.0f, 0.0f, 0.2f);
    };
    b.target = t; b.settle = 90; b.work = (double)N / 1e6; b.unit = @"Mparticle/s";
    b.why = @"float integration and float16 additive blending differ across GPUs";
    return b;
}

// ---------------------------------------------------------------------------------------------------------------
// mix: raymarch, deferred, particles back to back (a third of the mix time each), one presented window

static NSDictionary *run_mix(void) {
    NSArray *names = @[@"raymarch", @"deferred", @"particles"];
    double seg = gMixSeconds / 3;
    NSMutableArray *segs = [NSMutableArray array];
    long frames = 0, errors = 0;
    double secs = 0;
    for (int i = 0; i < 3; i++) {
        NSDictionary *r;
        @autoreleasepool {
            Bench *b = i == 0 ? build_raymarch([gSteps[0] unsignedIntegerValue])
                     : i == 1 ? build_deferred([gLights[0] unsignedIntegerValue], [gShadow[0] unsignedIntegerValue])
                              : build_particles([gParticles[0] doubleValue]);
            r = run_and_report(b, i == 0 ? gWarm : 0.0, seg);
        }
        NSMutableDictionary *m = [r mutableCopy];
        m[@"segment_of"] = @"mix";
        [segs addObject:m];
        summary(m);
        frames += [r[@"frames"] longValue]; secs += [r[@"seconds"] doubleValue]; errors += [r[@"cb_errors"] longValue];
    }
    NSDictionary *r = @{@"scene": @"mix", @"variant": [names componentsJoinedByString:@">"],
                        @"params": @{@"seconds": @(gMixSeconds), @"segment_seconds": @(round(seg * 1000) / 1000)},
                        @"size": [NSString stringWithFormat:@"%lux%lu", (unsigned long)gW, (unsigned long)gH],
                        @"segments": segs, @"frames": @(frames), @"seconds": @(round(secs * 1000) / 1000),
                        @"fps": @(secs > 0 ? round(frames / secs * 100) / 100 : 0), @"cb_errors": @(errors)};
    printf("mix      %s %ld frames in %.2f s, %.2f fps, err %ld\n", [r[@"size"] UTF8String], frames, secs,
           [r[@"fps"] doubleValue], errors);
    return r;
}

// ---------------------------------------------------------------------------------------------------------------
// present (offscreen mode only): a borderless window with a CAMetalLayer covering one display, the fill load ramped.

static NSDictionary *fail(NSString *scene, NSDictionary *params, NSString *what, NSError *e) {
    atomic_fetch_add(&gTotalErrors, 1);
    return @{@"scene": scene, @"params": params, @"error": [NSString stringWithFormat:@"%@: %@", what, e.localizedDescription ?: @"nil"]};
}

static NSDictionary *present_step(CAMetalLayer *ml, id<MTLRenderPipelineState> ps, NSUInteger N, double seconds,
                                  double period) {
    enum { CAP = 1 << 16 };
    __block double *pres = calloc(CAP, sizeof(double)), *gpu = calloc(CAP, sizeof(double)), *enc = calloc(CAP, sizeof(double));
    __block atomic_long errors = 0;
    dispatch_semaphore_t sem = dispatch_semaphore_create((long)gFIF);
    F4 tint[64];
    uint32_t s = 0x6a09e667u;
    for (NSUInteger i = 0; i < N; i++)
        tint[i] = (F4){{(lcg(&s) & 255) / 255.0f, (lcg(&s) & 255) / 255.0f, (lcg(&s) & 255) / 255.0f, 0.25f}};
    long n = 0, noDrawable = 0;
    double t0 = now(), tEnd = t0 + seconds, lastDone = t0;
    __block double *lastDoneP = &lastDone;
    while (now() < tEnd && n < CAP) {
        pump(0);
        dispatch_semaphore_wait(sem, DISPATCH_TIME_FOREVER);
        @autoreleasepool {
            double a = now();
            id<CAMetalDrawable> dr = [ml nextDrawable];
            if (!dr) { noDrawable++; dispatch_semaphore_signal(sem); continue; }
            long slot = n++;
            id<MTLCommandBuffer> cb = [gQ commandBuffer];
            id<MTLRenderCommandEncoder> re = [cb renderCommandEncoderWithDescriptor:rpd(dr.texture, 0.1, 0.1, 0.1)];
            [re setRenderPipelineState:ps];
            for (NSUInteger i = 0; i < N; i++) {
                [re setVertexBytes:&tint[i] length:sizeof(F4) atIndex:0];
                [re drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:6];
            }
            [re endEncoding];
            [dr addPresentedHandler:^(id<MTLDrawable> d) { pres[slot] = d.presentedTime; }];
            [cb presentDrawable:dr];
            [cb addCompletedHandler:^(id<MTLCommandBuffer> c) {
                if (c.status == MTLCommandBufferStatusError || c.error) atomic_fetch_add(&errors, 1);
                gpu[slot] = (c.GPUEndTime - c.GPUStartTime) * 1e3;
                double t = now(); if (t > *lastDoneP) *lastDoneP = t;
                dispatch_semaphore_signal(sem);
            }];
            [cb commit];
            enc[slot] = (now() - a) * 1e3;
        }
    }
    for (NSUInteger i = 0; i < gFIF; i++) dispatch_semaphore_wait(sem, DISPATCH_TIME_FOREVER);
    for (NSUInteger i = 0; i < gFIF; i++) dispatch_semaphore_signal(sem);
    pump(0.15);  // presented handlers of the last frames
    double *pt = malloc(sizeof(double) * (size_t)(n ? n : 1)); long m = 0;
    for (long i = 0; i < n; i++) if (pres[i] > 0) pt[m++] = pres[i];
    qsort(pt, (size_t)m, sizeof(double), cmpd);
    long within = 0, iv = m > 1 ? m - 1 : 0;
    double *ivl = malloc(sizeof(double) * (size_t)(iv ? iv : 1));
    for (long i = 0; i < iv; i++) { ivl[i] = (pt[i + 1] - pt[i]) * 1e3; if (ivl[i] <= period * 1.5e3) within++; }
    NSDictionary *ivd = dist(ivl, iv);
    double span = m > 1 ? pt[m - 1] - pt[0] : 0;
    double elapsed = lastDone - t0;
    NSDictionary *r = @{
        @"quads": @(N), @"seconds": @(round(elapsed * 1000) / 1000), @"frames": @(n),
        @"epoch_start": @(round(epoch(t0) * 1000) / 1000), @"epoch_end": @(round(epoch(lastDone) * 1000) / 1000),
        @"fps_completed": @(elapsed > 0 ? round(n / elapsed * 100) / 100 : 0),
        @"presented": @(m), @"fps_presented": @(span > 0 ? round((m - 1) / span * 100) / 100 : 0),
        @"interval_ms": ivd, @"within_one_period": @(iv ? round((double)within / iv * 10000) / 10000 : 0),
        @"encode_ms": dist(enc, n), @"gpu_ms": dist(gpu, n), @"cb_errors": @(errors), @"no_drawable": @(noDrawable),
        @"mpixel_per_s": @(elapsed > 0 ? round(N * ml.drawableSize.width * ml.drawableSize.height * n / elapsed / 1e4) / 100 : 0),
    };
    atomic_fetch_add(&gTotalErrors, errors);
    free(pt); free(ivl); free(gpu); free(enc);  // pres stays: a late presented handler may still write it
    return r;
}

static NSDictionary *scene_present(void) {
    [NSApplication sharedApplication];
    [NSApp setActivationPolicy:NSApplicationActivationPolicyRegular];
    [NSApp finishLaunching];
    NSArray<NSScreen *> *screens = [NSScreen screens];
    if (gDisplay >= screens.count)
        return @{@"scene": @"present", @"error": [NSString stringWithFormat:@"--display %lu: %lu screens", (unsigned long)gDisplay, (unsigned long)screens.count]};
    NSScreen *scr = screens[gDisplay];
    CGDirectDisplayID did = [scr.deviceDescription[@"NSScreenNumber"] unsignedIntValue];
    CGDisplayModeRef mode = CGDisplayCopyDisplayMode(did);
    double hz = mode ? CGDisplayModeGetRefreshRate(mode) : 0;
    NSString *hzFrom = @"CGDisplayModeGetRefreshRate";
    if (mode) CGDisplayModeRelease(mode);
    if (hz <= 0) { hz = (double)scr.maximumFramesPerSecond; hzFrom = @"NSScreen.maximumFramesPerSecond"; }
    if (hz <= 0) { hz = 60; hzFrom = @"default 60"; }
    double period = 1.0 / hz;
    NSRect fr = scr.frame;
    NSWindow *w = [[NSWindow alloc] initWithContentRect:fr styleMask:NSWindowStyleMaskBorderless
                                                backing:NSBackingStoreBuffered defer:NO screen:scr];
    [w setFrame:fr display:NO];
    w.level = NSMainMenuWindowLevel + 1; w.opaque = YES; w.backgroundColor = NSColor.blackColor;
    w.releasedWhenClosed = NO;
    CAMetalLayer *ml = [CAMetalLayer layer];
    ml.device = gDev; ml.pixelFormat = MTLPixelFormatBGRA8Unorm; ml.framebufferOnly = YES;
    ml.contentsScale = scr.backingScaleFactor; ml.opaque = YES; ml.maximumDrawableCount = 3;
    ml.drawableSize = CGSizeMake(fr.size.width * scr.backingScaleFactor, fr.size.height * scr.backingScaleFactor);
    NSView *v = w.contentView; v.layer = ml; v.wantsLayer = YES;
    [w makeKeyAndOrderFront:nil];
    [NSApp activateIgnoringOtherApps:YES];
    pump(0.5);
    NSError *e = nil;
    id<MTLRenderPipelineState> ps = mkpipe(@"fill_vs", @"fill_fs", MTLPixelFormatBGRA8Unorm, 1, NO, &e);
    if (!ps) { [w close]; return fail(@"present", @{}, @"pipeline", e); }
    double step = gSeconds / 2;
    NSUInteger ramp[] = {2, 4, 8, 16, 32, 64};
    NSMutableArray *modes = [NSMutableArray array];
    for (int sync = 1; sync >= 0; sync--) {
        ml.displaySyncEnabled = sync;
        present_step(ml, ps, 2, gWarm, period);  // warm-up, not reported
        NSMutableArray *steps = [NSMutableArray array];
        NSMutableDictionary *light = [present_step(ml, ps, 2, step, period) mutableCopy];
        light[@"step"] = @"light";
        [steps addObject:light];
        for (int i = 0; i < 6; i++) {
            pump(0.25);
            NSMutableDictionary *r = [present_step(ml, ps, ramp[i], step, period) mutableCopy];
            r[@"step"] = @"ramp";
            [steps addObject:r];
        }
        [modes addObject:@{@"displaySyncEnabled": @(sync), @"steps": steps}];
        for (NSDictionary *r in steps)
            printf("present  sync=%d %-5s quads=%-3lu %.0fx%.0f@%.0fHz: %7.2f fps presented, %5.1f%% within one period, "
                   "interval %.2f/%.2f ms, %7.2f fps completed, gpu %.3f/%.3f ms, err %ld\n",
                   sync, [r[@"step"] UTF8String], [r[@"quads"] unsignedLongValue], ml.drawableSize.width, ml.drawableSize.height, hz,
                   [r[@"fps_presented"] doubleValue], [r[@"within_one_period"] doubleValue] * 100,
                   [r[@"interval_ms"][@"median"] doubleValue], [r[@"interval_ms"][@"p99"] doubleValue],
                   [r[@"fps_completed"] doubleValue], [r[@"gpu_ms"][@"median"] doubleValue], [r[@"gpu_ms"][@"p99"] doubleValue],
                   [r[@"cb_errors"] longValue]);
        fflush(stdout);
    }
    long presented = 0;
    for (NSDictionary *m in modes) for (NSDictionary *r in m[@"steps"]) presented += [r[@"presented"] longValue];
    [w orderOut:nil]; [w close]; pump(0.1);
    return @{@"scene": @"present", @"display": @(gDisplay), @"display_id": @(did),
             @"points": [NSString stringWithFormat:@"%.0fx%.0f", fr.size.width, fr.size.height],
             @"drawable": [NSString stringWithFormat:@"%.0fx%.0f", ml.drawableSize.width, ml.drawableSize.height],
             @"refresh_hz": @(hz), @"refresh_from": hzFrom, @"step_seconds": @(step),
             @"timing_source": presented ? @"MTLDrawable addPresentedHandler presentedTime" :
                                           @"none: presentedTime was 0 for every frame (fps_completed only)",
             @"within_rule": @"presented-time spacing <= 1.5 refresh periods", @"modes": modes};
}

// ---------------------------------------------------------------------------------------------------------------
// Presenter for --mode window | fullscreen | fullscreen-native: one window for the whole run, every scene renders
// into its CAMetalLayer's drawables at the layer's drawable size (gW x gH).

#pragma clang diagnostic push
#pragma clang diagnostic ignored "-Wdeprecated-declarations"
static double host_s(uint64_t t) { return (double)t * gTB.numer / gTB.denom / 1e9; }
static CVReturn dl_cb(CVDisplayLinkRef l, const CVTimeStamp *inNow, const CVTimeStamp *inOut, CVOptionFlags fi,
                      CVOptionFlags *fo, void *ctx) {
    long i = atomic_fetch_add(&gDLN, 1);
    if (i < DLCAP) gDLT[i] = host_s(inOut->hostTime);
    return kCVReturnSuccess;
}
static BOOL dl_start(CGDirectDisplayID did) {
    mach_timebase_info(&gTB);
    gDLT = calloc(DLCAP, sizeof(double));
    if (CVDisplayLinkCreateWithCGDisplay(did, &gDL) != kCVReturnSuccess) { gDL = NULL; return NO; }
    CVDisplayLinkSetOutputCallback(gDL, dl_cb, NULL);
    if (CVDisplayLinkStart(gDL) != kCVReturnSuccess) { CVDisplayLinkRelease(gDL); gDL = NULL; return NO; }
    return YES;
}
static void dl_stop(void) {
    if (!gDL) return;
    CVDisplayLinkStop(gDL);
    CVDisplayLinkRelease(gDL);
    gDL = NULL;
}
#pragma clang diagnostic pop

static BOOL wait_fullscreen(BOOL want, double timeout) {
    double t0 = now();
    while ((((gWin.styleMask & NSWindowStyleMaskFullScreen) != 0) != want) && now() - t0 < timeout) pump(0.05);
    return ((gWin.styleMask & NSWindowStyleMaskFullScreen) != 0) == want;
}

// Returns nil, or why the presenter could not be set up.
static NSString *presenter_open(void) {
    [NSApplication sharedApplication];
    [NSApp setActivationPolicy:NSApplicationActivationPolicyRegular];
    [NSApp finishLaunching];
    NSArray<NSScreen *> *screens = [NSScreen screens];
    if (gDisplay >= screens.count)
        return [NSString stringWithFormat:@"--display %lu: %lu screens", (unsigned long)gDisplay, (unsigned long)screens.count];
    NSScreen *scr = screens[gDisplay];
    CGDirectDisplayID did = [scr.deviceDescription[@"NSScreenNumber"] unsignedIntValue];
    CGDisplayModeRef mode = CGDisplayCopyDisplayMode(did);
    double hz = mode ? CGDisplayModeGetRefreshRate(mode) : 0;
    size_t pw = mode ? CGDisplayModeGetPixelWidth(mode) : 0, ph = mode ? CGDisplayModeGetPixelHeight(mode) : 0;
    NSString *hzFrom = @"CGDisplayModeGetRefreshRate";
    if (mode) CGDisplayModeRelease(mode);
    if (hz <= 0) { hz = (double)scr.maximumFramesPerSecond; hzFrom = @"NSScreen.maximumFramesPerSecond"; }
    if (hz <= 0) { hz = 60; hzFrom = @"default 60"; }
    gHz = hz; gPeriod = 1.0 / hz;
    NSRect fr = scr.frame;
    if (!pw || !ph) { pw = (size_t)(fr.size.width * scr.backingScaleFactor); ph = (size_t)(fr.size.height * scr.backingScaleFactor); }
    NSWindowStyleMask sm = NSWindowStyleMaskTitled | NSWindowStyleMaskClosable | NSWindowStyleMaskMiniaturizable;
    NSRect cr;
    if ([gMode isEqual:@"window"]) {
        NSRect vf = scr.visibleFrame;
        double w = MIN(gWinW, vf.size.width), h = MIN(gWinH, vf.size.height - 40);
        cr = NSMakeRect(vf.origin.x + (vf.size.width - w) / 2, vf.origin.y + (vf.size.height - h) / 2, w, h);
    } else if ([gMode isEqual:@"fullscreen"]) {
        sm = NSWindowStyleMaskBorderless; cr = fr;
    } else {
        sm |= NSWindowStyleMaskResizable; cr = NSInsetRect(scr.visibleFrame, 80, 80);
    }
    gWin = [[NSWindow alloc] initWithContentRect:cr styleMask:sm backing:NSBackingStoreBuffered defer:NO];
    [gWin setFrame:[gWin frameRectForContentRect:cr] display:NO];
    gWin.title = @"gpubench"; gWin.releasedWhenClosed = NO; gWin.opaque = YES; gWin.backgroundColor = NSColor.blackColor;
    if ([gMode isEqual:@"fullscreen"]) gWin.level = NSMainMenuWindowLevel + 1;
    if ([gMode isEqual:@"fullscreen-native"]) gWin.collectionBehavior = NSWindowCollectionBehaviorFullScreenPrimary;
    gML = [CAMetalLayer layer];
    gML.device = gDev; gML.pixelFormat = MTLPixelFormatBGRA8Unorm; gML.framebufferOnly = YES; gML.opaque = YES;
    gML.maximumDrawableCount = 3; gML.displaySyncEnabled = gSync; gML.contentsScale = scr.backingScaleFactor;
    NSView *v = gWin.contentView;
    v.layer = gML; v.wantsLayer = YES;
    [gWin makeKeyAndOrderFront:nil];
    [NSApp activateIgnoringOtherApps:YES];
    pump(0.5);
    if ([gMode isEqual:@"fullscreen-native"]) {
        [gWin toggleFullScreen:nil];
        if (!wait_fullscreen(YES, 6.0)) { [gWin orderOut:nil]; return @"the full-screen transition did not complete within 6 s"; }
        pump(1.0);  // the transition's animation
    }
    if (!gWin.visible) return @"the window is not visible after ordering it front";
    NSSize pts = v.bounds.size;
    double scale = [gMode isEqual:@"fullscreen"] ? (double)pw / fr.size.width : gWin.backingScaleFactor;
    gML.contentsScale = scale;
    gW = (NSUInteger)llround(pts.width * scale); gH = (NSUInteger)llround(pts.height * scale);
    if (gW < 256 || gH < 256 || gW > 8192 || gH > 8192)
        return [NSString stringWithFormat:@"drawable %lux%lu outside 256..8192", (unsigned long)gW, (unsigned long)gH];
    gML.drawableSize = CGSizeMake(gW, gH);
    BOOL dl = dl_start(did);
    pump(0.25);
    gPresInfo = @{
        @"mode": gMode, @"sync": @(gSync), @"display": @(gDisplay), @"display_id": @(did), @"display_name": scr.localizedName ?: @"",
        @"builtin": @(CGDisplayIsBuiltin(did) != 0), @"refresh_hz": @(round(hz * 1000) / 1000), @"refresh_from": hzFrom,
        @"display_pixels": [NSString stringWithFormat:@"%zux%zu", pw, ph],
        @"display_points": [NSString stringWithFormat:@"%.0fx%.0f", fr.size.width, fr.size.height],
        @"window_points": [NSString stringWithFormat:@"%.0fx%.0f", pts.width, pts.height], @"scale": @(scale),
        @"drawable": [NSString stringWithFormat:@"%lux%lu", (unsigned long)gW, (unsigned long)gH],
        @"display_link": @(dl),
    };
    return nil;
}

static void presenter_close(void) {
    dl_stop();
    if (!gWin) return;
    if ([gMode isEqual:@"fullscreen-native"] && (gWin.styleMask & NSWindowStyleMaskFullScreen)) {
        [gWin toggleFullScreen:nil];
        wait_fullscreen(NO, 6.0);
    }
    [gWin orderOut:nil];
    [gWin close];
    pump(0.2);
}

// ---------------------------------------------------------------------------------------------------------------

static const char *kScenes[] = {"fill", "tris", "draws", "tex", "passes", "compute", "present",
                                "raymarch", "deferred", "particles", "msaa", "mix"};

static void usage(FILE *f) {
    fprintf(f,
            "usage: gpubench [--scene all|heavy|NAME[,NAME...]] [--size WxH] [--seconds S] [--frames-in-flight N]\n"
            "                [--mode offscreen|window|fullscreen|fullscreen-native] [--window-size WxH] [--sync on|off]\n"
            "                [--display N] [--steps L] [--lights L] [--shadow L] [--grid N] [--particles L] [--sprite PX]\n"
            "                [--samples L] [--metallib PATH] [--json PATH] [--dump DIR] | --list | --displays | --print-msl\n"
            "  all = fill tris draws tex passes compute; heavy = raymarch deferred particles msaa mix; present only when\n"
            "  named and only with --mode offscreen. L = comma list, one variant each.\n"
            "  defaults: --size 2880x1920 (offscreen; presented modes use the drawable size) --seconds 8 baseline / 10 heavy\n"
            "  (mix 2 x seconds, 20) --frames-in-flight 3 --mode offscreen --window-size 1280x800 --sync on --steps 64,128\n"
            "  --lights 64,256 --shadow 2048,4096 --grid 24 --particles 1,4 (millions) --sprite 4 --samples 4\n");
}

// The screens AppKit sees, in --display order (0 is the display with the menu bar).
static void displays(void) {
    [NSApplication sharedApplication];
    NSArray<NSScreen *> *screens = [NSScreen screens];
    for (NSUInteger i = 0; i < screens.count; i++) {
        NSScreen *s = screens[i];
        CGDirectDisplayID did = [s.deviceDescription[@"NSScreenNumber"] unsignedIntValue];
        CGDisplayModeRef m = CGDisplayCopyDisplayMode(did);
        printf("display %lu: id %u \"%s\" %.0fx%.0f points scale %.1f, mode %zux%zu px %.2f Hz, max %ld fps%s\n",
               (unsigned long)i, did, s.localizedName.UTF8String, s.frame.size.width, s.frame.size.height, s.backingScaleFactor,
               m ? CGDisplayModeGetPixelWidth(m) : 0, m ? CGDisplayModeGetPixelHeight(m) : 0, m ? CGDisplayModeGetRefreshRate(m) : 0,
               (long)s.maximumFramesPerSecond, CGDisplayIsBuiltin(did) ? ", built-in" : "");
        if (m) CGDisplayModeRelease(m);
    }
}

static void list(void) {
    puts("fill      N alpha-blended full-target quads per frame, gradient shader; N = 8, 32; Mpixel/s");
    puts("tris      instanced grid of small triangles with depth test; about 1 M and 4 M per frame; Mtriangle/s");
    puts("draws     2000 and 10000 draws per frame, setVertexBytes rect each, 16 textures, pipeline change every 64; draws/s");
    puts("tex       8 full-target quads each sampling its own 4096x4096 mipmapped texture, trilinear; Mpixel/s");
    puts("passes    50 offscreen passes 512..1024 (copy of the previous pass + 3 rects) and a 50-tile composite; passes/s");
    puts("compute   8 dispatches of a 2-D 16x16 kernel over a full-target RGBA8 texture, ping-pong; Mpixel/s");
    puts("present   window + CAMetalLayer on --display: fill N=2 (light), then N = 2 4 8 16 32 64; sync on, then off");
    puts("raymarch  full-target SDF ray march: repeated primitives, soft shadows, AO, 2 reflections; --steps 64,128; Mpixel/s");
    puts("deferred  --grid^2 instanced spheres/boxes (~445k tris at 24) + ground: shadow map (--shadow), MRT G-buffer,");
    puts("          --lights point lights + sun with 5x5 PCF, bloom (5 down, blur, 4 up), tone map; Mpixel/s");
    puts("particles --particles millions of additive point sprites (--sprite px), compute-integrated; Mparticle/s");
    puts("msaa      the deferred geometry forward-shaded with --samples x MSAA and a resolve (first --lights/--shadow)");
    puts("mix       raymarch -> deferred -> particles, first variant of each, back to back, 2 x --seconds (20 s)");
}

static NSArray<NSNumber *> *numlist(NSString *v, double lo, double hi, NSString *name) {
    NSMutableArray *a = [NSMutableArray array];
    for (NSString *p in [v componentsSeparatedByString:@","]) {
        double x = p.doubleValue;
        if (!(x >= lo && x <= hi)) die([NSString stringWithFormat:@"--%@: each value %g..%g", name, lo, hi]);
        [a addObject:@(x)];
    }
    if (!a.count || a.count > 8) die([NSString stringWithFormat:@"--%@: 1..8 values", name]);
    return a;
}
static void wxh(NSString *v, double *w, double *h, NSString *name) {
    NSArray *p = [v componentsSeparatedByString:@"x"];
    if (p.count != 2) die([NSString stringWithFormat:@"--%@ WxH", name]);
    *w = [p[0] doubleValue]; *h = [p[1] doubleValue];
}

int main(int argc, char **argv) {
    @autoreleasepool {
        setvbuf(stdout, NULL, _IOLBF, 0);
        NSString *scenes = @"all", *jsonPath = nil, *metallib = nil;
        gSteps = @[@64, @128]; gLights = @[@64, @256]; gShadow = @[@2048, @4096]; gParticles = @[@1, @4]; gSamples = @[@4];
        for (int i = 1; i < argc; i++) {
            NSString *a = @(argv[i]);
            NSString *v = i + 1 < argc ? @(argv[i + 1]) : nil;
            if ([a isEqual:@"--list"]) { list(); return 0; }
            if ([a isEqual:@"--print-msl"]) {
                fputs(kMSL, stdout); fputs(kMSLHeavyCommon, stdout); fputs(kMSLRay, stdout); fputs(kMSLDef, stdout);
                fputs(kMSLPart, stdout);
                return 0;
            }
            if ([a isEqual:@"--displays"]) { displays(); return 0; }
            if ([a isEqual:@"-h"] || [a isEqual:@"--help"]) { usage(stdout); return 0; }
            if ([a isEqual:@"--debug-sky-depth"]) { gDebugSkyDepth = YES; continue; }
            if (!v) { usage(stderr); return 2; }
            i++;
            double w, h;
            if ([a isEqual:@"--scene"]) scenes = v;
            else if ([a isEqual:@"--json"]) jsonPath = v;
            else if ([a isEqual:@"--metallib"]) metallib = v;
            else if ([a isEqual:@"--seconds"]) { gSeconds = v.doubleValue; gSecondsSet = YES; }
            else if ([a isEqual:@"--frames-in-flight"]) gFIF = (NSUInteger)v.integerValue;
            else if ([a isEqual:@"--display"]) gDisplay = (NSUInteger)v.integerValue;
            else if ([a isEqual:@"--size"]) { wxh(v, &w, &h, @"size"); gW = (NSUInteger)w; gH = (NSUInteger)h; }
            else if ([a isEqual:@"--window-size"]) { wxh(v, &gWinW, &gWinH, @"window-size"); }
            else if ([a isEqual:@"--mode"]) gMode = v;
            else if ([a isEqual:@"--sync"]) {
                if (![v isEqual:@"on"] && ![v isEqual:@"off"]) die(@"--sync on|off");
                gSync = [v isEqual:@"on"];
            }
            else if ([a isEqual:@"--steps"]) gSteps = numlist(v, 8, 1024, @"steps");
            else if ([a isEqual:@"--lights"]) gLights = numlist(v, 1, 4096, @"lights");
            else if ([a isEqual:@"--shadow"]) gShadow = numlist(v, 256, 8192, @"shadow");
            else if ([a isEqual:@"--grid"]) gGrid = (NSUInteger)numlist(v, 2, 96, @"grid")[0].integerValue;
            else if ([a isEqual:@"--particles"]) gParticles = numlist(v, 0.01, 16, @"particles");
            else if ([a isEqual:@"--sprite"]) gSprite = (NSUInteger)numlist(v, 1, 64, @"sprite")[0].integerValue;
            else if ([a isEqual:@"--samples"]) gSamples = numlist(v, 2, 8, @"samples");
            else if ([a isEqual:@"--dump"]) gDumpDir = v;
            else { usage(stderr); return 2; }
        }
        if (gSeconds < 1 || gSeconds > 60) die(@"--seconds must be 1..60 (a bounded measurement)");
        if (gFIF < 1 || gFIF > 8) die(@"--frames-in-flight must be 1..8");
        if (gW < 256 || gH < 256 || gW > 8192 || gH > 8192) die(@"--size: each side 256..8192");
        if (gWinW < 320 || gWinH < 240 || gWinW > 8192 || gWinH > 8192) die(@"--window-size: 320x240..8192x8192 points");
        NSArray *modes = @[@"offscreen", @"window", @"fullscreen", @"fullscreen-native"];
        if (![modes containsObject:gMode]) die(@"--mode offscreen|window|fullscreen|fullscreen-native");
        gPresented = ![gMode isEqual:@"offscreen"];
        gHeavySeconds = gSecondsSet ? gSeconds : 10.0;
        gMixSeconds = gSecondsSet ? MIN(2 * gSeconds, 60.0) : 20.0;
        NSMutableArray *want = [NSMutableArray array];
        for (NSString *s in [scenes componentsSeparatedByString:@","]) {
            if ([s isEqual:@"all"]) [want addObjectsFromArray:@[@"fill", @"tris", @"draws", @"tex", @"passes", @"compute"]];
            else if ([s isEqual:@"heavy"]) [want addObjectsFromArray:@[@"raymarch", @"deferred", @"particles", @"msaa", @"mix"]];
            else {
                BOOL ok = NO;
                for (size_t k = 0; k < sizeof kScenes / sizeof *kScenes; k++) ok |= [s isEqual:@(kScenes[k])];
                if (!ok) die([NSString stringWithFormat:@"unknown scene %@ (--list)", s]);
                [want addObject:s];
            }
        }
        if (gPresented && [want containsObject:@"present"])
            die(@"present opens its own full-display window: run it with --mode offscreen (or use fill with --mode)");
        gActivity = [[NSProcessInfo processInfo]
            beginActivityWithOptions:NSActivityUserInitiated | NSActivityLatencyCritical reason:@"gpubench"];
        double tRun = now();
        gDev = MTLCreateSystemDefaultDevice();
        if (!gDev) die(@"MTLCreateSystemDefaultDevice returned nil");
        gQ = [gDev newCommandQueue];
        gCpuStorage = gDev.hasUnifiedMemory ? MTLStorageModeShared : MTLStorageModeManaged;
        gLibs = [NSMutableDictionary dictionary]; gLibMs = [NSMutableDictionary dictionary];
        NSError *e = nil;
        double c0 = now();
        if (metallib && gDebugSkyDepth) die(@"--debug-sky-depth needs the run-time MSL source, not --metallib");
        if (metallib) { gLib = [gDev newLibraryWithURL:[NSURL fileURLWithPath:metallib] error:&e]; gMetallibMode = YES; }
        else {
            MTLCompileOptions *co = [MTLCompileOptions new];
            co.languageVersion = MTLLanguageVersion2_4;
            gLib = [gDev newLibraryWithSource:@(kMSL) options:co error:&e];
        }
        double compileMs = (now() - c0) * 1e3;
        if (!gLib) die([NSString stringWithFormat:@"library (%@): %@", metallib ?: @"source", e.localizedDescription]);
        struct utsname un; uname(&un);
        MTLSize mt = gDev.maxThreadsPerThreadgroup;
        NSDictionary *dev = @{
            @"name": gDev.name, @"registry_id": [NSString stringWithFormat:@"0x%llx", gDev.registryID],
            @"class": NSStringFromClass([(NSObject *)gDev class]), @"unified_memory": @(gDev.hasUnifiedMemory),
            @"low_power": @(gDev.isLowPower), @"max_threads_per_threadgroup": @[@(mt.width), @(mt.height), @(mt.depth)],
            @"family_mac2": @([gDev supportsFamily:MTLGPUFamilyMac2]), @"family_metal3": @([gDev supportsFamily:MTLGPUFamilyMetal3]),
            @"family_common3": @([gDev supportsFamily:MTLGPUFamilyCommon3]), @"family_apple7": @([gDev supportsFamily:MTLGPUFamilyApple7]),
            @"read_write_texture_tier": @(gDev.readWriteTextureSupport), @"argument_buffers_tier": @(gDev.argumentBuffersSupport),
            @"sample_counts": @{@"2": @([gDev supportsTextureSampleCount:2]), @"4": @([gDev supportsTextureSampleCount:4]),
                                @"8": @([gDev supportsTextureSampleCount:8])},
            @"hdr_format": fmt_name(hdr_format()),
        };
        NSString *presErr = nil;
        if (gPresented) presErr = presenter_open();
        printf("gpubench %s: %s (%s, registry 0x%llx) on %s %s, library %s %.0f ms, size %lux%lu, mode %s%s\n", GPUBENCH_VERSION,
               gDev.name.UTF8String, NSStringFromClass([(NSObject *)gDev class]).UTF8String, gDev.registryID, un.machine,
               [NSProcessInfo processInfo].operatingSystemVersionString.UTF8String, metallib ? "metallib" : "source",
               compileMs, (unsigned long)gW, (unsigned long)gH, gMode.UTF8String,
               gPresented ? (gSync ? " sync on" : " sync off") : "");
        if (gPresInfo)
            printf("presenter: display %lu \"%s\" %s px %.3f Hz (%s), window %s points, drawable %s, display link %s\n",
                   (unsigned long)gDisplay, [gPresInfo[@"display_name"] UTF8String], [gPresInfo[@"display_pixels"] UTF8String],
                   [gPresInfo[@"refresh_hz"] doubleValue], [gPresInfo[@"refresh_from"] UTF8String],
                   [gPresInfo[@"window_points"] UTF8String], [gPresInfo[@"drawable"] UTF8String],
                   [gPresInfo[@"display_link"] boolValue] ? "on" : "unavailable");
        NSMutableArray *results = [NSMutableArray array];
        if (presErr) {
            atomic_fetch_add(&gTotalErrors, 1);
            printf("gpubench: presenter: %s\n", presErr.UTF8String);
            [results addObject:@{@"scene": @"presenter", @"error": presErr}];
            want = [NSMutableArray array];
        }
        double hs = gHeavySeconds;
        for (NSString *s in want) {
            if ([s isEqual:@"mix"]) { [results addObject:run_mix()]; continue; }
            if ([s isEqual:@"present"]) {
                NSDictionary *r;
                @autoreleasepool { r = scene_present(); }
                [results addObject:r];
                continue;
            }
            NSMutableArray<Bench *(^)(void)> *vs = [NSMutableArray array];
            double secs = gSeconds;
            if ([s isEqual:@"fill"]) { [vs addObject:^{ return build_fill(8); }]; [vs addObject:^{ return build_fill(32); }]; }
            else if ([s isEqual:@"tris"]) { [vs addObject:^{ return build_tris(1u << 20); }]; [vs addObject:^{ return build_tris(4u << 20); }]; }
            else if ([s isEqual:@"draws"]) { [vs addObject:^{ return build_draws(2000); }]; [vs addObject:^{ return build_draws(10000); }]; }
            else if ([s isEqual:@"tex"]) [vs addObject:^{ return build_tex(); }];
            else if ([s isEqual:@"passes"]) [vs addObject:^{ return build_passes(); }];
            else if ([s isEqual:@"compute"]) [vs addObject:^{ return build_compute(); }];
            else {
                secs = hs;
                if ([s isEqual:@"raymarch"])
                    for (NSNumber *n in gSteps) [vs addObject:^{ return build_raymarch(n.unsignedIntegerValue); }];
                else if ([s isEqual:@"deferred"])
                    for (NSUInteger i = 0; i < gLights.count; i++) {
                        NSUInteger l = gLights[i].unsignedIntegerValue, sh = gShadow[MIN(i, gShadow.count - 1)].unsignedIntegerValue;
                        [vs addObject:^{ return build_deferred(l, sh); }];
                    }
                else if ([s isEqual:@"particles"])
                    for (NSNumber *n in gParticles) [vs addObject:^{ return build_particles(n.doubleValue); }];
                else if ([s isEqual:@"msaa"])
                    for (NSNumber *n in gSamples) [vs addObject:^{ return build_msaa(n.unsignedIntegerValue); }];
            }
            for (Bench *(^mk)(void) in vs) {
                NSDictionary *r;
                @autoreleasepool { r = run_and_report(mk(), gWarm, secs); }
                [results addObject:r];
                summary(r);
            }
        }
        if (gPresented) presenter_close();
        long errs = atomic_load(&gTotalErrors);
        double total = now() - tRun;
        printf("gpubench done: %.1f s, errors %ld\n", total, errs);
        if (jsonPath) {
            NSDateFormatter *df = [NSDateFormatter new];
            df.dateFormat = @"yyyy-MM-dd'T'HH:mm:ss'Z'"; df.timeZone = [NSTimeZone timeZoneWithAbbreviation:@"UTC"];
            df.locale = [NSLocale localeWithLocaleIdentifier:@"en_US_POSIX"];
            NSMutableDictionary *opts = [@{
                @"size": [NSString stringWithFormat:@"%lux%lu", (unsigned long)gW, (unsigned long)gH],
                @"seconds": @(gSeconds), @"heavy_seconds": @(gHeavySeconds), @"mix_seconds": @(gMixSeconds),
                @"warmup_seconds": @(gWarm), @"frames_in_flight": @(gFIF), @"scenes": want, @"display": @(gDisplay),
                @"mode": gMode, @"sync": @(gSync), @"window_size": [NSString stringWithFormat:@"%.0fx%.0f", gWinW, gWinH],
                @"steps": gSteps, @"lights": gLights, @"shadow": gShadow, @"grid": @(gGrid), @"particles_millions": gParticles,
                @"sprite_px": @(gSprite), @"samples": gSamples,
            } mutableCopy];
            NSMutableDictionary *doc = [@{
                @"tool": @"gpubench", @"version": @GPUBENCH_VERSION, @"utc": [df stringFromDate:[NSDate date]],
                @"machine": @(un.machine), @"os": [NSProcessInfo processInfo].operatingSystemVersionString,
                @"pid": @(getpid()), @"device": dev,
                @"library": @{@"from": metallib ? @"metallib" : @"source", @"path": metallib ?: @"", @"compile_ms": @(round(compileMs)),
                              @"language_version": metallib ? @"(as built)" : @"2.4", @"heavy_compile_ms": gLibMs},
                @"options": opts, @"results": results, @"errors": @(errs), @"total_seconds": @(round(total * 10) / 10),
                @"ok": @(errs == 0),
            } mutableCopy];
            if (gPresInfo) doc[@"presenter"] = gPresInfo;
            NSData *d = [NSJSONSerialization dataWithJSONObject:doc options:NSJSONWritingPrettyPrinted | NSJSONWritingSortedKeys error:&e];
            if (!d) die([NSString stringWithFormat:@"json: %@", e.localizedDescription]);
            NSString *tmp = [jsonPath stringByAppendingString:@".tmp"];
            if (![d writeToFile:tmp atomically:NO] || rename(tmp.fileSystemRepresentation, jsonPath.fileSystemRepresentation))
                die([NSString stringWithFormat:@"cannot write %@", jsonPath]);
        }
        return errs ? 1 : 0;
    }
}
