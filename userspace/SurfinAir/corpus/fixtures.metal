#include <metal_stdlib>
using namespace metal;

constant uint scale [[function_constant(0)]];

kernel void integer_branch(const device uint *input [[buffer(0)]],
                           device uint *output [[buffer(1)]],
                           constant uint &count [[buffer(2)]],
                           uint i [[thread_position_in_grid]]) {
    if (i < count) {
        uint x = input[i];
        output[i] = (x & 1u) ? ((x << 3u) ^ 0x55u) : (x + 7u);
    }
}

// GPU D4a (Setup Assistant's textFragment): a device pointer that is a table entry or nullptr. The AIR holds a phi
// of a buffer pointer and null, a select against null and pointer comparisons.
kernel void null_device_pointer(const device int *table [[buffer(0)]], device int *output [[buffer(1)]],
                                const device int2 *coords [[buffer(2)]], uint i [[thread_position_in_grid]]) {
    int w = table[0], h = table[1];
    int2 c = coords[i];
    const device int *cell = nullptr;
    if (c.x >= 0 && c.y >= 0 && c.x < w && c.y < h) cell = table + table[2 + c.x + c.y * w];
    const device int *alt = (c.x & 1) ? cell : nullptr;
    int r;
    if (cell == nullptr) r = -1;
    else if (*cell == 0) r = -2;
    else r = *cell;
    output[2 * i] = r;
    output[2 * i + 1] = alt == cell ? 1 : (alt ? 2 : 0);
}

kernel void specialize(const device uint *input [[buffer(0)]],
                       device uint *output [[buffer(1)]],
                       uint i [[thread_position_in_grid]]) {
    output[i] = input[i] * scale + 1u;
}

kernel void float_exact(const device float *input [[buffer(0)]],
                        device float *output [[buffer(1)]],
                        uint i [[thread_position_in_grid]]) {
    output[i] = input[i] * 2.0f + 0.5f;
}

kernel void half_round(const device float *input [[buffer(0)]],
                       device float *output [[buffer(1)]],
                       uint i [[thread_position_in_grid]]) {
    output[i] = float(half(input[i]));
}

kernel void shared_reverse(const device uint *input [[buffer(0)]],
                           device uint *output [[buffer(1)]],
                           uint i [[thread_position_in_threadgroup]]) {
    threadgroup uint scratch[32];
    scratch[i] = input[i];
    threadgroup_barrier(mem_flags::mem_threadgroup);
    output[i] = scratch[31u - i];
}

kernel void atomic_total(device atomic_uint *output [[buffer(0)]],
                         uint i [[thread_position_in_grid]]) {
    atomic_fetch_add_explicit(output, i, memory_order_relaxed);
}

struct Raster { float4 position [[position]]; float2 uv; };
vertex Raster fullscreen(uint i [[vertex_id]]) {
    const float2 p[] = {float2(-1, -1), float2(3, -1), float2(-1, 3)};
    Raster r;
    r.position = float4(p[i], 0, 1);
    r.uv = float2((p[i].x + 1) * 0.5f, (1 - p[i].y) * 0.5f);
    return r;
}
fragment float4 solid_red() { return float4(1, 0, 0, 1); }
fragment float4 nearest_copy(Raster in [[stage_in]], texture2d<float> image [[texture(0)]],
                              sampler sampling [[sampler(0)]]) {
    return image.sample(sampling, in.uv);
}

fragment half4 unorm_profile_half(float4 position [[position]], constant float2 *coordinates [[buffer(0)]],
                                  texture2d<half> image [[texture(3)]], sampler state [[sampler(0)]]) {
    return image.sample(state, coordinates[uint(position.y)*64+uint(position.x)]);
}
fragment half4 unorm_profile_float(float4 position [[position]], constant float2 *coordinates [[buffer(0)]],
                                   texture2d<float> image [[texture(3)]], sampler state [[sampler(0)]]) {
    uint bits=as_type<uint>(image.sample(state,coordinates[uint(position.y)*64+uint(position.x)]).r);
    return half4(bits&255,(bits>>8)&255,(bits>>16)&255,bits>>24);
}

fragment float4 framebuffer_rotate(float4 previous [[color(0)]]) {
    return previous.yzxw;
}

fragment float4 blend_half_red() { return float4(0.5, 0, 0, 0.5); }
fragment float4 blend_straight_red() { return float4(1, 0, 0, 0.5); }

struct OrderedRaster { float4 position [[position]]; uint primitive [[flat]]; };
vertex OrderedRaster overlapping_triangles(uint i [[vertex_id]]) {
    const float2 p[] = {float2(-1,-1), float2(3,-1), float2(-1,3)};
    return OrderedRaster{float4(p[i % 3],0,1), i / 3};
}
fragment float4 framebuffer_ordered(OrderedRaster in [[stage_in]], float4 previous [[color(0)]]) {
    if(in.primitive == 0) return float4(0,0,1,1);
    return previous.yzxw;
}

// xy makes dx vary between quad rows and dy vary between quad columns.
// Coarse derivatives cannot satisfy the per-pixel analytic oracle.
fragment float4 derivative_float(Raster in [[stage_in]]) {
    float t=(in.position.x-0.5f)*(in.position.y-0.5f);
    return float4(dfdx(t),dfdy(t),fwidth(t),255.0f)/255.0f;
}
fragment float4 derivative_half(Raster in [[stage_in]]) {
    half t=half((in.position.x-0.5f)*(in.position.y-0.5f));
    return float4(float(dfdx(t)),float(dfdy(t)),float(fwidth(t)),255.0f)/255.0f;
}

fragment float4 sparse_textures(Raster in [[stage_in]], texture2d<float> a [[texture(3)]],
                               texture2d<half> b [[texture(9)]], sampler sa [[sampler(0)]],sampler sb [[sampler(1)]]) {
    float4 x=a.sample(sa,float2(0.5f));half4 y=b.sample(sb,float2(0.5f));
    return float4(x.r,float(y.g),x.b+float(y.b),1.0f);
}
// #938 (Apple's Metal HUD: tex[in.texture]): texture and sampler array arguments indexed by a per-pixel value, a
// constant-buffer value and constants. Each element is its own texture(n + k) / sampler(n + k) binding.
fragment float4 texture_array_varying(Raster in [[stage_in]], array<texture2d<float>, 3> t [[texture(2)]],
                                      sampler s [[sampler(0)]]) {
    return t[uint(in.position.x) % 3].sample(s, float2(0.5f));
}
fragment float4 texture_array_uniform(Raster in [[stage_in]], array<texture2d<float>, 3> t [[texture(2)]],
                                      sampler s [[sampler(0)]], constant uint &k [[buffer(0)]]) {
    return t[k].sample(s, float2(0.5f));
}
fragment float4 texture_array_constant(Raster in [[stage_in]], array<texture2d<float>, 3> t [[texture(2)]],
                                       sampler s [[sampler(0)]]) {
    return float4(t[1].sample(s, float2(0.5f)).r, t[2].sample(s, float2(0.5f)).g, t[0].sample(s, float2(0.5f)).b, 1.0f);
}
fragment float4 sampler_array_varying(Raster in [[stage_in]], texture2d<half> t [[texture(3)]],
                                      array<sampler, 2> s [[sampler(0)]]) {
    return float4(t.sample(s[uint(in.position.x) & 1], float2(0.625f, 0.5f)));
}
fragment float4 volume_texture(Raster in [[stage_in]], texture3d<float> a [[texture(3)]],sampler s [[sampler(1)]]) {
    return a.sample(s,float3(0.5f));
}

struct DualOutput { float4 primary [[color(0)]]; half4 auxiliary [[color(1)]]; };
fragment DualOutput dual_output() {
    DualOutput r;r.primary=float4(1,0,0,1);r.auxiliary=half4(-2,0.5h,4,1);return r;
}

fragment float4 high_buffer(constant float4 &color [[buffer(9)]]) { return color; }

fragment half4 half_alpha_copy(Raster in [[stage_in]], texture2d<half> image [[texture(3)]], sampler state [[sampler(0)]]) {
    return image.sample(state, in.uv);
}

fragment float4 byte_uniform(constant uchar *values [[buffer(0)]]) {
    return float4(values[12],values[13],values[33],values[34])/255.0f;
}

fragment half4 signed_byte_sample(Raster in [[stage_in]], constant char *flags [[buffer(0)]], texture2d<half> image [[texture(3)]], sampler state [[sampler(0)]]) {
    if (flags[14]>=0) return half4(1);
    return image.sample(state,in.uv);
}

fragment half4 half_sample_fetch(Raster in [[stage_in]], half4 previous [[color(0)]], texture2d<half> image [[texture(3)]], sampler state [[sampler(0)]]) {
    return image.sample(state,in.uv)+previous;
}

fragment half4 mode_switch(Raster in [[stage_in]], constant uchar *modes [[buffer(0)]], texture2d<half> image [[texture(3)]], sampler state [[sampler(0)]]) {
    half4 color=image.sample(state,in.uv);
    switch(modes[uint(in.position.x)]) {
    case 1:color.a=1;break;
    case 2:color=color.wzyx;break;
    case 37:color=half4(1);break;
    case 3:color.x=half(3)/64;break;
    case 4:color.y=half(4)/64;break;
    case 5:color.z=half(5)/64;break;
    case 6:color.x=half(6)/64;break;
    case 7:color.y=half(7)/64;break;
    case 8:color.z=half(8)/64;break;
    case 9:color.x=half(9)/64;break;
    case 10:color.y=half(10)/64;break;
    case 11:color.z=half(11)/64;break;
    case 12:color.x=half(12)/64;break;
    case 13:color.y=half(13)/64;break;
    case 14:color.z=half(14)/64;break;
    case 15:color.x=half(15)/64;break;
    case 16:color.y=half(16)/64;break;
    case 17:color.z=half(17)/64;break;
    case 18:color.x=half(18)/64;break;
    case 19:color.y=half(19)/64;break;
    case 20:color.z=half(20)/64;break;
    case 21:color.x=half(21)/64;break;
    case 22:color.y=half(22)/64;break;
    case 23:color.z=half(23)/64;break;
    case 24:color.x=half(24)/64;break;
    case 25:color.y=half(25)/64;break;
    case 26:color.z=half(26)/64;break;
    case 27:color.x=half(27)/64;break;
    case 28:color.y=half(28)/64;break;
    case 29:color.z=half(29)/64;break;
    case 30:color.x=half(30)/64;break;
    case 31:color.y=half(31)/64;break;
    case 32:color.z=half(32)/64;break;
    case 33:color.x=half(33)/64;break;
    case 34:color.y=half(34)/64;break;
    case 35:color.z=half(35)/64;break;
    case 36:color.x=half(36)/64;break;
    case 38:color.z=half(38)/64;break;
    case 39:color.x=half(39)/64;break;
    case 40:color.y=half(40)/64;break;
    case 41:color.z=half(41)/64;break;
    case 42:color.x=half(42)/64;break;
    case 43:color.y=half(43)/64;break;
    case 44:color.z=half(44)/64;break;
    case 45:color.x=half(45)/64;break;
    case 46:color.y=half(46)/64;break;
    case 47:color.z=half(47)/64;break;
    case 48:color.x=half(48)/64;break;
    default:break;
    }
    return color;
}

// Three ordered primitives: discarded lanes must leave the previous pixel intact.
fragment float4 framebuffer_discard(OrderedRaster in [[stage_in]], float4 previous [[color(0)]]) {
    uint x=uint(in.position.x);
    if ((in.primitive==0 && (x&1)==0) || (in.primitive==1 && (x&3)==1)) discard_fragment();
    return in.primitive==0 ? float4(0,0,1,1) : previous.yzxw;
}
fragment float4 framebuffer_discard_all(float4 previous [[color(0)]]) {
    discard_fragment();
    return previous.yzxw;
}

fragment DualOutput dual_fetch(Raster in [[stage_in]], float4 previous [[color(0)]], half4 auxiliary [[color(1)]]) {
    if ((uint(in.position.x)&1)==0) discard_fragment();
    DualOutput result;
    result.primary=float4(float(auxiliary.x)*0.25f+0.5f,float(auxiliary.y),previous.x,1.0f);
    result.auxiliary=half4(-2,0.5h,4,1);
    return result;
}

fragment half4 blend_half_grid(Raster in [[stage_in]], constant half4 *colors [[buffer(0)]]) {
    return colors[uint(in.position.y)*64+uint(in.position.x)];
}

fragment half4 vector_derivatives_float(Raster in [[stage_in]]) {
    float x=in.position.x-0.5f,y=in.position.y-0.5f;
    float2 value=float2(x*x-y*y,x*(y-32.0f));
    return half4(half2(dfdx(value)),half2(dfdy(value)));
}

fragment half4 vector_width_float(Raster in [[stage_in]]) {
    float x=in.position.x-0.5f,y=in.position.y-0.5f;
    float2 value=float2(x*x-y*y,x*(y-32.0f));
    return half4(half2(fwidth(value)),half(0),half(1));
}

fragment half4 vector_derivatives_half(Raster in [[stage_in]]) {
    float x=in.position.x-0.5f,y=in.position.y-0.5f;
    half2 value=half2(x*x-y*y,x*(y-32.0f));
    return half4(half2(dfdx(value)),half2(dfdy(value)));
}

fragment half4 vector_width_half(Raster in [[stage_in]]) {
    float x=in.position.x-0.5f,y=in.position.y-0.5f;
    half2 value=half2(x*x-y*y,x*(y-32.0f));
    return half4(half2(fwidth(value)),half(0),half(1));
}

fragment half4 quad_vector_float(Raster in [[stage_in]],constant ushort &mask [[buffer(0)]]) {
    float x=in.position.x-0.5f,y=in.position.y-0.5f;
    float2 value=float2(3*x+5*y,x*x-y*y);
    return half4(half2(quad_shuffle_xor(value,mask)),half(0),half(1));
}
fragment half4 quad_vector_half(Raster in [[stage_in]],constant ushort &mask [[buffer(0)]]) {
    float x=in.position.x-0.5f,y=in.position.y-0.5f;
    half4 value=half4(x,y,x*x-y*y,x*(y-32));
    return quad_shuffle_xor(value,mask);
}

fragment half4 texture_read_float_uint(Raster in [[stage_in]], texture2d<float, access::read> image [[texture(3)]]) {
    uint2 pixel = uint2(in.position.xy);
    uint2 coord = uint2((pixel.x * 3 + 5) % image.get_width(), (pixel.y * 5 + pixel.x + 2) % image.get_height());
    return half4(image.read(uint2(coord)));
}

fragment half4 texture_read_float_ushort(Raster in [[stage_in]], texture2d<float, access::read> image [[texture(3)]]) {
    uint2 pixel = uint2(in.position.xy);
    uint2 coord = uint2((pixel.x * 3 + 5) % image.get_width(), (pixel.y * 5 + pixel.x + 2) % image.get_height());
    return half4(image.read(ushort2(coord)));
}

fragment half4 texture_read_half_uint(Raster in [[stage_in]], texture2d<half, access::read> image [[texture(3)]]) {
    uint2 pixel = uint2(in.position.xy);
    uint2 coord = uint2((pixel.x * 3 + 5) % image.get_width(), (pixel.y * 5 + pixel.x + 2) % image.get_height());
    return half4(image.read(uint2(coord)));
}

fragment half4 texture_read_half_ushort(Raster in [[stage_in]], texture2d<half, access::read> image [[texture(3)]]) {
    uint2 pixel = uint2(in.position.xy);
    uint2 coord = uint2((pixel.x * 3 + 5) % image.get_width(), (pixel.y * 5 + pixel.x + 2) % image.get_height());
    return half4(image.read(ushort2(coord)));
}

fragment half4 mip_sample_float(Raster in [[stage_in]], constant float *lods [[buffer(0)]], texture2d<float> image [[texture(3)]], sampler state [[sampler(1)]]) {
    return half4(image.sample(state,float2(0.375,0.625),level(lods[uint(in.position.x)%16])));
}

fragment half4 mip_const_float_nearest(Raster in [[stage_in]], constant float *lods [[buffer(0)]], texture2d<float> image [[texture(3)]]) {
    constexpr sampler state(coord::normalized,address::clamp_to_edge,filter::linear,mip_filter::nearest);
    return half4(image.sample(state,float2(0.375,0.625),level(lods[uint(in.position.x)%16])));
}

fragment half4 mip_const_float_linear(Raster in [[stage_in]], constant float *lods [[buffer(0)]], texture2d<float> image [[texture(3)]]) {
    constexpr sampler state(coord::normalized,address::clamp_to_edge,filter::linear,mip_filter::linear);
    return half4(image.sample(state,float2(0.375,0.625),level(lods[uint(in.position.x)%16])));
}

fragment half4 mip_sample_half(Raster in [[stage_in]], constant float *lods [[buffer(0)]], texture2d<half> image [[texture(3)]], sampler state [[sampler(1)]]) {
    return half4(image.sample(state,float2(0.375,0.625),level(lods[uint(in.position.x)%16])));
}

fragment half4 mip_const_half_nearest(Raster in [[stage_in]], constant float *lods [[buffer(0)]], texture2d<half> image [[texture(3)]]) {
    constexpr sampler state(coord::normalized,address::clamp_to_edge,filter::linear,mip_filter::nearest);
    return half4(image.sample(state,float2(0.375,0.625),level(lods[uint(in.position.x)%16])));
}

fragment half4 mip_const_half_linear(Raster in [[stage_in]], constant float *lods [[buffer(0)]], texture2d<half> image [[texture(3)]]) {
    constexpr sampler state(coord::normalized,address::clamp_to_edge,filter::linear,mip_filter::linear);
    return half4(image.sample(state,float2(0.375,0.625),level(lods[uint(in.position.x)%16])));
}

fragment half4 volume_sample_float(Raster in [[stage_in]], constant float4 *coords [[buffer(0)]], texture3d<float> image [[texture(3)]], sampler state [[sampler(1)]]) {
    float4 coordinate=coords[uint(in.position.y)*64+uint(in.position.x)];
    return half4(image.sample(state,coordinate.xyz,level(coordinate.w)));
}

fragment half4 volume_sample_half(Raster in [[stage_in]], constant float4 *coords [[buffer(0)]], texture3d<half> image [[texture(3)]], sampler state [[sampler(1)]]) {
    float4 coordinate=coords[uint(in.position.y)*64+uint(in.position.x)];
    return half4(image.sample(state,coordinate.xyz,level(coordinate.w)));
}

fragment half4 line_sample_float_plain(Raster in [[stage_in]], constant float4 *coords [[buffer(0)]], texture1d<float> image [[texture(3)]], sampler state [[sampler(1)]]) {
    float4 coordinate=coords[uint(in.position.y)*64+uint(in.position.x)];
    return half4(image.sample(state,coordinate.x));
}

fragment half4 line_sample_float_array(Raster in [[stage_in]], constant float4 *coords [[buffer(0)]], texture1d_array<float> image [[texture(3)]], sampler state [[sampler(1)]]) {
    float4 coordinate=coords[uint(in.position.y)*64+uint(in.position.x)];
    return half4(image.sample(state,coordinate.x,uint(coordinate.y)));
}

fragment half4 line_sample_half_plain(Raster in [[stage_in]], constant float4 *coords [[buffer(0)]], texture1d<half> image [[texture(3)]], sampler state [[sampler(1)]]) {
    float4 coordinate=coords[uint(in.position.y)*64+uint(in.position.x)];
    return half4(image.sample(state,coordinate.x));
}

fragment half4 line_sample_half_array(Raster in [[stage_in]], constant float4 *coords [[buffer(0)]], texture1d_array<half> image [[texture(3)]], sampler state [[sampler(1)]]) {
    float4 coordinate=coords[uint(in.position.y)*64+uint(in.position.x)];
    return half4(image.sample(state,coordinate.x,uint(coordinate.y)));
}

fragment float4 texture_read_uint_bytes(Raster in [[stage_in]], texture2d<uint, access::read> image [[texture(3)]]) {
    uint2 pixel = uint2(in.position.xy);
    uint2 coord = uint2(pixel.x / 4, pixel.y);
    uint4 value = image.read(coord);
    return float4((value >> (8 * (pixel.x % 4))) & uint4(255)) / 255.0f;
}

struct TripleOutput {float4 primary [[color(0)]];half4 auxiliary [[color(1)]];float scalar [[color(2)]];};
fragment TripleOutput scalar_target_write(Raster in [[stage_in]]) {
    float value=float(int(in.position.x)%17-8);
    return {float4(1,0,0,1),half4(0.5h,1.0h,2.0h,4.0h),value};
}
fragment TripleOutput scalar_target_fetch(Raster in [[stage_in]],float previous [[color(2)]]) {
    return {float4(previous/255.0f,0,0,1),half4(half(previous/8.0f),1.0h,2.0h,4.0h),previous+1.0f};
}
