#include <metal_stdlib>
using namespace metal;
struct Linear {float4 position [[position]]; float4 value [[center_no_perspective]];};
struct Flat {float4 position [[position]]; float4 value [[flat]];};
float4 position(uint i) {const float2 p[]={float2(-1,-1),float2(3,-1),float2(-1,3)};return float4(p[i],0,1);}
vertex Linear linear_vertex(uint i [[vertex_id]],constant float4 *values [[buffer(0)]]) {return {position(i),values[0]};}
vertex Flat flat_vertex(uint i [[vertex_id]],constant float4 *values [[buffer(0)]]) {return {position(i),values[0]};}
fragment half4 linear_half(Linear in [[stage_in]]) {return half4(in.value);}
fragment half4 arithmetic_half(Linear in [[stage_in]],constant float4 *scale [[buffer(1)]]) {return half4(in.value*scale[0]);}
fragment half4 uniform_half(constant float4 *values [[buffer(0)]]) {return half4(values[0]);}
fragment half4 flat_half(Flat in [[stage_in]]) {return half4(in.value);}

struct Perspective {float4 position [[position]];float4 value [[center_perspective]];};
vertex Perspective perspective_vertex(uint i [[vertex_id]],constant float4 *values [[buffer(0)]]) {
    float w=float(1u<<i);float4 p=position(i);p.xy*=w;p.w=w;return {p,values[0]};
}
fragment half4 perspective_half(Perspective in [[stage_in]]) {return half4(in.value);}
fragment half4 perspective_arithmetic_half(Perspective in [[stage_in]],constant float4 *scale [[buffer(1)]]) {return half4(in.value*scale[0]);}
fragment half4 perspective_select_half(Perspective in [[stage_in]],constant float4 *values [[buffer(0)]],constant uint *choice [[buffer(2)]]) {
    float4 value=choice[0]?in.value:values[0];return half4(value);
}
fragment half4 perspective_loop_half(Perspective in [[stage_in]],constant float4 *scale [[buffer(1)]],constant uint *count [[buffer(2)]]) {
    float4 value=in.value;for(uint i=0;i<count[0];i++)value*=scale[0];return half4(value);
}
fragment half4 perspective_select_math_half(Perspective in [[stage_in]],constant float4 *values [[buffer(0)]],constant float4 *scale [[buffer(1)]],constant uint *choice [[buffer(2)]]) {
    float4 value=choice[0]?in.value:values[0]*scale[0];return half4(value);
}
fragment half4 perspective_mixed(Perspective in [[stage_in]]) {
 return half4(half(in.value.y),half((in.value.y-1)*1024),half(in.value.y),half(in.value.z));
}
fragment half4 perspective_select_mixed(Perspective in [[stage_in]],constant float4 *values [[buffer(0)]],constant uint *choice [[buffer(2)]]) {
 float4 value=choice[0]?in.value:values[0];
 return half4(half(value.y),half((value.y-1)*1024),half(value.y),half(value.z));
}
