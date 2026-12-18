#include <metal_stdlib>
using namespace metal;
#define SCALAR(NAME) \
kernel void fast_##NAME##_scalar(const device float2 *input [[buffer(0)]],device float *output [[buffer(1)]],uint i [[thread_position_in_grid]]) { \
    output[i]=fast::NAME(input[i].x,input[i].y); \
}
SCALAR(atan2)
SCALAR(pow)
SCALAR(powr)
kernel void fast_pow_vector3(const device float2 *input [[buffer(0)]],device float *output [[buffer(1)]],uint i [[thread_position_in_grid]]) {
    float3 x,y;for(uint c=0;c<3;c++){x[c]=input[i*3+c].x;y[c]=input[i*3+c].y;}
    float3 v=fast::pow(x,y);for(uint c=0;c<3;c++)output[i*3+c]=v[c];
}
kernel void fast_powr_vector4(const device float2 *input [[buffer(0)]],device float *output [[buffer(1)]],uint i [[thread_position_in_grid]]) {
    float4 x,y;for(uint c=0;c<4;c++){x[c]=input[i*4+c].x;y[c]=input[i*4+c].y;}
    float4 v=fast::powr(x,y);for(uint c=0;c<4;c++)output[i*4+c]=v[c];
}
