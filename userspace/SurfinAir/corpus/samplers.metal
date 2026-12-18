#include <metal_stdlib>
using namespace metal;
struct Raster { float4 position [[position]]; float2 uv; };
vertex Raster fullscreen(uint i [[vertex_id]]) {
    const float2 p[] = {float2(-1, -1), float2(3, -1), float2(-1, 3)};
    return Raster{float4(p[i], 0, 1), float2((p[i].x+1)*0.5f, (1-p[i].y)*0.5f)};
}
fragment float4 nearest_edge(Raster in [[stage_in]], texture2d<float> image [[texture(0)]]) {
    constexpr sampler s(coord::normalized, address::clamp_to_edge, filter::nearest);
    return image.sample(s, in.uv * 3.0f - 1.0f);
}
fragment float4 nearest_repeat(Raster in [[stage_in]], texture2d<float> image [[texture(0)]]) {
    constexpr sampler s(coord::normalized, address::repeat, filter::nearest);
    return image.sample(s, in.uv * 3.0f - 1.0f);
}
fragment float4 nearest_mirror(Raster in [[stage_in]], texture2d<float> image [[texture(0)]]) {
    constexpr sampler s(coord::normalized, address::mirrored_repeat, filter::nearest);
    return image.sample(s, in.uv * 3.0f - 1.0f);
}
fragment float4 nearest_zero(Raster in [[stage_in]], texture2d<float> image [[texture(0)]]) {
    constexpr sampler s(coord::normalized, address::clamp_to_zero, filter::nearest);
    return image.sample(s, in.uv * 3.0f - 1.0f);
}
fragment float4 linear_edge(Raster in [[stage_in]], texture2d<float> image [[texture(0)]]) {
    constexpr sampler s(coord::normalized, address::clamp_to_edge, filter::linear);
    return image.sample(s, in.uv);
}
