#include <metal_stdlib>
using namespace metal;
struct Input { float2 texcoord0A_lin [[center_no_perspective]]; };
fragment half4 probe_clear() { return half4(0); }
half4 bytes_of(float value) {
    uint bits=as_type<uint>(value);
    return half4(bits&255,(bits>>8)&255,(bits>>16)&255,bits>>24);
}
fragment half4 probe_u_bits(Input in [[stage_in]]) { return bytes_of(in.texcoord0A_lin.x); }
fragment half4 probe_v_bits(Input in [[stage_in]]) { return bytes_of(in.texcoord0A_lin.y); }
fragment half4 probe_sample(Input in [[stage_in]], texture2d<half> image [[texture(3)]], sampler state [[sampler(0)]]) {
    return image.sample(state,in.texcoord0A_lin);
}
