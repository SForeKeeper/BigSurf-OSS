#include <metal_stdlib>
using namespace metal;
struct Input { float2 texcoord0A_lin [[center_no_perspective]]; half4 color_lin [[center_no_perspective]]; };
fragment half4 probe_clear(){return half4(0,0,0,1);}
fragment half4 probe_uv(Input in [[stage_in]]) {return half4(half2(in.texcoord0A_lin),in.color_lin.r,in.color_lin.a);}
fragment half4 probe_width(Input in [[stage_in]]) {half2 h=half2(in.texcoord0A_lin);return half4(fwidth(h),dfdx(h).x,dfdy(h).y);}
fragment half4 probe_coverage(Input in [[stage_in]]) {half2 h=half2(in.texcoord0A_lin);half2 c=saturate((half2(1)-abs(h))/max(fwidth(h),half2(half(0.0001)))+half2(0.5));return in.color_lin*(c.x*c.y);}

fragment half4 probe_uv_width(Input in [[stage_in]]) {half2 h=half2(in.texcoord0A_lin);return half4(h,fwidth(h));}
