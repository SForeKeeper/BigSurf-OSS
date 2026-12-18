#include <metal_stdlib>
using namespace metal;
#define WRITE_IMAGE(T,C,NAME) \
kernel void NAME(const device float4 *colors [[buffer(0)]], texture2d<T,access::write> target [[texture(3)]], \
                 uint i [[thread_position_in_grid]]) { \
    uint x=i%17, y=i/17; \
    if ((x+2*y)%3 != 0) target.write(vec<T,4>(colors[i]),C(x,y)); \
}
WRITE_IMAGE(float,uint2,write_float_u32)
WRITE_IMAGE(float,ushort2,write_float_u16)
WRITE_IMAGE(half,uint2,write_half_u32)
WRITE_IMAGE(half,ushort2,write_half_u16)

// Invocation order deliberately interleaves levels; each texel has one owner.
#define WRITE_MIPS(T,C,L,NAME) \
kernel void NAME(const device float4 *colors [[buffer(0)]], const device uint4 *controls [[buffer(2)]], \
                 texture2d<T,access::write> target [[texture(3)]], uint i [[thread_position_in_grid]]) { \
    uint4 c=controls[i]; \
    if(c.w) target.write(vec<T,4>(colors[i]),C(c.xy),L); \
}
WRITE_MIPS(float,uint2,c.z,write_mips_float_u32)
WRITE_MIPS(float,ushort2,ushort(c.z),write_mips_float_u16)
WRITE_MIPS(half,uint2,c.z,write_mips_half_u32)
WRITE_MIPS(half,ushort2,ushort(c.z),write_mips_half_u16)
WRITE_MIPS(float,uint2,2,write_mips_constant_two)
