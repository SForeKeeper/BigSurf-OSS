#include <metal_stdlib>
using namespace metal;
kernel void bs_fill(device uint *out [[buffer(0)]], uint i [[thread_position_in_grid]]) { if (i < 65536) out[i] = i * 3u + 7u; }
struct VertexIn { float2 position; float4 colour; };
struct VertexOut { float4 position [[position]]; float4 colour [[flat]]; };
vertex VertexOut bs_vertex(const device float *data [[buffer(0)]], uint i [[vertex_id]]) {
    uint n = i * 6; VertexOut o; o.position = float4(data[n] / 128.0f - 1.0f, 1.0f - data[n+1] / 128.0f, 0, 1);
    o.colour = float4(data[n+2], data[n+3], data[n+4], data[n+5]); return o;
}
fragment float4 bs_fragment(VertexOut in [[stage_in]]) { return in.colour; }
