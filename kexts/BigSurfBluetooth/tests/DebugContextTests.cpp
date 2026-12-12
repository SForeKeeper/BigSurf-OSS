// SPDX-License-Identifier: GPL-2.0-or-later
#include "DebugContext.hpp"
#include <cstdio>
#include <cstdlib>
#include <cstring>
using namespace be201bt;
static unsigned checks;
static void check(bool ok,const char *message){++checks;if(!ok){std::fprintf(stderr,"FAIL %s\n",message);std::exit(1);}}
static uint32_t read32(const uint8_t *p){return uint32_t(p[0])|uint32_t(p[1])<<8|uint32_t(p[2])<<16|uint32_t(p[3])<<24;}
int main() {
    Context context={};context.version=1;context.size=152;context.txDescriptors=0x778899;
    DebugFragment fragment={};uint64_t addresses[16];
    for(unsigned i=0;i<16;++i)addresses[i]=0x123400000000ULL+i*0x80000;
    auto build=[&](){return prepareDebugContext(context,fragment,0xabcde000,addresses,16);};
    check(build(),"16 noncontiguous 64-bit IOVA buffers accepted");
    const auto *wire=reinterpret_cast<const uint8_t *>(&fragment);
    check(sizeof(fragment)==208 && read32(wire)==0xa5a5a5a5 && read32(wire+4)==1 &&
          read32(wire+8)==196 && read32(wire+12)==16,"literal Linux DBGC header and payload length");
    for(unsigned i=0;i<16;++i)check(read32(wire+16+i*12)==i*0x80000 && read32(wire+20+i*12)==0x1234 &&
          read32(wire+24+i*12)==0x40000,"all fragment IOVA high/low words and 256 KiB sizes encoded");
    wire=reinterpret_cast<const uint8_t *>(&context);
    check(read32(wire+112)==0xabcde000 && !read32(wire+116) && read32(wire+120)==208 && read32(wire+124)==0x10,
          "context advertises DRAM output mode 1, real fragment address and size");
    check(context.version==1 && context.size==152 && context.txDescriptors==0x778899,"DBGC does not disturb ring context");
    const auto savedContext=context;const auto savedFragment=fragment;
    addresses[0]=0;check(!build() && !std::memcmp(&context,&savedContext,sizeof(context)) &&
          !std::memcmp(&fragment,&savedFragment,sizeof(fragment)),"invalid DMA range cannot partially publish debug context");
    addresses[0]=UINT64_MAX-0x100;check(!build(),"buffer range cannot wrap 64-bit address space");
    addresses[0]=addresses[1];check(!build(),"aliased buffers rejected");
    addresses[0]=addresses[1]-1;check(!build(),"partially overlapping buffers rejected");
    addresses[0]=0xabcde000;check(!build(),"fragment storage cannot overlap a firmware log buffer");
    addresses[0]=0x123400000000ULL;
    check(!prepareDebugContext(context,fragment,0,addresses,16) &&
          !prepareDebugContext(context,fragment,UINT64_MAX-100,addresses,16),"invalid fragment address bounded");
    check(!prepareDebugContext(context,fragment,0xabcde000,nullptr,16) &&
          !prepareDebugContext(context,fragment,0xabcde000,addresses,15),"complete buffer vector required");
    addresses[0]=addresses[1]-0x40000;check(build(),"adjacent nonoverlapping buffers accepted");
    std::printf("PASS DebugContextTests checks=%u\n",checks);
}
