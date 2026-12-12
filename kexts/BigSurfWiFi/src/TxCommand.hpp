// SPDX-License-Identifier: BSD-3-Clause
// TX_CMD buffer and TFH TFD for one data/management MPDU, laid out exactly as
// Linux builds them for BZ: mld/tx.c:539-592 iwl_mld_fill_tx_cmd and
// :213-306 iwl_mld_get_offload_assist, pcie/gen1_2/tx-gen2.c:384-460
// iwl_txq_gen2_build_tx. Pure and host-testable.
//
// Buffer: iwl_cmd_header (4) + iwl_tx_cmd (28, TX_CMD_API_S_VER_10/11) + MAC
// header + 2-byte pad when the header is not a multiple of 4 + payload.
// TFD: TB0 = first IWL_FIRST_TB_SIZE (20) bytes; TB1 = rest of the TX command
// and the MAC header, length aligned to 4 (so it carries the pad); TB2 = the
// payload, its own TB. The device takes the MAC header (and the pad that
// TX_CMD_OFFLD_PAD announces) from TB1 and the frame body from TB2: one TB
// holding header, pad and body together put the pad on the air.
#pragma once
#include "Protocol.hpp"
namespace bigsurf {
constexpr unsigned TxCommandHeader=32,TxFirstTb=20;
struct TxLayout {unsigned pad=0,tb1=0,payloadOffset=0,payloadLength=0;};
inline bool txLayout(size_t frameSize,unsigned headerLength,TxLayout &l) {
    l=TxLayout();
    if(frameSize<24 || frameSize>4000 || headerLength<24 || headerLength>36 || headerLength>frameSize)return false;
    if(headerLength%4 && headerLength%4!=2)return false;
    l.pad=headerLength%4?2:0;
    // tx-gen2.c:418-424: len = tx_cmd_len + cmd header + hdr_len - FIRST_TB; ALIGN(len, 4).
    l.tb1=(TxCommandHeader+headerLength-TxFirstTb+3)&~3U;
    l.payloadOffset=TxCommandHeader+headerLength+l.pad;
    l.payloadLength=static_cast<unsigned>(frameSize-headerLength);
    return true;
}
// mld/tx.c:539-592: ENCRYPT_DIS without a key; HIGH_PRI only for "important
// frames" (:563-571: not data, or data before the station is authorized),
// never for authorized data, which firmware may then aggregate and rate
// normally; offload_assist MH_SIZE in words and TX_CMD_OFFLD_PAD; len is the
// frame without the pad. Firmware TLC picks the rate (rate_n_flags 0).
inline void txCommand(uint8_t *packet,size_t capacity,Bytes frame,unsigned headerLength,bool disableEncryption,
                      uint16_t sequence,const TxLayout &l,bool highPriority=true) {
    for(size_t i=0;i<capacity;++i)packet[i]=0;
    packet[0]=0x1c;put16(packet+2,sequence);
    put16(packet+4,static_cast<uint16_t>(frame.size));
    put16(packet+6,static_cast<uint16_t>((disableEncryption?2:0)|(highPriority?4:0)));
    put32(packet+8,((headerLength/2)<<8)|(l.pad?1U<<13:0U));
    for(unsigned i=0;i<headerLength;++i)packet[TxCommandHeader+i]=frame.data[i];
    for(unsigned i=0;i<l.payloadLength;++i)packet[l.payloadOffset+i]=frame.data[headerLength+i];
}
// Linux pcie/gen1_2/tx.c:703-720 iwl_txq_stuck_timer with BZ wd_timeout
// IWL_LONG_WD_TIMEOUT (10 s): frames pending and no reclaim progress for the
// whole timeout is a stuck queue. observe() returns true once per expiry.
struct TxProgressWatchdog {
    static constexpr uint64_t TimeoutMs=10000;
    // Like the Linux timer, which is armed when the queue becomes non-empty
    // (tx.c:1600-1601) and pushed out by each reclaim (:1040-1057).
    uint32_t completed=0;uint64_t sinceMs=0;bool pending=false;
    bool observe(uint32_t completedNow,unsigned pendingNow,uint64_t nowMs) {
        if(!pendingNow){pending=false;completed=completedNow;return false;}
        if(!pending || completedNow!=completed){pending=true;completed=completedNow;sinceMs=nowMs;return false;}
        if(nowMs-sinceMs<TimeoutMs)return false;
        sinceMs=nowMs;return true;
    }
};
// One packet from the network stack (BigSurfWiFi::outputAction). mac80211
// never fails a transmit with an error: it queues while the port is briefly
// unusable (key change; mld stops/wakes queues) and otherwise drops and
// counts. The send queue holds net80211's 2048 packets.
enum class OutputDecision {Queue,Hold,DropNoLink,DropFull};
inline OutputDecision decideOutput(unsigned queued,bool authorized,bool linked) {
    if(queued>=2048)return OutputDecision::DropFull;
    if(authorized)return OutputDecision::Queue;
    return linked?OutputDecision::Hold:OutputDecision::DropNoLink;
}
// BZ TFH TFD: 16-bit count, then packed {u16 length, u64 IOVA} TBs.
inline bool encodeTxTfd(uint8_t *tfd,uint64_t first,uint64_t packet,const TxLayout &l) {
    if(!tfd || !first || !packet || !l.tb1 || l.payloadOffset+l.payloadLength>4096)return false;
    for(unsigned i=0;i<256;++i)tfd[i]=0;
    const unsigned count=l.payloadLength?3:2;
    put16(tfd,static_cast<uint16_t>(count));
    put16(tfd+2,TxFirstTb);put64(tfd+4,first);
    put16(tfd+12,static_cast<uint16_t>(l.tb1));put64(tfd+14,packet+TxFirstTb);
    if(l.payloadLength){put16(tfd+22,static_cast<uint16_t>(l.payloadLength));put64(tfd+24,packet+l.payloadOffset);}
    return true;
}
}
