#include <metal_stdlib>
using namespace metal;
// #105 N4: texture kinds beyond 1D/2D/3D colour textures. Each fragment reads its per-pixel inputs from buffer 0
// (64 x 8 targets) so the oracle can place layers, depths and directions exactly.

struct Raster { float4 position [[position]]; float2 uv; };
vertex Raster fullscreen(uint i [[vertex_id]]) {
    const float2 p[] = {float2(-1, -1), float2(3, -1), float2(-1, 3)};
    Raster r;
    r.position = float4(p[i], 0, 1);
    r.uv = float2((p[i].x + 1) * 0.5f, (1 - p[i].y) * 0.5f);
    return r;
}

static float4 input(constant float4 *coords, Raster in) { return coords[uint(in.position.y) * 64 + uint(in.position.x)]; }

// texture2d_array: coordinate .xy, slice .z (an unsigned index; beyond the last slice it clamps).
fragment half4 array_sample_float(Raster in [[stage_in]], constant float4 *coords [[buffer(0)]],
                                  texture2d_array<float> image [[texture(3)]], sampler state [[sampler(1)]]) {
    float4 c = input(coords, in);
    return half4(image.sample(state, c.xy, uint(c.z)));
}
fragment half4 array_sample_half(Raster in [[stage_in]], constant float4 *coords [[buffer(0)]],
                                 texture2d_array<half> image [[texture(3)]], sampler state [[sampler(1)]]) {
    float4 c = input(coords, in);
    return image.sample(state, c.xy, uint(c.z));
}
fragment half4 array_sample_level(Raster in [[stage_in]], constant float4 *coords [[buffer(0)]],
                                  texture2d_array<float> image [[texture(3)]], sampler state [[sampler(1)]]) {
    float4 c = input(coords, in);
    return half4(image.sample(state, c.xy, uint(c.z), level(c.w)));
}
fragment half4 array_read(Raster in [[stage_in]], constant float4 *coords [[buffer(0)]],
                          texture2d_array<float> image [[texture(3)]]) {
    float4 c = input(coords, in);
    return half4(image.read(uint2(c.xy), uint(c.z), uint(c.w)));
}
fragment half4 array_gather(Raster in [[stage_in]], constant float4 *coords [[buffer(0)]],
                            texture2d_array<float> image [[texture(3)]], sampler state [[sampler(1)]]) {
    float4 c = input(coords, in);
    return half4(image.gather(state, c.xy, uint(c.z), int2(0), component::y));
}
fragment half4 array_size(Raster in [[stage_in]], texture2d_array<float> image [[texture(3)]]) {
    uint level = uint(in.position.x) % 2;
    return half4(image.get_width(level), image.get_height(level), image.get_array_size(), image.get_num_mip_levels());
}

// depth2d: read(coord, lod) returns the depth; .y and .z carry the texel coordinate for the oracle.
fragment half4 depth_read(Raster in [[stage_in]], constant float4 *coords [[buffer(0)]], depth2d<float> image [[texture(3)]]) {
    float4 c = input(coords, in);
    return half4(image.read(uint2(c.xy), uint(c.w)), c.x, c.y, 1);
}
// sample_compare with the sampler's comparison function (nearest filtering: each result is 0 or 1).
fragment half4 depth_compare(Raster in [[stage_in]], constant float4 *coords [[buffer(0)]], depth2d<float> image [[texture(3)]],
                             sampler state [[sampler(1)]]) {
    float4 c = input(coords, in);
    return half4(image.sample_compare(state, c.xy, c.z), image.sample_compare(state, c.xy, c.z, level(0)), c.z, 1);
}
fragment half4 depth_sample(Raster in [[stage_in]], constant float4 *coords [[buffer(0)]], depth2d<float> image [[texture(3)]],
                            sampler state [[sampler(1)]]) {
    float4 c = input(coords, in);
    return half4(image.sample(state, c.xy), image.gather(state, c.xy).w, 0, 1);
}

// texturecube: direction .xyz, explicit level .w (negative: implicit LOD).
fragment half4 cube_sample(Raster in [[stage_in]], constant float4 *coords [[buffer(0)]], texturecube<float> image [[texture(3)]],
                           sampler state [[sampler(1)]]) {
    float4 c = input(coords, in);
    return half4(c.w < 0 ? image.sample(state, c.xyz) : image.sample(state, c.xyz, level(c.w)));
}
