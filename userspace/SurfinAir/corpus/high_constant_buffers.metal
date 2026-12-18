#include <metal_stdlib>
using namespace metal;
// #105 N4: constant buffers above slot 15. Espresso's cnnNeuron and cnnConvArray_32x32_128 (mediaanalysisd, Spotlight)
// read their parameters from constant buffer(30); the plugin reads constant buffer(n) through address-table entry n.

struct NeuronParams { float4 scale; float4 bias; uint4 mode; };

kernel void high_constant_buffers(device const float4 *in [[buffer(0)]], device float4 *out [[buffer(1)]],
                                  constant float4 *lut [[buffer(16)]], constant NeuronParams &p [[buffer(30)]],
                                  uint i [[thread_position_in_grid]]) {
    float4 v = in[i] * p.scale + p.bias;
    if (p.mode.x == 1) v = max(v, 0.0f);
    out[i] = v + lut[i % 4];
}
