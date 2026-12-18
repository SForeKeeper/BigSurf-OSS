#include <metal_stdlib>
using namespace metal;
struct Raster { float4 position [[position]]; };
vertex Raster fullscreen(uint i [[vertex_id]]) {
    float2 p[3]={float2(-1,-1),float2(3,-1),float2(-1,3)};
    return {float4(p[i],0,1)};
}
struct Output { float4 primary [[color(0)]];half4 sample [[color(1)]]; };
fragment Output probe(Raster in [[stage_in]],texture2d<half> source [[texture(3)]],sampler filter [[sampler(0)]]) {
    float t=(in.position.x-0.5f)/1024.0f;
    half4 value=source.sample(filter,float2((t+0.5f)/2.0f,0.5f));
    return {float4(value),value};
}
