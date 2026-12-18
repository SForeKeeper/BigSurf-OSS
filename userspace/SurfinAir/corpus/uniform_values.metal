// #105 N4 (#238): uniform<T> (make_uniform) asserts a value is uniform: air.is_uniform.{i1,i16,i32,v2i16} feeding llvm.assume, as
// MPSNN's cnnNeuron and cnnConvArray use it. Thread i sums i*j + k for j < n and adds the uniform vector's lanes.
#include <metal_stdlib>
using namespace metal;
struct P { ushort n; ushort m; uint k; bool flip; };
kernel void uniform_values(constant P &p [[buffer(0)]], device uint *out [[buffer(1)]], uint i [[thread_position_in_grid]]) {
  uniform<ushort> n = make_uniform(p.n); uniform<uint> k = make_uniform(p.k); uniform<bool> f = make_uniform(p.flip);
  uniform<ushort2> v = make_uniform(ushort2(p.n, p.m));
  uint r = 0;
  for (ushort j = 0; j < n; j++) r += i * j + k;
  ushort2 w = v;
  out[i] = (bool(f) ? ~r : r) + w.x * 3u + w.y;
}
