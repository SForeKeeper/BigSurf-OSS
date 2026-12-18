#include <metal_stdlib>
using namespace metal;
fragment half4 probe_clear(){return half4(0,0,0,1);}
fragment half4 probe_identity(uint id [[primitive_id]]) {return half4(id,quad_shuffle_xor(id,1),quad_shuffle_xor(id,2),quad_shuffle_xor(id,3));}

// Reserve zero in the first channel for uncovered pixels. Raw ID tuples can
// otherwise collide with probe_clear, for example (0,0,0,1).
fragment half4 probe_identity_biased(uint id [[primitive_id]]) {
    uint value=id+1;
    return half4(value,quad_shuffle_xor(value,1),quad_shuffle_xor(value,2),quad_shuffle_xor(value,3));
}
