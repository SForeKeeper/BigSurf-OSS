// SPDX-License-Identifier: GPL-2.0-or-later
// Intel DBGC wire contract, Linux v7.3 btintel_pcie.c/.h.
#pragma once
#include "TransportLayout.hpp"
namespace be201bt {
constexpr unsigned DebugBufferCount=16;
constexpr size_t DebugBufferSize=256*1024;
struct DebugBuffer {uint32_t low,high,size;};
struct DebugFragment {uint32_t magic,version,payloadSize,count;DebugBuffer buffers[DebugBufferCount];};
static_assert(sizeof(DebugFragment)==208,"Linux DBGC fragment size");
static_assert(offsetof(DebugFragment,buffers)==16,"Linux DBGC buffer offset");
static_assert(offsetof(Context,debugAddress)==112 && offsetof(Context,debugFlags)==124,"context DBGC offsets");
inline bool debugRange(uint64_t start,size_t size) {return start && size && start<=UINT64_MAX-(size-1);}
inline bool debugOverlap(uint64_t a,size_t as,uint64_t b,size_t bs) {
    return a<=b+bs-1 && b<=a+as-1; // Caller first validates both ranges.
}
inline bool prepareDebugContext(Context &context,DebugFragment &fragment,uint64_t fragmentAddress,
                                const uint64_t *buffers,size_t count) {
    if(!buffers || count!=DebugBufferCount || !debugRange(fragmentAddress,sizeof(fragment)))return false;
    for(unsigned i=0;i<count;++i) {
        if(!debugRange(buffers[i],DebugBufferSize) || debugOverlap(fragmentAddress,sizeof(fragment),buffers[i],DebugBufferSize))return false;
        for(unsigned j=0;j<i;++j)if(debugOverlap(buffers[i],DebugBufferSize,buffers[j],DebugBufferSize))return false;
    }
    fragment={};fragment.magic=0xa5a5a5a5;fragment.version=1;fragment.payloadSize=196;fragment.count=16;
    for(unsigned i=0;i<count;++i)fragment.buffers[i]={static_cast<uint32_t>(buffers[i]),static_cast<uint32_t>(buffers[i]>>32),262144};
    context.debugAddress=fragmentAddress;context.debugSize=sizeof(fragment);
    context.debugFlags=0x10; // dbg_output_mode=1 in bits 4..7; early_enable/preset=0.
    return true;
}
}
