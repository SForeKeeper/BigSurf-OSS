#include <metal_stdlib>
using namespace metal;
// #890: precise sin and cos (air.sin.f32, air.cos.f32); precise_trig.py holds the domain and the accuracy rule.
kernel void precise_sin_domain(const device float *input [[buffer(0)]], device float *output [[buffer(1)]],
                               uint i [[thread_position_in_grid]]) {
    output[i]=precise::sin(input[i]);
}
kernel void precise_cos_domain(const device float *input [[buffer(0)]], device float *output [[buffer(1)]],
                               uint i [[thread_position_in_grid]]) {
    output[i]=precise::cos(input[i]);
}
