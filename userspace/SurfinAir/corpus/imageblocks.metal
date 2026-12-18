#include <metal_stdlib>
using namespace metal;
struct ImageblockPixel { half4 value; };
constant uint imageblock_width [[function_constant(0)]];
kernel void explicit_imageblock_roundtrip(imageblock<ImageblockPixel,imageblock_layout_explicit> block,
                                         device float4 *output [[buffer(1)]],
                                         uint local [[thread_index_in_threadgroup]],
                                         uint3 group [[threadgroup_position_in_grid]]) {
    ushort2 coord=ushort2(local%imageblock_width,local/imageblock_width);
    block.data(coord)->value=half4(half(group.x*100+local),half(-int(local)),half(0.25),half(1));
    threadgroup_barrier(mem_flags::mem_threadgroup_imageblock);
    uint other=local^63u;
    ushort2 neighbor=ushort2(other%imageblock_width,other/imageblock_width);
    output[group.x*64+local]=float4(block.data(neighbor)->value);
}

struct ExportPixel_half { half4 guard; half4 color; };
kernel void imageblock_export_half(imageblock<ExportPixel_half,imageblock_layout_explicit> block,
 texture2d<half,access::write> output [[texture(3)]],
 uint local [[thread_index_in_threadgroup]], uint3 group [[threadgroup_position_in_grid]]) {
 ushort2 coord=ushort2(local%imageblock_width,local/imageblock_width);
 block.data(coord)->guard=half4(-99,-98,-97,-96);
 block.data(coord)->color=half4(group.x*100+local,-int(local),0.25,1);
 threadgroup_barrier(mem_flags::mem_threadgroup_imageblock);
 if(local==0) output.write(block.slice(block.data(ushort2(1,1))->color,ushort2(imageblock_width-2,2)),ushort2(2+group.x*imageblock_width,3));
}

struct ExportPixel_float { float4 guard; float4 color; };
kernel void imageblock_export_float(imageblock<ExportPixel_float,imageblock_layout_explicit> block,
 texture2d<float,access::write> output [[texture(3)]],
 uint local [[thread_index_in_threadgroup]], uint3 group [[threadgroup_position_in_grid]]) {
 ushort2 coord=ushort2(local%imageblock_width,local/imageblock_width);
 block.data(coord)->guard=float4(-99,-98,-97,-96);
 block.data(coord)->color=float4(group.x*100+local,-int(local),0.25,1);
 threadgroup_barrier(mem_flags::mem_threadgroup_imageblock);
 if(local==0) output.write(block.slice(block.data(ushort2(1,1))->color,ushort2(imageblock_width-2,2)),ushort2(2+group.x*imageblock_width,3));
}
