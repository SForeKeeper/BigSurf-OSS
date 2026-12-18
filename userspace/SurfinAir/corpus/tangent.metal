#include <metal_stdlib>
using namespace metal;
// #869: tan in both math modes (air.fast_tan.f32, air.tan.f32); tangent.py holds the domain and the accuracy rule.
kernel void fast_tan_domain(const device float *input [[buffer(0)]], device float *output [[buffer(1)]],
                            uint i [[thread_position_in_grid]]) {
    output[i]=fast::tan(input[i]);
}
kernel void precise_tan_domain(const device float *input [[buffer(0)]], device float *output [[buffer(1)]],
                               uint i [[thread_position_in_grid]]) {
    output[i]=precise::tan(input[i]);
}
