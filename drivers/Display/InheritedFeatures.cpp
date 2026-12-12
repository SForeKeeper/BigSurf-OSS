// SPDX-License-Identifier: MIT
#include "InheritedFeatures.hpp"

namespace BigSurfDisplay {
namespace {
constexpr unsigned count=19;
Status capture(Registers &registers,const InheritedPower &power,uint8_t pipe,
               uint32_t (&words)[count]) {
    auto status=power.ready();
    if(status!=Status::Ok) return status;
    const uint32_t trans=uint32_t(pipe)*0x1000;
    const uint32_t addresses[]={0x510a0,0x51000,0x41100,
        0x60400+trans,0x60404+trans,0x60800+trans,0x60840+trans,
        0x60900+trans,0x60940+trans,0x600a0+trans,0x60420+trans,
        0x43208+uint32_t(pipe)*0x40,0x78000+uint32_t(pipe)*0x200,
        0x78004+uint32_t(pipe)*0x200,
        0x68180+uint32_t(pipe)*0x800,0x68280+uint32_t(pipe)*0x800,
        0x70b08+trans,0x70c08+trans,0x70d08+trans};
    static_assert(sizeof(addresses)/sizeof(addresses[0])==count,"capture fields");
    for(unsigned i=0;i<count;++i) {
        // Exactly one scaler may be fused in. Never read the absent second one.
        if(i==15 && ((words[2]>>26)&3)==1) { words[i]=0;continue; }
        status=registers.read32(addresses[i],words[i]);
        if(status!=Status::Ok) return status;
        if(words[i]==0xffffffffU) return Status::IO;
        if(i==0 && (words[0]>>14)!=(20U<<8)) return Status::Unsupported;
        if(i==1 && (words[1]&(pipe?1U<<21:1U<<30))) return Status::Unsupported;
        // Unknown capability encodings and removed DSC are not part of this
        // initial path; avoid probing absent engines. No feature is enabled.
        if(i==2 && (((words[2]>>28)&3)!=0 || ((words[2]>>26)&3)>1))
            return Status::Unsupported;
    }
    return Status::Ok;
}
}
Status checkInheritedFeatures(Registers &registers,const InheritedPower &power,uint8_t pipe,
                              InheritedLinkRoute &out) {
    if(pipe>1) return Status::Unsupported;
    if(!(power.pipes()&(1U<<pipe))) return Status::NotReady;
    uint32_t words[2][count]{};
    for(unsigned pass=0;pass<2;++pass) {
        auto status=capture(registers,power,pipe,words[pass]);
        if(status!=Status::Ok) return status;
    }
    for(unsigned i=0;i<count;++i) if(words[0][i]!=words[1][i]) return busyCheck("features-unstable");
    auto status=power.ready();
    if(status!=Status::Ok) return status;
    const auto *w=words[0];
    if(!(w[3]&0x80000000U)) return Status::NotReady;
    const auto port=(w[3]>>27)&15,lanes=((w[3]>>1)&7)+1;
    // Port sync (bit 4) stays refused; CMTG secondary (bit 3) is inherited.
    if(port<1 || port>2 || (lanes!=1 && lanes!=2 && lanes!=4) ||
       ((w[3]>>24)&7)!=2 || ((w[3]>>20)&7)!=0 ||
       (w[3]&0x8000) || (w[4]&0x10)) return Status::Unsupported;
    // A clear enable does not prove PSR has finished its exit sequence.
    // VRR: DCB adjust (28) and CMRR (27) stay refused. VRR_ENABLE is accepted
    // only with FLIP_LINE_EN, the form whose vmin/vmax/flipline Linux reads.
    if((w[5]&0x80000000U) || (w[6]&0xe0000000U) ||
       (w[7]&0x80000000U) || (w[8]&0xf0000000U) ||
       (w[9]&0xc4000000U) || (w[10]&0x18000000U) ||
       ((w[10]&0x80000000U) && !(w[10]&0x20000000U)) ||
       (w[11]&0x80000000U) || (w[12]&0xf8f00000U) ||
       (w[13]&0xc0008000U) || (w[15]&0x80000000U)) return Status::Unsupported;
    // Scaler 1 only as the pipe's (pfit) scaler, as skl_pipe_scaler_get_hw_state:
    // EN with PS_BINDING_PIPE. A plane-bound scaler stays refused.
    if((w[14]&0x80000000U) && (w[14]&0x0e000000U)) return Status::Unsupported;
    // Include an enabled but currently idle DSB: it could arm a later update.
    if((w[16]|w[17]|w[18])&0x80000001U) return busyCheck("dsb-busy");
    out={uint8_t(port-1),uint8_t(lanes),w[4],w[10],(w[14]&0x80000000U)?w[14]:0U};
    return Status::Ok;
}
}
