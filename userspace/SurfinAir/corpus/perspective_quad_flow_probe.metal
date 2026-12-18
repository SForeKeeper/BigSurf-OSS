#include <metal_stdlib>
using namespace metal;
struct Input {
    float2 texcoord0A_per [[center_perspective]];
    half4 color_per [[center_perspective]];
};
fragment half4 probe_clear() { return half4(0, 0, 0, 1); }
fragment half4 probe_discard(Input in [[stage_in]], float4 position [[position]]) {
    half2 h = half2(in.texcoord0A_per);
    half4 value = half4(dfdx(h), dfdy(h));
    if ((uint(position.x) % 3) == 0) discard_fragment();
    return value;
}
fragment half4 probe_select(Input in [[stage_in]]) {
    half2 h = half2(in.texcoord0A_per);
    if (h.x > half(0.5)) h = h.yx;
    return half4(dfdx(h), dfdy(h));
}
fragment half4 probe_loop(Input in [[stage_in]]) {
    half2 h = half2(in.texcoord0A_per);
    uint count = uint(abs(float(h.x)) * 4.0f) & 3;
    for (uint i = 0; i < count; i++) h *= half(0.5);
    return half4(dfdx(h), dfdy(h));
}
fragment half4 probe_discard_varying(Input in [[stage_in]]) {
    half2 h = half2(in.texcoord0A_per);
    half4 value = half4(dfdx(h), dfdy(h));
    if (h.x > half(0.5)) discard_fragment();
    return value;
}
fragment half4 probe_position_select(Input in [[stage_in]], float4 position [[position]]) {
    half2 h = half2(in.texcoord0A_per);
    if ((uint(position.x) % 3) == 0) h = h.yx;
    return half4(dfdx(h), dfdy(h));
}
fragment half4 probe_uniform_discard(Input in [[stage_in]], constant uint &enable [[buffer(13)]]) {
    half2 h = half2(in.texcoord0A_per);
    half4 value = half4(dfdx(h), dfdy(h));
    if (enable && h.x > half(0.5)) discard_fragment();
    return value;
}
fragment half4 probe_uniform_branch(Input in [[stage_in]], constant uint &enable [[buffer(13)]]) {
    half2 h = half2(in.texcoord0A_per);
    if (enable) {
        if (h.x > half(0.5)) discard_fragment();
        return half4(h, 0, 1);
    }
    return half4(dfdx(h), dfdy(h));
}
fragment half4 probe_loop_value(Input in [[stage_in]]) {
    half2 h = half2(in.texcoord0A_per);
    uint count = uint(abs(float(h.x)) * 4.0f) & 3;
    for (uint i = 0; i < count; i++) h *= half(0.5);
    return half4(h, half(count), 1);
}
fragment half4 probe_predicated_value(Input in [[stage_in]]) {
    half2 h = half2(in.texcoord0A_per);
    uint count = uint(abs(float(h.x)) * 4.0f) & 3;
    h *= count > 0 ? half(0.5) : half(1);
    h *= count > 1 ? half(0.5) : half(1);
    h *= count > 2 ? half(0.5) : half(1);
    return half4(h, half(count), 1);
}
fragment half4 probe_predicated_derivative(Input in [[stage_in]]) {
    half2 h = half2(in.texcoord0A_per);
    uint count = uint(abs(float(h.x)) * 4.0f) & 3;
    h *= count > 0 ? half(0.5) : half(1);
    h *= count > 1 ? half(0.5) : half(1);
    h *= count > 2 ? half(0.5) : half(1);
    return half4(dfdx(h), dfdy(h));
}

// Matched discard controls with an actual attachment read. The clear draw
// makes previous.rgb zero, retaining the earlier derivative/value oracle.
fragment half4 probe_fetch_discard(Input in [[stage_in]], constant uint &enable [[buffer(13)]], half4 previous [[color(0)]]) {
    half2 h=half2(in.texcoord0A_per);
    half4 value=half4(dfdx(h),dfdy(h));
    if(enable && h.x>half(0.5))discard_fragment();
    return half4(value.xyz+previous.xyz,value.w);
}
fragment half4 probe_fetch_branch(Input in [[stage_in]], constant uint &enable [[buffer(13)]], half4 previous [[color(0)]]) {
    half2 h=half2(in.texcoord0A_per);
    if(enable) {
        if(h.x>half(0.5))discard_fragment();
        return half4(half3(h,0)+previous.xyz,1);
    }
    half4 value=half4(dfdx(h),dfdy(h));
    return half4(value.xyz+previous.xyz,value.w);
}
