#include <metal_stdlib>
using namespace metal;
vertex float4 fullscreen(uint i [[vertex_id]]) { const float2 p[]={float2(-1,-1),float2(3,-1),float2(-1,3)}; return float4(p[i],0,1); }
fragment half4 source_alpha(float4 position [[position]]) { half a=as_type<half>(ushort(position.y)); return half4(a); }
fragment half4 color_low(float4 p [[position]]) { half c=as_type<half>(ushort(p.y)); return half4(c,c,c,.1h); }
fragment half4 color_mid(float4 p [[position]]) { half c=as_type<half>(ushort(p.y)); return half4(c,c,c,.5h); }
fragment half4 color_high(float4 p [[position]]) { half c=as_type<half>(ushort(p.y)); return half4(c,c,c,.8h); }
