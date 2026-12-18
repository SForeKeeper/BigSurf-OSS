// #938: texture and sampler array arguments in the form of Apple's Metal HUD text shader (a per-vertex flat index
// into array<texture2d, 3>), with a uniform, a constant and a sampler-array index. Self-written; see
// TextureArrayPipelineTests.m.
#include <metal_stdlib>
using namespace metal;
struct VIn { float2 position [[attribute(0)]]; float2 uv [[attribute(1)]]; uint color [[attribute(2)]]; uint index [[attribute(3)]]; };
struct VOut { float4 position [[position]]; float2 uv; float4 color; uint index [[flat]]; };
vertex VOut ta_vertex(VIn in [[stage_in]], constant float4x4 &m [[buffer(1)]]) {
    VOut o; o.position = m * float4(in.position, 0, 1); o.uv = in.uv; o.color = unpack_unorm4x8_to_float(in.color); o.index = in.index;
    return o;
}
fragment float4 ta_varying(VOut in [[stage_in]], array<texture2d<float>, 3> t [[texture(0)]]) {
    constexpr sampler s(filter::linear, address::clamp_to_edge);
    return t[in.index].sample(s, in.uv) * in.color;
}
fragment float4 ta_uniform(VOut in [[stage_in]], array<texture2d<float>, 3> t [[texture(0)]], constant uint &k [[buffer(0)]]) {
    constexpr sampler s(filter::nearest);
    return t[k].sample(s, in.uv);
}
fragment float4 ta_constant(VOut in [[stage_in]], array<texture2d<float>, 3> t [[texture(0)]]) {
    constexpr sampler s(filter::nearest);
    return t[2].sample(s, in.uv) + t[0].read(uint2(0));
}
fragment float4 ta_samplers(VOut in [[stage_in]], texture2d<float> t [[texture(0)]], array<sampler, 2> s [[sampler(0)]]) {
    return t.sample(s[in.index & 1], in.uv);
}
