// SPDX-License-Identifier: BSD-3-Clause
// One REPLY_RX_MPDU_CMD (64-byte BZ descriptor + MPDU) normalized to the
// 802.11 frame the stack sees: Linux mld/rx.c:2020-2165 iwl_mld_rx_mpdu,
// :1907-1959 iwl_mld_rx_crypto and :1544-1626 iwl_mld_build_rx_skb. Pure and
// host-testable.
//
// When the device aligns the payload (mac_flags2 PAD) the two pad bytes sit
// after the MAC header *and* the security header ("The padding is inserted
// after the IV", rx.c:1570-1576): a CCMP QoS Data frame is header (26) + IV
// (8) + pad (2) + body, an unprotected one (EAPOL M1/M3) header + pad + body.
// The trailing MIC/CRC bytes the device left (mac_flags1) are dropped.
#pragma once
#include "Protocol.hpp"
namespace bigsurf {
// mac80211 ieee80211_hdrlen for data and management frames; 0 otherwise.
inline unsigned macHeaderLength(const uint8_t *f) {
    const unsigned type=(f[0]>>2)&3;const bool order=f[1]&0x80;
    if(type==2) {
        unsigned length=(f[1]&3)==3?30:24;
        if(f[0]&0x80){length+=2;if(order)length+=4;}
        return length;
    }
    if(type==0)return order?28:24;
    return 0;
}
// Descriptor fields (fw/api/rx.h iwl_rx_mpdu_desc, v3 tail).
struct RxMpdu {
    uint32_t status=0,reorder=0,rate=0;uint8_t macFlags1=0,macFlags2=0,amsduInfo=0,channel=0,energyA=0,energyB=0;
    unsigned header=0,crypt=0,pad=0,length=0;
};
enum class RxLayout {Ok,Short,Lied,BadStatus,Control,Truncated};
// iwl_mld_rx_crypto (rx.c:1907-1959): an unprotected frame or SEC_NONE has
// no security header here; CCM/GCM and TKIP leave an 8-byte IV/ExtIV.
inline unsigned rxCryptLength(const uint8_t *frame,uint32_t status) {
    if(!(frame[1]&0x40))return 0;
    switch(status&0x700) {
    case 0x200:case 0x500:case 0x300:return 8;
    default:return 0;
    }
}
// Where associated-path RX frames end, published as registry counters.
// The Data* reasons are SupplicantData::Drop values (Data + that value).
enum RxDrop:unsigned {RxDropLayout,RxDropKeyFence,RxDropForeign,RxDropDuplicate,RxDropReorder,RxDropNotReady,
    RxDropEapolQueue,RxDropNoInterface,RxDropAllocation,RxDropData,RxDropCount=RxDropData+11};
struct RxCounters {
    uint32_t drops[RxDropCount]={},published[RxDropCount]={};uint32_t delivered=0,eapol=0,publishedDelivered=0,publishedEapol=0;
    static const char *name(unsigned i) {
        static const char *const names[RxDropCount]={"RxDropLayout","RxDropKeyFence","RxDropForeign","RxDropDuplicate",
            "RxDropReorder","RxDropNotReady","RxDropEapolQueue","RxDropNoInterface","RxDropAllocation",
            "RxDropDataNone","RxDropDataHeader","RxDropDataPort","RxDropDataAddress","RxDropDataProtection",
            "RxDropDataLength","RxDropDataSnap","RxDropDataCapacity","RxDropDataCrypto","RxDropDataAmsdu","RxDropDataOther"};
        return i<RxDropCount?names[i]:"RxDropUnknown";
    }
    void reset(){*this=RxCounters();}
};
inline RxLayout rxMpdu(Bytes packet,uint8_t *out,size_t capacity,RxMpdu &m) {
    m=RxMpdu();
    if(!packet.data || packet.size<64)return RxLayout::Short;
    const auto *d=packet.data;
    const unsigned length=u16(d);
    if(length>packet.size-64 || length<24)return RxLayout::Lied;
    m.macFlags1=d[2];m.macFlags2=d[3];m.amsduInfo=d[4];m.status=u32(d+12);m.reorder=u32(d+16);
    m.rate=u32(d+36);m.energyA=d[40];m.energyB=d[41];m.channel=d[42];
    // Linux passes CRC/overrun failures only to monitor mode.
    if((m.status&3)!=3)return RxLayout::BadStatus;
    const auto *frame=d+64;
    m.header=macHeaderLength(frame);
    if(!m.header)return RxLayout::Control;
    m.crypt=rxCryptLength(frame,m.status);
    m.pad=(m.macFlags2&0x20)?2:0;
    const unsigned tail=((m.macFlags1&0xf0)>>4)*2; // MIC_CRC_LEN << 1 (rx.c:1551-1567)
    const unsigned prefix=m.header+m.crypt;
    if(prefix>length || m.pad+tail>length-prefix)return RxLayout::Truncated;
    m.length=length-m.pad-tail;
    if(m.length>capacity)return RxLayout::Truncated;
    for(unsigned i=0;i<prefix;++i)out[i]=frame[i];
    for(unsigned i=prefix;i<m.length;++i)out[i]=frame[i+m.pad];
    return RxLayout::Ok;
}
}
