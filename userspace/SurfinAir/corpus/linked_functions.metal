#include <metal_stdlib>
using namespace metal;
// #105 N4: a kernel that calls an extern [[visible]] function the pipeline supplies (MTLLinkedFunctions), as RenderBox's
// custom_effect_fragment calls custom_fn: a stub @custom_fn.MTL_VISIBLE_FN_REF named in !air.visible_function_references.
// The function comes from visible_functions.metal, another library, renamed to custom_fn by specializedName as
// IconRendering's clampToEdges_v1 is. It takes a constant and a device pointer as RenderBox's does.

constant uint mode [[function_constant(0)]];
[[visible]] float4 custom_fn(float2 p, float4 c, constant float4 *k, device const float4 *src);

kernel void linked_kernel(constant float4 *k [[buffer(0)]], device const float4 *src [[buffer(1)]],
                          device float4 *out [[buffer(2)]], uint i [[thread_position_in_grid]]) {
    float2 p = float2(i % 4, i / 4) * 0.375f - 0.5f;
    float4 v = custom_fn(p, src[i], k, src);
    out[i] = mode == 1 ? v * 2.0f : v;
}
