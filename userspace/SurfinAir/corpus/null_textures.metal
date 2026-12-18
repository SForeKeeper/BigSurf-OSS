#include <metal_stdlib>
using namespace metal;
kernel void null_texture_2d(device uint *output [[buffer(1)]],uint i [[thread_position_in_grid]]) {
    texture2d<float> value;
    output[i]=is_null_texture(value)?0x2000u+i:0xdeadu;
}
kernel void null_texture_3d(device uint *output [[buffer(1)]],uint i [[thread_position_in_grid]]) {
    texture3d<float> value;
    output[i]=is_null_texture(value)?0x3000u+i:0xdeadu;
}
