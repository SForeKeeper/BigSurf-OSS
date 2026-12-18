#include <metal_stdlib>
using namespace metal;
struct TilePixel { half4 color [[color(0)]]; };
kernel void implicit_tile_transform(imageblock<TilePixel,imageblock_layout_implicit> block,
                                    ushort2 xy [[thread_position_in_threadgroup]]) {
    TilePixel pixel=block.read(xy);
    pixel.color=pixel.color.yzwx+half4(half(xy.x)*half(0.03125),half(xy.y)*half(0.03125),half(0.125),half(0.25));
    block.write(pixel,xy);
}

// Both barriers matter: publish every first write, then finish every neighbor
// read before any thread overwrites the attachment with its shuffled result.
kernel void implicit_tile_exchange(imageblock<TilePixel,imageblock_layout_implicit> block,
                                   ushort2 xy [[thread_position_in_threadgroup]]) {
    TilePixel pixel=block.read(xy);
    pixel.color=pixel.color.yzwx+half4(half(xy.x)*half(0.03125),half(xy.y)*half(0.03125),half(0.125),half(0.25));
    block.write(pixel,xy);
    threadgroup_barrier(mem_flags::mem_threadgroup_imageblock);
    pixel=block.read(xy^ushort2(15));
    threadgroup_barrier(mem_flags::mem_threadgroup_imageblock);
    block.write(pixel,xy);
}
