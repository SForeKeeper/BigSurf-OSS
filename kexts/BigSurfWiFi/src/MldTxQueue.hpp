// SPDX-License-Identifier: BSD-3-Clause
#pragma once
#include "MldTransport.hpp"
#include "Wire.hpp"
class MldTxQueue {
    MldTransport *transport=nullptr;
    be201::DmaRegion descriptors,byteCounts;
    be201::DmaPagePool firstBlocks,packets;
    bigsurf::TxLedger ledger;
    uint32_t stationMask=0;uint8_t tid=0;unsigned queue=0;
    bool installed=false;
public:
    bigsurf::Error create(MldTransport *,uint32_t,uint8_t);
    // highPriority: IWL_TX_FLAGS_HIGH_PRI (management, EAPOL and data before
    // the station is authorized, mld/tx.c:563-571).
    bigsurf::Error transmit(bigsurf::Bytes frame,bool disableEncryption,unsigned headerLength,bool highPriority=true);
    // Lifetime counters for the registry (not reset by queue recreation).
    struct Stats {uint32_t submitted=0,completed=0,failed=0,ringFull=0,blockAckReclaimed=0,lastStatus=0,maxPending=0;};
    Stats stats;
    bool complete(bigsurf::Bytes,unsigned &reclaimed,bool &acknowledged);
    bool reclaimTo(unsigned queueNumber,uint16_t index,unsigned &reclaimed);
    bigsurf::Error remove();
    void releaseAfterStop(bool dmaStopped);
    void releaseMemory(bool dmaStopped);
    unsigned identifier() const {return queue;}
    uint32_t stations() const{return stationMask;}
    void stationsChanged(uint32_t mask){stationMask=mask;}
    unsigned pending() const {return ledger.pending;}
};
