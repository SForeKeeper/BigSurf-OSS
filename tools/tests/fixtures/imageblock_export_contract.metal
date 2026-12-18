// Compile-only AIR ABI probe; dispatch requires an imageblock at least 4 x 6.
// Slice selects the second field, with nonzero reference pixel and destination origin.
#include <metal_stdlib>
using namespace metal;
struct Pixel_half { half4 first; half4 second; };
kernel void export_half(imageblock<Pixel_half,imageblock_layout_explicit> block,
 texture2d<half,access::write> output [[texture(0)]],
 ushort2 xy [[thread_position_in_threadgroup]]) {
 block.data(xy)->second=half4(xy.x,xy.y,2,1);
 threadgroup_barrier(mem_flags::mem_threadgroup_imageblock);
 if(all(xy==ushort2(0))) output.write(block.slice(block.data(ushort2(1,2))->second,ushort2(3,4)),ushort2(5,6));
}
struct Pixel_float { float4 first; float4 second; };
kernel void export_float(imageblock<Pixel_float,imageblock_layout_explicit> block,
 texture2d<float,access::write> output [[texture(0)]],
 ushort2 xy [[thread_position_in_threadgroup]]) {
 block.data(xy)->second=float4(xy.x,xy.y,2,1);
 threadgroup_barrier(mem_flags::mem_threadgroup_imageblock);
 if(all(xy==ushort2(0))) output.write(block.slice(block.data(ushort2(1,2))->second,ushort2(3,4)),ushort2(5,6));
}
