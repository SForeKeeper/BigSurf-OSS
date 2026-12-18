#include <metal_stdlib>
using namespace metal;
#define NARROW_KERNEL(T,NAME) \
kernel void NAME(const device uint2 *input [[buffer(0)]],device T##4 *output [[buffer(1)]],uint i [[thread_position_in_grid]]) { \
    uint x=input[i].x,y=input[i].y; \
    output[i]=T##4(x,y,x>y?x:y,x<y?x:y); \
}
NARROW_KERNEL(uchar,narrow_u8)
NARROW_KERNEL(ushort,narrow_u16)
NARROW_KERNEL(uint,maximum_u32)
