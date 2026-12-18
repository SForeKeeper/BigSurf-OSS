#include <metal_stdlib>
using namespace metal;
#define STRICT_POWER(T,NAME) \
kernel void NAME(const device float2 *input [[buffer(0)]],device float *output [[buffer(1)]],uint i [[thread_position_in_grid]]) { \
    output[i]=float(pow(T(input[i].x),T(input[i].y))); \
}
STRICT_POWER(half,power_strict_half)
STRICT_POWER(float,power_strict_float)
kernel void powr_half(const device float2 *input [[buffer(0)]],device float *output [[buffer(1)]],uint i [[thread_position_in_grid]]) {
    output[i]=float(powr(half(input[i].x),half(input[i].y)));
}
kernel void powr_half4(const device float2 *input [[buffer(0)]],device float *output [[buffer(1)]],uint i [[thread_position_in_grid]]) {
    half4 x,y;for(uint c=0;c<4;c++){x[c]=half(input[i*4+c].x);y[c]=half(input[i*4+c].y);}
    half4 value=powr(x,y);for(uint c=0;c<4;c++)output[i*4+c]=float(value[c]);
}
