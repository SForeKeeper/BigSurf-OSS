#include <metal_stdlib>
using namespace metal;
kernel void vector_splats(const device float4 *input [[buffer(0)]],
                          const device uint4 *integers [[buffer(1)]],
                          device uint4 *output [[buffer(2)]], uint i [[thread_position_in_grid]]) {
    output[3*i] = as_type<uint4>(input[i] * float4(2.0f) + float4(0.5f));
    output[3*i+1] = as_type<uint4>(float4(half4(input[i]) * half4(2.0h)));
    output[3*i+2] = (integers[i] * uint4(7)) ^ uint4(0x5a);
}
kernel void subgroup_ops(const device float *input [[buffer(0)]], device uint *output [[buffer(1)]],
                         uint i [[thread_position_in_grid]]) {
    float x = input[i];
    output[i] = uint(simd_sum(x) == 0.0f) |
                (uint(simd_shuffle_xor(x, 1) == -x) << 1) |
                (uint(simd_shuffle(x, 0) == 1.0f) << 2);
}
kernel void fused(const device float *input [[buffer(0)]], device float *output [[buffer(1)]],
                  uint i [[thread_position_in_grid]]) {
    output[i] = fma(input[i * 3], input[i * 3 + 1], input[i * 3 + 2]);
}
kernel void compare_nan(const device float *input [[buffer(0)]], device uint *output [[buffer(1)]],
                        uint i [[thread_position_in_grid]]) {
    float x = input[i * 2], y = input[i * 2 + 1];
    output[i] = uint(x == y) | (uint(x != y) << 1) | (uint(x < y) << 2) |
                (uint(!(x < y)) << 3) | (uint(x <= y) << 4) | (uint(!(x <= y)) << 5);
}

kernel void integer_boundaries(const device uint2 *input [[buffer(0)]], device uint *output [[buffer(1)]],
                              uint i [[thread_position_in_grid]]) {
    uint a=input[i].x,b=input[i].y,shift=b&31u;
    int x=as_type<int>(a|1u),y=as_type<int>(b);
    uint values[]={a-b,a|b,a^b,a&b,a>>shift,a<<shift,a/b,a%b,
      uint(x/y),uint(x%y),uint(min(x,y)),uint(max(x,y)),uint(abs(x)),min(a,b),max(a,b),
      uint(int(as_type<short>(ushort(a)))),uint(ushort(a)),uint(int(as_type<char>(uchar(a)))),uint(uchar(a)),
      uint(x>>shift),uint(a<b),uint(x<y),clamp(a,17u,0x7fffffffu),uint(clamp(x,-100,100))};
    for(uint j=0;j<24;j++)output[i*24+j]=values[j];
}

kernel void float_strict_fract(const device float *input [[buffer(0)]],device float *output [[buffer(1)]],uint i [[thread_position_in_grid]]) {
    output[i]=fract(input[i]);
}

kernel void float_strict_sign(const device float *input [[buffer(0)]],device float *output [[buffer(1)]],uint i [[thread_position_in_grid]]) {
    output[i]=sign(input[i]);
}
kernel void half_strict_sign(const device float *input [[buffer(0)]],device float *output [[buffer(1)]],uint i [[thread_position_in_grid]]) {
    output[i]=float(sign(half(input[i])));
}

#define BOOLEAN_REDUCE(T,N,NAME) \
kernel void NAME(const device uint *input [[buffer(0)]],device uint *output [[buffer(1)]],uint i [[thread_position_in_grid]]) { \
    T v;for(uint c=0;c<N;c++)v[c]=input[i*N+c]!=0u;output[i*2]=uint(any(v));output[i*2+1]=uint(all(v)); \
}
BOOLEAN_REDUCE(bool2,2,bool2_reduce)
BOOLEAN_REDUCE(bool3,3,bool3_reduce)
BOOLEAN_REDUCE(bool4,4,bool4_reduce)

kernel void int_to_float1(const device int *input [[buffer(0)]],device float *output [[buffer(1)]],uint i [[thread_position_in_grid]]) {
    int x=input[i];float y=float(x);output[i]=float(y);
}

kernel void int_to_float2(const device int *input [[buffer(0)]],device float *output [[buffer(1)]],uint i [[thread_position_in_grid]]) {
    int2 x=int2(input[i*2+0],input[i*2+1]);float2 y=float2(x);output[i*2+0]=float(y[0]);output[i*2+1]=float(y[1]);
}

kernel void uint_to_float1(const device uint *input [[buffer(0)]],device float *output [[buffer(1)]],uint i [[thread_position_in_grid]]) {
    uint x=input[i];float y=float(x);output[i]=float(y);
}

kernel void uint_to_float2(const device uint *input [[buffer(0)]],device float *output [[buffer(1)]],uint i [[thread_position_in_grid]]) {
    uint2 x=uint2(input[i*2+0],input[i*2+1]);float2 y=float2(x);output[i*2+0]=float(y[0]);output[i*2+1]=float(y[1]);
}

kernel void ushort_to_float1(const device ushort *input [[buffer(0)]],device float *output [[buffer(1)]],uint i [[thread_position_in_grid]]) {
    ushort x=input[i];float y=float(x);output[i]=float(y);
}

kernel void ushort_to_float2(const device ushort *input [[buffer(0)]],device float *output [[buffer(1)]],uint i [[thread_position_in_grid]]) {
    ushort2 x=ushort2(input[i*2+0],input[i*2+1]);float2 y=float2(x);output[i*2+0]=float(y[0]);output[i*2+1]=float(y[1]);
}

kernel void uchar_to_float1(const device uchar *input [[buffer(0)]],device float *output [[buffer(1)]],uint i [[thread_position_in_grid]]) {
    uchar x=input[i];float y=float(x);output[i]=float(y);
}

kernel void int_to_half1(const device int *input [[buffer(0)]],device float *output [[buffer(1)]],uint i [[thread_position_in_grid]]) {
    int x=input[i];half y=half(x);output[i]=float(y);
}

kernel void uint_to_half1(const device uint *input [[buffer(0)]],device float *output [[buffer(1)]],uint i [[thread_position_in_grid]]) {
    uint x=input[i];half y=half(x);output[i]=float(y);
}

kernel void uint_to_half2(const device uint *input [[buffer(0)]],device float *output [[buffer(1)]],uint i [[thread_position_in_grid]]) {
    uint2 x=uint2(input[i*2+0],input[i*2+1]);half2 y=half2(x);output[i*2+0]=float(y[0]);output[i*2+1]=float(y[1]);
}

kernel void uchar_to_half1(const device uchar *input [[buffer(0)]],device float *output [[buffer(1)]],uint i [[thread_position_in_grid]]) {
    uchar x=input[i];half y=half(x);output[i]=float(y);
}

kernel void half_round2(const device float *input [[buffer(0)]],device float *output [[buffer(1)]],uint i [[thread_position_in_grid]]) {
    float2 x=float2(input[i*2+0],input[i*2+1]);half2 h=half2(x);float2 y=float2(h);output[i*2+0]=y[0];output[i*2+1]=y[1];
}

kernel void half_round3(const device float *input [[buffer(0)]],device float *output [[buffer(1)]],uint i [[thread_position_in_grid]]) {
    float3 x=float3(input[i*3+0],input[i*3+1],input[i*3+2]);half3 h=half3(x);float3 y=float3(h);output[i*3+0]=y[0];output[i*3+1]=y[1];output[i*3+2]=y[2];
}

kernel void half_round4(const device float *input [[buffer(0)]],device float *output [[buffer(1)]],uint i [[thread_position_in_grid]]) {
    float4 x=float4(input[i*4+0],input[i*4+1],input[i*4+2],input[i*4+3]);half4 h=half4(x);float4 y=float4(h);output[i*4+0]=y[0];output[i*4+1]=y[1];output[i*4+2]=y[2];output[i*4+3]=y[3];
}

kernel void float_cast_int1(const device float *input [[buffer(0)]],device uint *output [[buffer(1)]],uint i [[thread_position_in_grid]]) {
    float x=float(input[i*1+0]);int y=int(x);output[i*1+0]=uint(y);
}

kernel void float_cast_int2(const device float *input [[buffer(0)]],device uint *output [[buffer(1)]],uint i [[thread_position_in_grid]]) {
    float2 x=float2(input[i*2+0],input[i*2+1]);int2 y=int2(x);output[i*2+0]=uint(y[0]);output[i*2+1]=uint(y[1]);
}

kernel void half_cast_int1(const device float *input [[buffer(0)]],device uint *output [[buffer(1)]],uint i [[thread_position_in_grid]]) {
    half x=half(input[i*1+0]);int y=int(x);output[i*1+0]=uint(y);
}

kernel void float_cast_uint1(const device float *input [[buffer(0)]],device uint *output [[buffer(1)]],uint i [[thread_position_in_grid]]) {
    float x=float(input[i*1+0]);uint y=uint(x);output[i*1+0]=uint(y);
}

kernel void float_cast_uint2(const device float *input [[buffer(0)]],device uint *output [[buffer(1)]],uint i [[thread_position_in_grid]]) {
    float2 x=float2(input[i*2+0],input[i*2+1]);uint2 y=uint2(x);output[i*2+0]=uint(y[0]);output[i*2+1]=uint(y[1]);
}

kernel void half_cast_uint1(const device float *input [[buffer(0)]],device uint *output [[buffer(1)]],uint i [[thread_position_in_grid]]) {
    half x=half(input[i*1+0]);uint y=uint(x);output[i*1+0]=uint(y);
}

kernel void float_cast_ushort1(const device float *input [[buffer(0)]],device uint *output [[buffer(1)]],uint i [[thread_position_in_grid]]) {
    float x=float(input[i*1+0]);ushort y=ushort(x);output[i*1+0]=uint(y);
}

kernel void float_cast_ushort2(const device float *input [[buffer(0)]],device uint *output [[buffer(1)]],uint i [[thread_position_in_grid]]) {
    float2 x=float2(input[i*2+0],input[i*2+1]);ushort2 y=ushort2(x);output[i*2+0]=uint(y[0]);output[i*2+1]=uint(y[1]);
}

kernel void float_cast_bool1(const device float *input [[buffer(0)]],device uint *output [[buffer(1)]],uint i [[thread_position_in_grid]]) {
    float x=float(input[i*1+0]);bool y=bool(x);output[i*1+0]=uint(y);
}

kernel void half_cast_bool1(const device float *input [[buffer(0)]],device uint *output [[buffer(1)]],uint i [[thread_position_in_grid]]) {
    half x=half(input[i*1+0]);bool y=bool(x);output[i*1+0]=uint(y);
}

kernel void bool_cast_float1(const device uint *input [[buffer(0)]],device float *output [[buffer(1)]],uint i [[thread_position_in_grid]]) {
    bool x=bool(input[i*1+0]!=0u);float y=float(x);output[i*1+0]=float(y);
}

kernel void bool_cast_float3(const device uint *input [[buffer(0)]],device float *output [[buffer(1)]],uint i [[thread_position_in_grid]]) {
    bool3 x=bool3(input[i*3+0]!=0u,input[i*3+1]!=0u,input[i*3+2]!=0u);float3 y=float3(x);output[i*3+0]=float(y[0]);output[i*3+1]=float(y[1]);output[i*3+2]=float(y[2]);
}

kernel void bool_cast_half3(const device uint *input [[buffer(0)]],device float *output [[buffer(1)]],uint i [[thread_position_in_grid]]) {
    bool3 x=bool3(input[i*3+0]!=0u,input[i*3+1]!=0u,input[i*3+2]!=0u);half3 y=half3(x);output[i*3+0]=float(y[0]);output[i*3+1]=float(y[1]);output[i*3+2]=float(y[2]);
}

kernel void half1_fused_boundary(const device float *input [[buffer(0)]],device float *output [[buffer(1)]],uint i [[thread_position_in_grid]]) {
    half x=half(input[i*3+0]);
    half y=half(input[i*3+1]);
    half z=half(input[i*3+2]);
    half r=fma(x,y,z);output[i*1+0]=float(r);
}

kernel void half3_fused_boundary(const device float *input [[buffer(0)]],device float *output [[buffer(1)]],uint i [[thread_position_in_grid]]) {
    half3 x=half3(input[i*9+0],input[i*9+1],input[i*9+2]);
    half3 y=half3(input[i*9+3],input[i*9+4],input[i*9+5]);
    half3 z=half3(input[i*9+6],input[i*9+7],input[i*9+8]);
    half3 r=fma(x,y,z);output[i*3+0]=float(r[0]);output[i*3+1]=float(r[1]);output[i*3+2]=float(r[2]);
}

kernel void half4_fused_boundary(const device float *input [[buffer(0)]],device float *output [[buffer(1)]],uint i [[thread_position_in_grid]]) {
    half4 x=half4(input[i*12+0],input[i*12+1],input[i*12+2],input[i*12+3]);
    half4 y=half4(input[i*12+4],input[i*12+5],input[i*12+6],input[i*12+7]);
    half4 z=half4(input[i*12+8],input[i*12+9],input[i*12+10],input[i*12+11]);
    half4 r=fma(x,y,z);output[i*4+0]=float(r[0]);output[i*4+1]=float(r[1]);output[i*4+2]=float(r[2]);output[i*4+3]=float(r[3]);
}

kernel void float3_fused_boundary(const device float *input [[buffer(0)]],device float *output [[buffer(1)]],uint i [[thread_position_in_grid]]) {
    float3 x=float3(input[i*9+0],input[i*9+1],input[i*9+2]);
    float3 y=float3(input[i*9+3],input[i*9+4],input[i*9+5]);
    float3 z=float3(input[i*9+6],input[i*9+7],input[i*9+8]);
    float3 r=fma(x,y,z);output[i*3+0]=float(r[0]);output[i*3+1]=float(r[1]);output[i*3+2]=float(r[2]);
}

kernel void float4_fused_boundary(const device float *input [[buffer(0)]],device float *output [[buffer(1)]],uint i [[thread_position_in_grid]]) {
    float4 x=float4(input[i*12+0],input[i*12+1],input[i*12+2],input[i*12+3]);
    float4 y=float4(input[i*12+4],input[i*12+5],input[i*12+6],input[i*12+7]);
    float4 z=float4(input[i*12+8],input[i*12+9],input[i*12+10],input[i*12+11]);
    float4 r=fma(x,y,z);output[i*4+0]=float(r[0]);output[i*4+1]=float(r[1]);output[i*4+2]=float(r[2]);output[i*4+3]=float(r[3]);
}

kernel void half_division_boundary(const device float *input [[buffer(0)]],device float *output [[buffer(1)]],uint i [[thread_position_in_grid]]) {
    half a=half(input[i*2]),b=half(input[i*2+1]);output[i]=float(a/b);
}

kernel void half1_sqrt_exhaustive(const device float *input [[buffer(0)]],device float *output [[buffer(1)]],uint i [[thread_position_in_grid]]) {
    half x=half(input[i]);half r=sqrt(x);output[i]=float(r);
}

kernel void half3_sqrt_exhaustive(const device float *input [[buffer(0)]],device float *output [[buffer(1)]],uint i [[thread_position_in_grid]]) {
    half3 x=half3(input[i*3],input[i*3+1],input[i*3+2]);half3 r=sqrt(x);output[i*3]=float(r.x);output[i*3+1]=float(r.y);output[i*3+2]=float(r.z);
}

kernel void half1_rsqrt_exhaustive(const device float *input [[buffer(0)]],device float *output [[buffer(1)]],uint i [[thread_position_in_grid]]) {
    half x=half(input[i]);half r=rsqrt(x);output[i]=float(r);
}

kernel void unpack_unorm_float(const device uint *input [[buffer(0)]],device float *output [[buffer(1)]],uint i [[thread_position_in_grid]]) {
    float4 v=unpack_unorm4x8_to_float(input[i]);
    output[4*i]=float(v.x);output[4*i+1]=float(v.y);output[4*i+2]=float(v.z);output[4*i+3]=float(v.w);
}

kernel void unpack_unorm_half(const device uint *input [[buffer(0)]],device float *output [[buffer(1)]],uint i [[thread_position_in_grid]]) {
    half4 v=unpack_unorm4x8_to_half(input[i]);
    output[4*i]=float(v.x);output[4*i+1]=float(v.y);output[4*i+2]=float(v.z);output[4*i+3]=float(v.w);
}

// Complete even-width subgroups; output normalization is independent of width.
kernel void subgroup_sum2(const device float *input [[buffer(0)]],device float *output [[buffer(1)]],
                         uint i [[thread_position_in_grid]],ushort width [[threads_per_simdgroup]]) {
    float2 v=simd_sum(float2(input[i],1.0f));
    output[2*i]=v.x;output[2*i+1]=v.y/float(width);
}
kernel void subgroup_sum3(const device float *input [[buffer(0)]],device float *output [[buffer(1)]],
                         uint i [[thread_position_in_grid]],ushort width [[threads_per_simdgroup]],ushort lane [[thread_index_in_simdgroup]]) {
    float3 v=simd_sum(float3(input[i],1.0f,2.0f*float(lane)));
    output[3*i]=v.x;output[3*i+1]=v.y/float(width);output[3*i+2]=v.z/float(width*(width-1));
}
kernel void subgroup_fill_half4(const device half4 *input [[buffer(0)]],device float *output [[buffer(1)]],
                               uint i [[thread_position_in_grid]],ushort width [[threads_per_simdgroup]],ushort lane [[thread_index_in_simdgroup]]) {
    ushort deltas[]={0,1,ushort(width-1),width};
    half4 data=input[i],fill=input[64+i];
    for(uint d=0;d<4;d++) {
        half4 actual=simd_shuffle_and_fill_down(data,fill,deltas[d]);
        uint from=uint(lane)+deltas[d];
        // Independent device-memory lookup, not another subgroup operation.
        half4 expected=input[i-lane+(from%width)+(from>=width?64:0)];
        for(uint c=0;c<4;c++)output[(i*4+d)*4+c]=float(actual[c])-float(expected[c]);
    }
}

kernel void subgroup_fill_half4_windows(const device half4 *input [[buffer(0)]],device float *output [[buffer(1)]],
                                       uint i [[thread_position_in_grid]],ushort lane [[thread_index_in_simdgroup]]) {
    ushort deltas[]={0,1,3,4};half4 data=input[i],fill=input[64+i];
    for(uint d=0;d<4;d++) {
        half4 actual=simd_shuffle_and_fill_down(data,fill,deltas[d],4);
        uint from=uint(lane%4)+deltas[d];
        half4 expected=input[i-(lane%4)+(from%4)+(from>=4?64:0)];
        for(uint c=0;c<4;c++)output[(i*4+d)*4+c]=float(actual[c])-float(expected[c]);
    }
}

kernel void short2_clamp_sweep(const device short2 *input [[buffer(0)]],device short2 *output [[buffer(1)]],
                               uint i [[thread_position_in_grid]]) {
    output[i]=clamp(input[3*i],input[3*i+1],input[3*i+2]);
}
kernel void ushort2_min_sweep(const device ushort2 *input [[buffer(0)]],device ushort2 *output [[buffer(1)]],
                              uint i [[thread_position_in_grid]]) {
    output[i]=min(input[2*i],input[2*i+1]);
}
kernel void half_bits_bool_sweep(const device half *input [[buffer(0)]],device uint *output [[buffer(1)]],
                                 uint i [[thread_position_in_grid]]) {
    output[i]=uint(bool(input[i]));
}

kernel void half_max3_grid(const device half *input [[buffer(0)]],device ushort *output [[buffer(1)]],
                          uint i [[thread_position_in_grid]]) {
    half value=fmax3(input[3*i],input[3*i+1],input[3*i+2]);
    output[i]=isnan(value)?ushort(0x7e00):value==half(0)?ushort(0):as_type<ushort>(value);
}

// Independent 80-digit Decimal oracles cover all inputs in each declared domain.
#define HALF_TRANSCENDENTAL(OP) \
kernel void half_##OP##_normal_domain(const device float *input [[buffer(0)]],device float *output [[buffer(1)]],uint i [[thread_position_in_grid]]) { \
    output[i]=float(OP(half(input[i]))); \
}
HALF_TRANSCENDENTAL(exp)
HALF_TRANSCENDENTAL(log)
HALF_TRANSCENDENTAL(log2)
