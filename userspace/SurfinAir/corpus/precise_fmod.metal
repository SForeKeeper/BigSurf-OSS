#include <metal_stdlib>
using namespace metal;
// #889: precise fmod (air.fmod.f32, air.fmod.f16); precise_fmod.py holds the operands and the exact oracle.
kernel void precise_fmod_float(const device float *x [[buffer(0)]], const device float *y [[buffer(1)]],
                               device float *output [[buffer(2)]], uint i [[thread_position_in_grid]]) {
    output[i]=precise::fmod(x[i],y[i]);
}
kernel void precise_fmod_half(const device half *x [[buffer(0)]], const device half *y [[buffer(1)]],
                              device half *output [[buffer(2)]], uint i [[thread_position_in_grid]]) {
    output[i]=precise::fmod(x[i],y[i]);
}
