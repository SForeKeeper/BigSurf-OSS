#include <metal_stdlib>
using namespace metal;
kernel void null_access(device uint *out [[buffer(1)]]) {texture2d<float> t;out[0]=t.get_width();}
kernel void runtime_null(texture2d<float> t [[texture(0)]],device uint *out [[buffer(1)]]) {out[0]=is_null_texture(t);}
