#include <metal_stdlib>
using namespace metal;
struct Input {float2 texcoord0A_per [[center_perspective]];half4 color_per [[center_perspective]];};
fragment half4 probe_clear(){return half4(0,0,0,1);}
fragment half4 probe_dxdy(Input in [[stage_in]]){half2 h=half2(in.texcoord0A_per);return half4(dfdx(h),dfdy(h));}
fragment half4 probe_half_sum(Input in [[stage_in]]){half2 h=half2(in.texcoord0A_per);return half4(h,abs(dfdx(h))+abs(dfdy(h)));}
fragment half4 probe_float_sum(Input in [[stage_in]]){half2 h=half2(in.texcoord0A_per);float2 dx=float2(dfdx(h)),dy=float2(dfdy(h));return half4(h,half2(abs(dx)+abs(dy)));}

// Expose the current lane and its horizontal, vertical and diagonal neighbors,
// including helper values, without substituting another primitive's inputs.
fragment half4 probe_quad_x(Input in [[stage_in]]) {
    half h=half(in.texcoord0A_per.x);
    return half4(h,quad_shuffle_xor(h,1),quad_shuffle_xor(h,2),quad_shuffle_xor(h,3));
}
fragment half4 probe_quad_y(Input in [[stage_in]]) {
    half h=half(in.texcoord0A_per.y);
    return half4(h,quad_shuffle_xor(h,1),quad_shuffle_xor(h,2),quad_shuffle_xor(h,3));
}
