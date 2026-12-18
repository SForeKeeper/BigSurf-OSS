#include <metal_stdlib>
using namespace metal;
// Input: already half-rounded (u, v, fwidth(u), fwidth(v), layer red).
kernel void coverage_steps(const device float *input [[buffer(0)]],device float *output [[buffer(1)]],uint i [[thread_position_in_grid]]) {
    half2 uv=half2(input[i*5],input[i*5+1]);
    half2 width=half2(input[i*5+2],input[i*5+3]);half color=half(input[i*5+4]);
    half2 numerator=half2(1)-abs(uv),denominator=max(width,half2(half(0.0001)));
    half2 quotient=numerator/denominator;
    half2 coverage=saturate(quotient+half2(0.5));
    half product=coverage.x*coverage.y;half final=product*color;
    half values[]={numerator.x,numerator.y,denominator.x,denominator.y,
                   quotient.x,quotient.y,coverage.x,coverage.y,product,final};
    for(uint j=0;j<10;j++)output[i*10+j]=float(values[j]);
}
kernel void coverage_final(const device float *input [[buffer(0)]],device float *output [[buffer(1)]],uint i [[thread_position_in_grid]]) {
    half2 uv=half2(input[i*5],input[i*5+1]);half2 width=half2(input[i*5+2],input[i*5+3]);
    half2 c=saturate((half2(1)-abs(uv))/max(width,half2(half(0.0001)))+half2(0.5));
    output[i]=float(half(input[i*5+4])*(c.x*c.y));
}
