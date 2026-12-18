#include <metal_stdlib>
using namespace metal;
constant uint option_word [[function_constant(5)]];
constant uchar option_byte [[function_constant(6)]];
constant bool word_enabled=option_word;
constant bool byte_enabled=option_byte;
kernel void optional_word(const device uint *input [[buffer(0),function_constant(option_word)]],device uint *output [[buffer(1)]],uint i [[thread_position_in_grid]]) {
 uint value=0x100u+i;
 if(is_function_constant_defined(option_word)) {
  value=0x200u+i;
  if(word_enabled)value=input[i]+option_word;
 }
 output[i]=value;
}
kernel void optional_byte(const device uint *input [[buffer(0),function_constant(option_byte)]],device uint *output [[buffer(1)]],uint i [[thread_position_in_grid]]) {
 uint value=0x300u+i;
 if(is_function_constant_defined(option_byte)) {
  value=0x400u+i;
  if(byte_enabled)value=input[i]+uint(option_byte);
 }
 output[i]=value;
}
