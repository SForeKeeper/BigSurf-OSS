// SPDX-License-Identifier: BSD-3-Clause
// TX_CMD buffer and TFD against an independent model of Linux
// iwl_mld_fill_tx_cmd / iwl_mld_get_offload_assist (mld/tx.c:213-306,
// 539-592) and iwl_txq_gen2_build_tx (pcie/gen1_2/tx-gen2.c:384-460) for BZ:
// TB0 20 bytes, TB1 = ALIGN(28 + 4 + hdrlen - 20, 4), TB2 = body.
#include "TxCommand.hpp"
#include "SupplicantData.hpp"
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <vector>
using namespace bigsurf;
static unsigned checks;
static void check(bool ok,const char *label){++checks;if(!ok){std::fprintf(stderr,"FAIL %s\n",label);std::exit(1);}}
static Error accept(void *,const wire::SecurityKey &){return Error::None;}

int main() {
    const uint8_t own[6]={2,0x11,0x22,0x33,0x44,0x55},ap[6]={2,0xaa,0xbb,0xcc,0xdd,0xee};
    // A DHCP-like broadcast MSDU as the QoS TX path builds it (TID 0, seq 0x123).
    uint8_t ethernet[22]={0xff,0xff,0xff,0xff,0xff,0xff,2,0x11,0x22,0x33,0x44,0x55,8,0,0x45,0,0,0x1c,0,0,0x40,0};
    CcmpKeys::Bank ptk,gtk;CcmpKeys keys{ptk,gtk};SupplicantSecurity security;security.associate(ap,true);
    const uint8_t tk[16]={1};
    check(keys.install(0,false,tk,16,0,0,nullptr,accept)==Error::None && keys.install(1,true,tk,16,0,0,nullptr,accept)==Error::None &&
          security.port(1,keys)==Error::None && security.authorized(keys),"authorized RSN port");
    uint8_t frame[64]={};
    const auto size=SupplicantData::transmit({ethernet,sizeof(ethernet)},own,ap,0x123,security,keys,frame,sizeof(frame),0);
    const uint8_t mpdu[42]={0x88,0x41,0,0, 2,0xaa,0xbb,0xcc,0xdd,0xee, 2,0x11,0x22,0x33,0x44,0x55, 0xff,0xff,0xff,0xff,0xff,0xff,
        0x30,0x12, 0x00,0x00, 0xaa,0xaa,0x03,0,0,0,0x08,0x00, 0x45,0,0,0x1c,0,0,0x40,0};
    check(size==42 && !std::memcmp(frame,mpdu,42),
          "QoS Data MPDU: FC 88 41, AP/STA/DA, seq 0x123 frag 0, QoS control TID 0 normal ack no A-MSDU, SNAP");

    // QoS (26-byte header): pad 2, TB1 = ALIGN(38, 4) = 40, body at 60.
    TxLayout l;check(txLayout(42,26,l) && l.pad==2 && l.tb1==40 && l.payloadOffset==60 && l.payloadLength==16,"QoS layout");
    uint8_t packet[4096];txCommand(packet,sizeof(packet),{frame,size},26,false,0x0305,l);
    std::vector<uint8_t> expected(76,0);
    expected[0]=0x1c;expected[2]=5;expected[3]=3;      // TX_CMD, LEGACY group, queue 3 index 5
    expected[4]=42;                                    // tx_cmd->len = skb->len (no pad)
    expected[6]=4;                                     // HIGH_PRI, encryption by firmware
    put32(expected.data()+8,(13U<<8)|(1U<<13));        // MH_SIZE 13 words | TX_CMD_OFFLD_PAD
    std::memcpy(expected.data()+32,mpdu,26);           // MAC header in the command
    std::memcpy(expected.data()+60,mpdu+26,16);        // two pad bytes, then the body
    check(!std::memcmp(packet,expected.data(),expected.size()),"QoS TX_CMD buffer bytes");
    uint8_t tfd[256];check(encodeTxTfd(tfd,0x1000,0x20000,l),"QoS TFD");
    std::vector<uint8_t> t(256,0);put16(t.data(),3);
    put16(t.data()+2,20);put64(t.data()+4,0x1000);
    put16(t.data()+12,40);put64(t.data()+14,0x20000+20);
    put16(t.data()+22,16);put64(t.data()+24,0x20000+60);
    check(!std::memcmp(tfd,t.data(),256),"QoS TFD: TB0 20, TB1 40 ending at the padded header, TB2 body");
    // The bytes the device takes as the frame body start with the SNAP header.
    check(!std::memcmp(packet+60,mpdu+26,8),"TB2 starts with the LLC/SNAP header, never the pad");

    // Non-QoS (24-byte header): no pad, TB1 = 36, body at 56.
    uint8_t plain[64]={};
    const auto plainSize=SupplicantData::transmit({ethernet,sizeof(ethernet)},own,ap,0x124,security,keys,plain,sizeof(plain));
    check(plainSize==40 && plain[0]==8 && txLayout(plainSize,24,l) && !l.pad && l.tb1==36 && l.payloadOffset==56,"non-QoS layout");
    txCommand(packet,sizeof(packet),{plain,plainSize},24,true,0x0306,l);
    check(u16(packet+4)==40 && u16(packet+6)==6 && u32(packet+8)==(12U<<8) && !std::memcmp(packet+32,plain,24) &&
          !std::memcmp(packet+56,plain+24,16),"non-QoS TX_CMD: ENCRYPT_DIS|HIGH_PRI, MH 12 words, no pad");
    check(encodeTxTfd(tfd,0x1000,0x20000,l) && u16(tfd)==3 && u16(tfd+12)==36 && u16(tfd+22)==16 && u32(tfd+14)==0x20000+20 && u32(tfd+24)==0x20000+56,"non-QoS TFD");
    // A header-only frame has no body TB (tx-gen2.c:440-452 tb2_len > 0 only).
    check(txLayout(26,26,l) && !l.payloadLength && encodeTxTfd(tfd,1,2,l) && u16(tfd)==2,"header-only frame: two TBs");
    // HIGH_PRI only for important frames (mld/tx.c:563-571): authorized data clears it.
    txCommand(packet,sizeof(packet),{frame,size},26,false,0x0305,l,false);
    check(u16(packet+6)==0,"authorized QoS data: no HIGH_PRI, firmware encryption");
    txCommand(packet,sizeof(packet),{frame,size},26,true,0x0305,l,true);check(u16(packet+6)==6,"HIGH_PRI | ENCRYPT_DIS");
    // TX queue watchdog (iwl_txq_stuck_timer, BZ 10 s).
    TxProgressWatchdog w;
    check(!w.observe(0,0,0) && !w.observe(0,5,1000) && !w.observe(0,5,10999),"timeout starts when frames are first pending");
    check(w.observe(0,5,11000),"stuck at 10 s without reclaim progress");
    check(!w.observe(0,5,12000) && w.observe(0,5,21000),"one report per further 10 s");
    check(!w.observe(1,5,21500) && !w.observe(1,5,31499) && w.observe(1,5,31500),"reclaim progress restarts the timeout");
    check(!w.observe(1,0,50000) && !w.observe(1,3,55000),"an empty queue is never stuck and restarts the timeout");
    // Output decisions: never an error to the stack; hold while linked.
    check(decideOutput(0,true,true)==OutputDecision::Queue && decideOutput(2047,true,false)==OutputDecision::Queue,"authorized: queue");
    check(decideOutput(10,false,true)==OutputDecision::Hold,"linked but momentarily unauthorized (key change): hold");
    check(decideOutput(10,false,false)==OutputDecision::DropNoLink,"no association: drop and count");
    check(decideOutput(2048,true,true)==OutputDecision::DropFull && decideOutput(4000,false,true)==OutputDecision::DropFull,"send queue full: drop");
    // Bounds.
    check(!txLayout(23,24,l) && !txLayout(4001,24,l) && !txLayout(30,25,l) && !txLayout(30,31,l) && !txLayout(24,26,l),"layout bounds");
    std::printf("PASS TxCommandTests checks=%u\n",checks);
}
