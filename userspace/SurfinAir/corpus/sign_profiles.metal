#include <metal_stdlib>
using namespace metal;

// Integer I/O makes signed-zero input and output observable without host arithmetic.
kernel void float_sign_profile(const device uint *input [[buffer(0)]],
                               device uint *output [[buffer(1)]], uint i [[thread_position_in_grid]]) {
    float x=as_type<float>(input[i]);
    output[3*i]=input[i];
    output[3*i+1]=as_type<uint>(x);
    output[3*i+2]=as_type<uint>(sign(x));
}
kernel void half_sign_profile(const device uint *input [[buffer(0)]],
                              device uint *output [[buffer(1)]], uint i [[thread_position_in_grid]]) {
    half x=half(as_type<float>(input[i]));
    output[3*i]=input[i];
    output[3*i+1]=as_type<uint>(float(x));
    output[3*i+2]=as_type<uint>(float(sign(x)));
}
