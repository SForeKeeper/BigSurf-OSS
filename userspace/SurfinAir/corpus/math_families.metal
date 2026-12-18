#include <metal_stdlib>
using namespace metal;
// Finite, exactly representable inputs. Vector widths remain separate AIR signatures.
#define MATH_CASE(T,N,NAME) \
kernel void NAME(const device float *input [[buffer(0)]], device float *output [[buffer(1)]], uint i [[thread_position_in_grid]]) { \
    T x,y;for(uint c=0;c<N;c++){x[c]=input[i*N*2+c];y[c]=input[i*N*2+N+c];} \
    T values[]={fabs(x),floor(x),ceil(x),min(x,y),max(x,y),saturate(x),x-y,x/T(2),-x}; \
    for(uint j=0;j<9;j++)for(uint c=0;c<N;c++)output[(i*9+j)*N+c]=float(values[j][c]); \
}
MATH_CASE(float2,2,float2_math)
MATH_CASE(float3,3,float3_math)
MATH_CASE(float4,4,float4_math)
MATH_CASE(half2,2,half2_math)
MATH_CASE(half3,3,half3_math)
MATH_CASE(half4,4,half4_math)

#define SCALAR_ROUND(T,NAME) \
kernel void NAME(const device float *input [[buffer(0)]],device float *output [[buffer(1)]],uint i [[thread_position_in_grid]]) { \
    T x=T(input[i]);output[i*4]=float(fabs(x));output[i*4+1]=float(floor(x));output[i*4+2]=float(ceil(x));output[i*4+3]=float(fract(x)); \
}
SCALAR_ROUND(float,float_scalar_round)
SCALAR_ROUND(half,half_scalar_round)
#define VECTOR_FRACT(T,N,NAME) \
kernel void NAME(const device float *input [[buffer(0)]],device float *output [[buffer(1)]],uint i [[thread_position_in_grid]]) { \
    T x;for(uint c=0;c<N;c++)x[c]=input[i*N+c];T y=fract(x);for(uint c=0;c<N;c++)output[i*N+c]=float(y[c]); \
}
VECTOR_FRACT(float2,2,float2_fract)
VECTOR_FRACT(float3,3,float3_fract)
VECTOR_FRACT(half3,3,half3_fract)

#define SCALAR_MIX(T,NAME) \
kernel void NAME(const device float *input [[buffer(0)]],device float *output [[buffer(1)]],uint i [[thread_position_in_grid]]) { \
    T x=input[i*3],y=input[i*3+1],t=input[i*3+2];output[i*2]=float(mix(x,y,t));output[i*2+1]=float(sign(x)); \
}
SCALAR_MIX(float,float_mix_sign)
SCALAR_MIX(half,half_mix_sign)
#define VECTOR_MIX(T,N,NAME) \
kernel void NAME(const device float *input [[buffer(0)]],device float *output [[buffer(1)]],uint i [[thread_position_in_grid]]) { \
    T x,y,t;for(uint c=0;c<N;c++){x[c]=input[i*N*3+c];y[c]=input[i*N*3+N+c];t[c]=input[i*N*3+2*N+c];} \
    T values[]={mix(x,y,t),sign(x)};for(uint j=0;j<2;j++)for(uint c=0;c<N;c++)output[(i*2+j)*N+c]=float(values[j][c]); \
}
VECTOR_MIX(float2,2,float2_mix_sign)
VECTOR_MIX(float3,3,float3_mix_sign)
VECTOR_MIX(float4,4,float4_mix_sign)
VECTOR_MIX(half2,2,half2_mix_sign)
VECTOR_MIX(half3,3,half3_mix_sign)
VECTOR_MIX(half4,4,half4_mix_sign)

#define SCALAR_CLAMP(T,NAME) \
kernel void NAME(const device float *input [[buffer(0)]],device float *output [[buffer(1)]],uint i [[thread_position_in_grid]]) { \
    T x=input[i*3],lo=input[i*3+1],hi=input[i*3+2]; \
    output[i*4]=float(clamp(x,lo,hi));output[i*4+1]=float(min(x,lo));output[i*4+2]=float(max(x,hi));output[i*4+3]=float(saturate(x)); \
}
SCALAR_CLAMP(float,float_clamp)
SCALAR_CLAMP(half,half_clamp)
#define VECTOR_CLAMP(T,N,NAME) \
kernel void NAME(const device float *input [[buffer(0)]],device float *output [[buffer(1)]],uint i [[thread_position_in_grid]]) { \
    T x,lo,hi;for(uint c=0;c<N;c++){x[c]=input[i*N*3+c];lo[c]=input[i*N*3+N+c];hi[c]=input[i*N*3+2*N+c];} \
    T y=clamp(x,lo,hi);for(uint c=0;c<N;c++)output[i*N+c]=float(y[c]); \
}
VECTOR_CLAMP(float2,2,float2_clamp)
VECTOR_CLAMP(float3,3,float3_clamp)
VECTOR_CLAMP(float4,4,float4_clamp)
VECTOR_CLAMP(half2,2,half2_clamp)
VECTOR_CLAMP(half3,3,half3_clamp)
VECTOR_CLAMP(half4,4,half4_clamp)
#define VECTOR_DOT(T,N,NAME) \
kernel void NAME(const device float *input [[buffer(0)]],device float *output [[buffer(1)]],uint i [[thread_position_in_grid]]) { \
    T x,y;for(uint c=0;c<N;c++){x[c]=input[i*N*2+c];y[c]=input[i*N*2+N+c];}output[i]=float(dot(x,y)); \
}
VECTOR_DOT(float2,2,float2_dot)
VECTOR_DOT(float3,3,float3_dot)
VECTOR_DOT(float4,4,float4_dot)
VECTOR_DOT(half2,2,half2_dot)
VECTOR_DOT(half3,3,half3_dot)
VECTOR_DOT(half4,4,half4_dot)

fragment half4 blend_fast_half_grid(float4 position [[position]], constant half4 *colors [[buffer(0)]]) {
    return colors[uint(position.y)*64+uint(position.x)];
}

kernel void float_fast_max3_grid(const device float *input [[buffer(0)]],device uint *output [[buffer(1)]],
                                uint i [[thread_position_in_grid]]) {
    float value=fmax3(input[3*i],input[3*i+1],input[3*i+2]);
    output[i]=value==0.0f?0u:as_type<uint>(value);
}
