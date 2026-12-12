// SPDX-License-Identifier: MIT
// Portable DMAR parser and DMA decision; the IOKit input gathering is built
// and audited only in the kernel candidate.
#include "../GpuDma.hpp"
#include <cstdio>
#include <cstdlib>
#include <string>
#include <vector>
using namespace BigSurfGpu;
static unsigned checks;
#define CHECK(x) do { ++checks; if (!(x)) { std::fprintf(stderr,"dma FAIL line %d: %s\n",__LINE__,#x); std::abort(); } } while (0)

namespace {
void put16(std::vector<uint8_t> &t, size_t at, uint16_t v) { t[at]=uint8_t(v); t[at+1]=uint8_t(v>>8); }
void put32(std::vector<uint8_t> &t, size_t at, uint32_t v) { for(int i=0;i<4;++i) t[at+i]=uint8_t(v>>(8*i)); }
void put64(std::vector<uint8_t> &t, size_t at, uint64_t v) { put32(t,at,uint32_t(v)); put32(t,at+4,uint32_t(v>>32)); }
// One DRHD with the given endpoint scopes (bus, device, function).
void drhd(std::vector<uint8_t> &t, uint64_t base, uint16_t segment,
          std::vector<std::vector<uint8_t>> scopes) {
    const size_t at=t.size();
    size_t bytes=16;
    for(auto &s:scopes) bytes+=s.size();
    t.resize(at+bytes,0);
    put16(t,at,0); put16(t,at+2,uint16_t(bytes)); put16(t,at+6,segment); put64(t,at+8,base);
    size_t s=at+16;
    for(auto &scope:scopes) { for(auto b:scope) t[s++]=b; }
}
std::vector<uint8_t> endpoint(uint8_t bus, uint8_t device, uint8_t function) {
    return {1,8,0,0,0,bus,device,function};
}
void finish(std::vector<uint8_t> &t) {
    put32(t,4,uint32_t(t.size()));
    t[9]=0; uint8_t sum=0;
    for(auto b:t) sum=uint8_t(sum+b);
    t[9]=uint8_t(-sum);
}
// Lunar Lake shape: a GFX-only unit for 00:02.0, then an INCLUDE_PCI_ALL unit.
std::vector<uint8_t> lunarLake() {
    std::vector<uint8_t> t(48,0);
    t[0]='D'; t[1]='M'; t[2]='A'; t[3]='R'; t[8]=1; t[36]=45; t[37]=5;
    drhd(t,0xfed90000,0,{endpoint(0,2,0)});
    drhd(t,0xfed91000,0,{});
    t[48+24+4]=1; // second unit's INCLUDE_PCI_ALL flag
    finish(t);
    return t;
}
}

static void parser() {
    auto t=lunarLake(); DmarInfo info;
    CHECK(parseDmar(t.data(),t.size(),info));
    CHECK(info.unitCount==2 && info.structureCount==2 && info.gfxUnit==0);
    CHECK(info.units[0].base==0xfed90000 && info.units[0].gfx && info.units[0].scopes==1);
    CHECK(info.units[1].base==0xfed91000 && !info.units[1].gfx && (info.units[1].flags&1));
    CHECK(info.hostAddressWidth==45);
    // Checksum, signature, truncation and length must all hold.
    auto bad=t; bad[60]^=1; CHECK(!parseDmar(bad.data(),bad.size(),info) && info.gfxUnit==-1);
    bad=t; bad[0]='X'; CHECK(!parseDmar(bad.data(),bad.size(),info));
    CHECK(!parseDmar(t.data(),t.size()-1,info));
    CHECK(!parseDmar(t.data(),47,info) && !parseDmar(nullptr,t.size(),info));
    // A short or overrunning scope, or an odd path, is malformed.
    for(uint8_t length:{uint8_t(5),uint8_t(7),uint8_t(9)}) {
        auto s=t; s[48+16+1]=length; finish(s); CHECK(!parseDmar(s.data(),s.size(),info));
    }
    // Two claims of 00:02.0 are refused; other devices are not GFX.
    std::vector<uint8_t> two(48,0); two[0]='D'; two[1]='M'; two[2]='A'; two[3]='R';
    drhd(two,0x1000,0,{endpoint(0,2,0)}); drhd(two,0x2000,0,{endpoint(0,2,0)}); finish(two);
    CHECK(!parseDmar(two.data(),two.size(),info));
    std::vector<uint8_t> other(48,0); other[0]='D'; other[1]='M'; other[2]='A'; other[3]='R';
    drhd(other,0x1000,0,{endpoint(0,2,1),endpoint(1,2,0)}); drhd(other,0x2000,1,{endpoint(0,2,0)}); finish(other);
    CHECK(parseDmar(other.data(),other.size(),info) && info.gfxUnit==-1 && info.units[0].scopes==2);
}
static void decision() {
    auto t=lunarLake(); DmarInfo info; CHECK(parseDmar(t.data(),t.size(),info));
    // The Surface as Lane D logged it: DisableIoMapper=True, gSystem 0, no
    // iommu-parent, GSTS of the GFX unit read with TES clear: identity.
    DmaInputs in; in.systemMapper=SystemMapper::None; in.dmarValid=true; in.dmar=&info;
    in.gstsRead=true; in.gsts=0;
    auto d=decideDma(in);
    CHECK(d.choice==DmaChoice::QualifiedIdentity && d.reason==DmaReason::Identity && d.gfxUnitBase==0xfed90000);
    CHECK(std::string(dmaChoiceName(d.choice))=="identity");
    in.gsts=dmarGstsTes; d=decideDma(in);
    CHECK(d.choice==DmaChoice::Refuse && d.reason==DmaReason::TranslationOn && d.gsts==dmarGstsTes);
    CHECK(std::string(dmaReasonName(d.reason))=="tes-set");
    in.gsts=0x40000000; CHECK(decideDma(in).choice==DmaChoice::QualifiedIdentity); // other GSTS bits
    in.gsts=0; in.gstsRead=false; CHECK(decideDma(in).reason==DmaReason::GstsUnread);
    in.gstsRead=true; in.iommuParent=true; CHECK(decideDma(in).reason==DmaReason::IommuParent);
    in.iommuParent=false;
    for(auto m:{SystemMapper::Unknown,SystemMapper::Pending,SystemMapper::Live}) {
        in.systemMapper=m; CHECK(decideDma(in).reason==DmaReason::SystemMapperSet);
    }
    in.systemMapper=SystemMapper::None; in.dmarValid=false;
    CHECK(decideDma(in).reason==DmaReason::NoDmar && decideDma(in).choice==DmaChoice::Refuse);
    in.dmarValid=true; info.gfxUnit=-1;
    CHECK(decideDma(in).reason==DmaReason::NoGfxUnit);
    // A device mapper always selects mapped mode, whatever else is present.
    DmaInputs mapped; mapped.deviceMapper=true; mapped.iommuParent=true;
    d=decideDma(mapped);
    CHECK(d.choice==DmaChoice::DeviceMapped && d.reason==DmaReason::Mapper);
    // Default inputs never qualify identity.
    CHECK(decideDma(DmaInputs{}).choice==DmaChoice::Refuse);
}
int main() {
    parser(); decision();
    std::printf("{\"PASS\":%u,\"FAIL\":0}\n",checks);
}
