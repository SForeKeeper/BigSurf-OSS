#include <metal_stdlib>
using namespace metal;
// #105 N4: acos, asin, atan in both math modes; inverse_trig.py holds the domain and the accuracy rule.
#define INVERSE_TRIG(MODE, NAME) \
kernel void MODE##_##NAME##_domain(const device float *input [[buffer(0)]], \
                                   device float *output [[buffer(1)]], uint i [[thread_position_in_grid]]) { \
    output[i]=MODE::NAME(input[i]); \
}
INVERSE_TRIG(fast, acos)
INVERSE_TRIG(fast, asin)
INVERSE_TRIG(fast, atan)
INVERSE_TRIG(precise, acos)
INVERSE_TRIG(precise, asin)
INVERSE_TRIG(precise, atan)

// pack_half_to_unorm565 / pack_float_to_unorm565: x in bits 0-4, y in 5-10, z in 11-15.
kernel void pack_unorm565_half(const device half4 *input [[buffer(0)]], device ushort *output [[buffer(1)]],
                               uint i [[thread_position_in_grid]]) {
    output[i]=pack_half_to_unorm565(input[i].xyz);
}
kernel void pack_unorm565_float(const device float4 *input [[buffer(0)]], device ushort *output [[buffer(1)]],
                                uint i [[thread_position_in_grid]]) {
    output[i]=pack_float_to_unorm565(input[i].xyz);
}
// #631 pack_*_to_{unorm,snorm}{4x8,2x16}: six words per input vector (4x8 of xyzw, 2x16 of xy and of zw).
#define PACK_NORM(T, P) \
kernel void pack_norm_##P(const device T##4 *input [[buffer(0)]], device uint *output [[buffer(1)]], \
                          uint i [[thread_position_in_grid]]) { \
    T##4 v=input[i]; device uint *o=output+i*6; \
    o[0]=pack_##P##_to_unorm4x8(v); o[1]=pack_##P##_to_snorm4x8(v); \
    o[2]=pack_##P##_to_unorm2x16(v.xy); o[3]=pack_##P##_to_unorm2x16(v.zw); \
    o[4]=pack_##P##_to_snorm2x16(v.xy); o[5]=pack_##P##_to_snorm2x16(v.zw); }
PACK_NORM(float, float)
PACK_NORM(half, half)
// unpack_*_to_{float,half}: snorm4x8, unorm2x16, snorm2x16 of one word, eight floats per word.
#define UNPACK_NORM(T, P) \
kernel void unpack_norm_##P(const device uint *input [[buffer(0)]], device float *output [[buffer(1)]], \
                            uint i [[thread_position_in_grid]]) { \
    uint w=input[i]; device float *o=output+i*8; \
    T##4 s=unpack_snorm4x8_to_##P(w); T##2 u=unpack_unorm2x16_to_##P(w), n=unpack_snorm2x16_to_##P(w); \
    o[0]=s.x; o[1]=s.y; o[2]=s.z; o[3]=s.w; o[4]=u.x; o[5]=u.y; o[6]=n.x; o[7]=n.y; }
UNPACK_NORM(float, float)
UNPACK_NORM(half, half)
