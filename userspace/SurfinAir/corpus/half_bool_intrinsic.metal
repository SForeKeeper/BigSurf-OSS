#include <metal_stdlib>
using namespace metal;
// The corpus derives the installed legacy f16 intrinsic from this typed AIR.
// Current Metal emits fpext followed by the f32 boolean-conversion intrinsic.
kernel void half_bits_bool_intrinsic(const device half *input [[buffer(0)]],
                                    device uint *output [[buffer(1)]],
                                    uint i [[thread_position_in_grid]]) {
    output[i]=uint(bool(input[i]));
}
