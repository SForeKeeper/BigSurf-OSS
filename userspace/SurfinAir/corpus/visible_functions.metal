#include <metal_stdlib>
using namespace metal;
// #105 N4: visible functions linked into linked_functions.metal's kernel under another name (specializedName). edge_fn
// reads a constant-address table of its own module, which the link carries along with the function.

constant float4 table[4] = { float4(1, 0, 0, 1), float4(0, 1, 0, 1), float4(0, 0, 1, 1), float4(0.5, 0.25, 0.125, 1) };

[[visible]] float4 edge_fn(float2 p, float4 c, constant float4 *k, device const float4 *src) {
    float2 q = clamp(p, 0.0f, 1.0f);
    uint t = uint(q.x * 3.0f + 0.5f);
    return c * k[0] + table[t] * q.y + src[t].wzyx * k[1].x;
}

[[visible]] float4 other_fn(float2 p, float4 c, constant float4 *k, device const float4 *src) { return c; }
