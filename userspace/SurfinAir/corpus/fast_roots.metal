#include <metal_stdlib>
using namespace metal;

kernel void fast_rsqrt_scalar(const device float *input [[buffer(0)]],
                              device float *output [[buffer(1)]], uint i [[thread_position_in_grid]]) {
    output[i] = fast::rsqrt(input[i]);
}
kernel void fast_sqrt_scalar(const device float *input [[buffer(0)]],
                             device float *output [[buffer(1)]], uint i [[thread_position_in_grid]]) {
    output[i] = fast::sqrt(input[i]);
}
#define VECTOR_ROOT(N) \
kernel void fast_sqrt_vector##N(const device float *input [[buffer(0)]], \
                               device float *output [[buffer(1)]], uint i [[thread_position_in_grid]]) { \
    float##N x; for (uint c = 0; c < N; c++) x[c] = input[i*N+c]; \
    float##N y = fast::sqrt(x); \
    for (uint c = 0; c < N; c++) output[i*N+c] = y[c]; \
}
VECTOR_ROOT(2)
VECTOR_ROOT(3)
