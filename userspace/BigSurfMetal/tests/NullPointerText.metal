// GPU D4a: the form of Setup Assistant's textFragment (SetupAssistantSupportUI default.metallib) that the NIR route
// refused (translator.ptrPhiOf): a device pointer that is a grid entry or nullptr, a phi of it and null, tested with
// == nullptr, under a bool function constant at index 0. Built and run by NullPointerPipelineTests.m.
#include <metal_stdlib>
using namespace metal;
struct TextOut { float4 position [[position]]; float2 uv; };
vertex TextOut null_text_vertex(uint vid [[vertex_id]], const device float4 *rect [[buffer(0)]]) {
    float2 c = float2(vid & 1, vid >> 1);
    TextOut o; o.position = float4(c * 2 - 1, 0, 1); o.uv = c * rect[0].zw + rect[0].xy; return o;
}
constant bool render_antialiased [[function_constant(0)]];
fragment half4 null_text_fragment(TextOut in [[stage_in]], const device int *grid [[buffer(0)]],
                                  constant float4 &tint [[buffer(1)]]) {
    int2 cell = int2(in.uv);
    const device int *segments = nullptr;
    if (cell.x >= 0 && cell.y >= 0 && cell.x < grid[0] && cell.y < grid[1]) segments = grid + grid[2 + cell.x + cell.y * grid[0]];
    if (!render_antialiased && (segments == nullptr || *segments == 0)) discard_fragment();
    float d = segments ? float(*segments) : 0.0f;
    return half4(tint * d);
}
