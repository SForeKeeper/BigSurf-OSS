#include <metal_stdlib>
using namespace metal;

struct Aggregate { float4 values; int tag; };
struct NestedAggregate { Aggregate first; Aggregate second; uint trailer; };

__attribute__((noinline)) Aggregate transform_aggregate(float4 value, int tag, uint lane) {
    Aggregate r = {value, tag};
    r.values[lane] = r.values[(lane + 1) & 3] + float(tag);
    r.tag = tag * 7;
    return r;
}

__attribute__((noinline)) NestedAggregate transform_nested(float4 value, int tag, uint lane) {
    NestedAggregate r;
    r.first = transform_aggregate(value, tag, lane);
    r.second = transform_aggregate(value.wzyx, -tag, (lane + 2) & 3);
    r.trailer = as_type<uint>(tag) ^ 0xa5a55a5au;
    return r;
}

kernel void aggregate_roundtrip(const device float4 *input [[buffer(0)]],
                                const device char *tags [[buffer(1)]],
                                device uint *output [[buffer(2)]],
                                uint i [[thread_position_in_grid]]) {
    Aggregate r = transform_aggregate(input[i], int(tags[i]), i & 3);
    for (uint j = 0; j < 4; j++) output[i * 5 + j] = as_type<uint>(r.values[j]);
    output[i * 5 + 4] = as_type<uint>(r.tag);
}

kernel void nested_aggregate_roundtrip(const device float4 *input [[buffer(0)]],
                                       const device char *tags [[buffer(1)]],
                                       device uint *output [[buffer(2)]],
                                       uint i [[thread_position_in_grid]]) {
    NestedAggregate r = transform_nested(input[i], int(tags[i]), i & 3);
    for (uint j = 0; j < 4; j++) {
        output[i * 11 + j] = as_type<uint>(r.first.values[j]);
        output[i * 11 + 5 + j] = as_type<uint>(r.second.values[j]);
    }
    output[i * 11 + 4] = as_type<uint>(r.first.tag);
    output[i * 11 + 9] = as_type<uint>(r.second.tag);
    output[i * 11 + 10] = r.trailer;
}
