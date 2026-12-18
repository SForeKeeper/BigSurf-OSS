#include <metal_stdlib>
using namespace metal;
#define FAST_MATH(NAME) \
kernel void fast_##NAME##_normal_domain(const device float *input [[buffer(0)]], \
                                       device float *output [[buffer(1)]], uint i [[thread_position_in_grid]]) { \
    output[i]=fast::NAME(input[i]); \
}
FAST_MATH(exp)
FAST_MATH(log)
FAST_MATH(log2)
FAST_MATH(sin)
FAST_MATH(cos)
FAST_MATH(tanh)
// fast::sincos returns the sine and writes the cosine through its pointer (air.fast_sincos.f32); each kernel keeps
// both results live so the call is not split into fast::sin and fast::cos, and the case compares one of them.
kernel void fast_sincos_sin_normal_domain(const device float *input [[buffer(0)]], device float *output [[buffer(1)]],
                                          device float *other [[buffer(2)]], uint i [[thread_position_in_grid]]) {
    float c; output[i]=fast::sincos(input[i],c); other[i]=c;
}
kernel void fast_sincos_cos_normal_domain(const device float *input [[buffer(0)]], device float *output [[buffer(1)]],
                                          device float *other [[buffer(2)]], uint i [[thread_position_in_grid]]) {
    float c; other[i]=fast::sincos(input[i],c); output[i]=c;
}
