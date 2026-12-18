#include <metal_stdlib>
using namespace metal;
struct LocalBlock { uint words[37]; };
kernel void local_copy(const device uint *input [[buffer(0)]],device uint *output [[buffer(1)]],uint i [[thread_position_in_grid]]) {
 LocalBlock source, copy;
 for(uint j=0;j<37;j++)source.words[j]=input[i*37+j];
 copy=source;
 for(uint j=0;j<37;j++)source.words[j]^=0x9e3779b9u*(j+i+1);
 for(uint j=0;j<37;j++) {
  uint k=(j*7+i)%37;
  output[i*74+j*2]=copy.words[k];
  output[i*74+j*2+1]=source.words[k];
 }
}

#include <metal_stdlib>
using namespace metal;
kernel void local_copy_tail(const device uint *input [[buffer(0)]],device uint *output [[buffer(1)]],uint i [[thread_position_in_grid]]) {
 uchar source[32],copy[32];
 for(uint j=0;j<32;j++){source[j]=uchar(input[i*32+j]);copy[j]=0xa5;}
 __builtin_memcpy(copy+3,source+1,17);
 for(uint j=0;j<32;j++)source[j]^=uchar(17*j+i+1);
 for(uint j=0;j<32;j++){output[i*64+2*j]=copy[j];output[i*64+2*j+1]=source[j];}
}

#include <metal_stdlib>
using namespace metal;
kernel void local_copy_tail_dynamic(const device uint *input [[buffer(0)]],device uint *output [[buffer(1)]],constant uint *counts [[buffer(2)]],uint i [[thread_position_in_grid]]) {
 uchar source[32],copy[32];
 for(uint j=0;j<32;j++){source[j]=uchar(input[i*32+j]);copy[j]=0xa5;}
 // Native Metal stalls on the unguarded zero-length builtin; LLVM/NIR zero
 // behavior is also checked separately against the original AIR and byte oracle.
 if(counts[i]) __builtin_memcpy(copy+3,source+1,counts[i]);
 for(uint j=0;j<32;j++)source[j]^=uchar(17*j+i+1);
 for(uint j=0;j<32;j++){output[i*64+2*j]=copy[j];output[i*64+2*j+1]=source[j];}
}
