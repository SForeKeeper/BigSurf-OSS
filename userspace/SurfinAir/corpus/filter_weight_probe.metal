#include <metal_stdlib>
using namespace metal;
vertex float4 probe_vertex(uint i [[vertex_id]]) {
    const float2 corners[]={float2(-1,-1),float2(3,-1),float2(-1,3)};
    return float4(corners[i],0,1);
}
fragment half4 probe_weight(float4 position [[position]], const device float2 *coordinates [[buffer(0)]],
                            texture2d<float> image [[texture(3)]], sampler state [[sampler(0)]]) {
    uint index=uint(position.y)*256+uint(position.x);
    uint bits=as_type<uint>(image.sample(state,coordinates[index]).r);
    return half4(bits&255,(bits>>8)&255,(bits>>16)&255,bits>>24);
}
