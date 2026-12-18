// SPDX-License-Identifier: BSD-3-Clause
// Run production SCD queue commands with deterministic bus addresses supplied
// by the host allocator so all DMA address bytes participate in the comparison.
#include "TxCommand.hpp"
using OSData=HostTransport::OSData;
using MldTransport=HostTransport;
struct V1DmaRegion {
    void *mapper=nullptr,*memory=nullptr;
    uint64_t bus;
    std::vector<uint8_t> storage;
    void *data() {return storage.data();}
    bool allocate(size_t bytes) {storage.resize(bytes);memory=storage.data();return true;}
    void release() {memory=nullptr;}
};
struct MldTxQueue {
    HostTransport *transport=nullptr;
    uint32_t stationMask=0;uint8_t tid=0;unsigned queue=0,inFlight=0;
    bool installed=false;TxLedger ledger;
    V1DmaRegion descriptors,firstBlocks,packets,byteCounts;
    MldTxQueue(Trace *,const char *name,const char *):
        descriptors{nullptr,nullptr,name[0]=='m'?0x10000ULL:0x20000ULL},
        firstBlocks{nullptr,nullptr,descriptors.bus+0x100000},packets{nullptr,nullptr,descriptors.bus+0x400000},byteCounts{nullptr,nullptr,descriptors.bus+0x200000} {}
    Error create(MldTransport *,uint32_t,uint8_t);
    Error remove();
    void releaseAfterStop(bool);
    uint32_t stations() const{return stationMask;}
    void stationsChanged(uint32_t mask){stationMask=mask;}
    unsigned pending() const {return inFlight;}
    struct {unsigned submitted=0,ringFull=0,maxPending=0;} stats;
    Error transmit(Bytes,bool,unsigned,bool=true);
};
#include "V1QueueProduction.inc"
using HostQueue=MldTxQueue;
