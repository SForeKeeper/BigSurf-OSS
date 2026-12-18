#include <metal_stdlib>
using namespace metal;
// #105 N4: pixel-coordinate samplers (MTLSamplerDescriptor.normalizedCoordinates = NO, constexpr coord::pixel). The
// Metal plugin binds a normalized sampler for such a state and the shader addresses the texels itself (CoreDisplay's
// GPUPass and TextureCopy, MPSImage's sum_rgba_columns). Each fragment reads its coordinate from buffer 0 (64 x 8
// targets); the kernel reads one per thread.

struct Raster { float4 position [[position]]; float2 uv; };
vertex Raster fullscreen(uint i [[vertex_id]]) {
    const float2 p[] = {float2(-1, -1), float2(3, -1), float2(-1, 3)};
    Raster r;
    r.position = float4(p[i], 0, 1);
    r.uv = float2((p[i].x + 1) * 0.5f, (1 - p[i].y) * 0.5f);
    return r;
}

static float4 input(constant float4 *coords, Raster in) { return coords[uint(in.position.y) * 64 + uint(in.position.x)]; }

// A bound sampler: coordinate .xy in texels.
fragment half4 pixel_sample(Raster in [[stage_in]], constant float4 *coords [[buffer(0)]],
                            texture2d<float> image [[texture(3)]], sampler state [[sampler(1)]]) {
    return half4(image.sample(state, input(coords, in).xy));
}
// With a texel offset, as sum_rgba_columns samples.
fragment half4 pixel_sample_offset(Raster in [[stage_in]], constant float4 *coords [[buffer(0)]],
                                   texture2d<float> image [[texture(3)]], sampler state [[sampler(1)]]) {
    return half4(image.sample(state, input(coords, in).xy, int2(-1, 2)));
}
// A constexpr pixel-coordinate sampler, as CoreDisplay's TextureCopy declares it.
fragment half4 pixel_constexpr(Raster in [[stage_in]], constant float4 *coords [[buffer(0)]],
                               texture2d<float> image [[texture(3)]]) {
    constexpr sampler copy(coord::pixel, filter::linear, address::clamp_to_edge);
    return half4(image.sample(copy, input(coords, in).xy));
}
// filter::bicubic, as WallpaperSequoiaExtension's drawFragment declares it (normalized coordinates, clamp to edge, a
// half texture): coordinate .xy in texels over the 8x4 texture's size.
fragment half4 bicubic_constexpr(Raster in [[stage_in]], constant float4 *coords [[buffer(0)]],
                                 texture2d<half> image [[texture(3)]]) {
    constexpr sampler cubic(filter::bicubic, address::clamp_to_edge);
    return image.sample(cubic, input(coords, in).xy / float2(8, 4));
}
// filter::bicubic through coord::pixel, in a kernel.
kernel void bicubic_pixel_kernel(texture2d<float> image [[texture(0)]], constant float4 *coords [[buffer(0)]],
                                 device float4 *out [[buffer(1)]], uint tid [[thread_position_in_grid]]) {
    constexpr sampler cubic(coord::pixel, filter::bicubic, address::clamp_to_edge);
    out[tid] = image.sample(cubic, coords[tid].xy);
}
// A kernel: the sample at the thread's coordinate and the one a texel row below (offset (0, 1)).
kernel void pixel_kernel(texture2d<float> image [[texture(0)]], sampler state [[sampler(0)]],
                         constant float4 *coords [[buffer(0)]], device float4 *out [[buffer(1)]],
                         uint tid [[thread_position_in_grid]]) {
    const float2 c = coords[tid].xy;
    out[2 * tid] = image.sample(state, c);
    out[2 * tid + 1] = image.sample(state, c, int2(0, 1));
}
