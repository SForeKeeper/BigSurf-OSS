// SPDX-License-Identifier: BSD-3-Clause
#include "MldTxQueue.hpp"
#include "TxCommand.hpp"
#include <libkern/libkern.h>
using namespace bigsurf;
Error MldTxQueue::create(MldTransport *device,uint32_t stations,uint8_t trafficId) {
    if(!device || installed || !stations || trafficId>16)return Error::Invalid;
    transport=device;stationMask=stations;tid=trafficId;
    descriptors.mapper=firstBlocks.mapper=packets.mapper=byteCounts.mapper=device->deviceMapper();
    // Reuse persistent queue rings and per-page payload pools across reconnect
    // and standby cycles so association never needs a 1 MiB contiguous slab or
    // fresh 64 KiB TFD ring under fragmented memory.
    if(descriptors.data() && firstBlocks.allocated() && packets.allocated() && byteCounts.data()) {
        descriptors.zero();firstBlocks.zero();packets.zero();byteCounts.zero();
    } else if((!descriptors.data() && !descriptors.allocate(65536)) ||
              (!firstBlocks.allocated() && !firstBlocks.allocate(4)) ||
              (!packets.allocated() && !packets.allocate(256)) ||
              (!byteCounts.data() && !byteCounts.allocate(4096))) {
        releaseMemory(true);return Error::NoMemory;
    } else {
        descriptors.zero();firstBlocks.zero();packets.zero();byteCounts.zero();
    }
    wire::QueueConfiguration command={};command.stationMask=stations;command.tid=trafficId;
    command.sizeCode=5;command.byteCounts=byteCounts.bus;command.tfds=descriptors.bus;
    uint8_t response[8]={};size_t size=sizeof(response);
    const Error result=device->send(QueueConfiguration,{reinterpret_cast<const uint8_t *>(&command),sizeof(command)},response,size);
    if(result!=Error::None)return result;
    if(size!=8 || !u16(response) || u16(response)>=512)return Error::Firmware;
    queue=u16(response);ledger.initialize(u16(response+4));installed=true;return Error::None;
}
Error MldTxQueue::transmit(Bytes frame,bool disableEncryption,unsigned headerLength,bool highPriority) {
    if(!installed || !frame.data)return Error::Invalid;
    // TxCommand.hpp: the Linux gen2 TX_CMD/TFD layout. A 26-byte QoS header
    // gets the 2-byte pad and TX_CMD_OFFLD_PAD (mld/tx.c:301-304); TB1 ends
    // at the padded header and the body is TB2 (tx-gen2.c:410-452).
    TxLayout layout;
    if(!txLayout(frame.size,headerLength,layout))
        return frame.size<24 || frame.size>4000 || headerLength<24 || headerLength>36 || headerLength>frame.size?
            Error::Invalid:Error::Unsupported;
    uint16_t sequence=0;if(!ledger.reserve(sequence)){++stats.ringFull;return Error::Busy;}
    const unsigned slot=sequence&255;
    auto *packet=packets.pageData(slot);
    auto *first=firstBlocks.pageData(slot>>6)+(slot&63)*64;
    auto *descriptor=static_cast<uint8_t *>(descriptors.data())+slot*256;
    bzero(first,64);
    txCommand(packet,4096,frame,headerLength,disableEncryption,static_cast<uint16_t>(((queue&31)<<8)|(sequence&255)),layout,highPriority);
    memcpy(first,packet,TxFirstTb);
    if(!encodeTxTfd(descriptor,firstBlocks.pageBus(slot>>6)+(slot&63)*64,packets.pageBus(slot),layout))return Error::Invalid;
    // tx-gen2.c:785-796 byte count: the TX_CMD length, without the pad.
    put16(static_cast<uint8_t *>(byteCounts.data())+slot*2,static_cast<uint16_t>(frame.size));
    if(!transport->kickTx(queue,ledger.write))return Error::NotReady;
    ++stats.submitted;if(ledger.pending>stats.maxPending)stats.maxPending=ledger.pending;
    return Error::None;
}
bool MldTxQueue::complete(Bytes response,unsigned &reclaimed,bool &acknowledged) {
    reclaimed=0;acknowledged=false;
    if(!installed || response.size!=48 || response.data[0]!=1 || u16(response.data+36)!=queue)return false;
    const uint16_t status=u16(response.data+40)&0xff;
    acknowledged=status==1 || status==2;
    if(!ledger.reclaim(static_cast<uint16_t>(u32(response.data+44)&0xffff),reclaimed))return false;
    stats.completed+=reclaimed;if(!acknowledged)stats.failed+=reclaimed;stats.lastStatus=u16(response.data+40);
    return true;
}
// mld/tx.c:1383-1418: an aggregated frame is reclaimed by the compressed BA
// notification, up to tfd_index exclusive, and counts as acknowledged (a
// failed frame is always reported singly, tx.c:1236-1239). Like
// iwl_trans_reclaim the index is compared within the 256-entry window
// (iwl_txq_get_cmd_index); an index at the read pointer reclaims nothing.
bool MldTxQueue::reclaimTo(unsigned queueNumber,uint16_t index,unsigned &reclaimed) {
    reclaimed=0;
    if(!installed || queueNumber!=queue)return false;
    const unsigned count=static_cast<uint16_t>(index-ledger.read)&255;
    if(!count)return true;
    if(!ledger.reclaim(static_cast<uint16_t>(ledger.read+count),reclaimed))return false;
    stats.completed+=reclaimed;stats.blockAckReclaimed+=reclaimed;return true;
}
Error MldTxQueue::remove() {
    if(!installed)return Error::None;
    if(ledger.pending)return Error::Busy;
    wire::QueueConfiguration command={};command.operation=1;command.stationMask=stationMask;
    put32(reinterpret_cast<uint8_t *>(&command)+8,tid);
    uint8_t response[8]={};size_t size=sizeof(response);
    const auto result=transport->send(QueueConfiguration,{reinterpret_cast<const uint8_t *>(&command),sizeof(command)},response,size);
    // Retain DMA mappings for reuse after the firmware removes the queue;
    // releaseMemory() frees them only on driver detach.
    if(result==Error::None){installed=false;releaseAfterStop(true);}return result;
}
void MldTxQueue::releaseAfterStop(bool stopped) {
    if(!stopped)return; // Device-visible mappings must remain pinned otherwise.
    installed=false;transport=nullptr;queue=0;ledger.initialize(0);
}
void MldTxQueue::releaseMemory(bool stopped) {
    if(!stopped)return; // Device-visible mappings must remain pinned otherwise.
    descriptors.release();firstBlocks.release();packets.release();byteCounts.release();
    installed=false;transport=nullptr;queue=0;ledger.initialize(0);
}
