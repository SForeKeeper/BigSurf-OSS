// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once
#include <stdint.h>
#include <stddef.h>
#include "TransportLayout.hpp"
namespace bigsurfbt {
constexpr uint32_t ABIVersion=1;
constexpr size_t MaxPacket=4084;
// Linux btintel_pcie_send_sync waits for each URBD0 completion before the next
// TFD, so the firmware is only known to handle one outstanding transfer.
// Raise this only after multi-descriptor operation is qualified on hardware.
constexpr uint16_t MaxInFlight=1;
static_assert(MaxInFlight>=1 && MaxInFlight<be201bt::TxCount,"one ring entry stays reserved");
enum class State : uint32_t { Stopped, Starting, Online, Suspending, Suspended, Recovering, Failed, Stopping };
enum class PacketType : uint32_t { Command=1, ACL=2, SCO=3, Event=4, ISO=5 };
inline bool packetLength(PacketType type,const uint8_t *p,size_t size,bool inbound) {
    if (!p || size>MaxPacket) return false;
    switch (type) {
        case PacketType::Command: return !inbound && size>=3 && size==size_t(p[2])+3;
        case PacketType::ACL: return size>=4 && size==size_t(p[2]|(uint16_t(p[3])<<8))+4;
        case PacketType::SCO: return size>=3 && size==size_t(p[2])+3;
        case PacketType::Event: return inbound && size>=2 && size==size_t(p[1])+2;
        case PacketType::ISO: return size>=4 && size==size_t((p[2]|(uint16_t(p[3])<<8))&0x3fff)+4;
    }
    return false;
}
// Receive buffers may hold bytes beyond the packet; Linux (btintel_pcie.c
// recv_frame) only rejects short packets and trims to the header length.
// Returns the header-derived length, or 0 if the buffer is too short.
inline size_t inboundLength(PacketType type,const uint8_t *p,size_t size) {
    if (!p || size>MaxPacket) return 0;
    size_t length=0;
    switch (type) {
        case PacketType::ACL: if (size<4) return 0; length=size_t(p[2]|(uint16_t(p[3])<<8))+4; break;
        case PacketType::SCO: if (size<3) return 0; length=size_t(p[2])+3; break;
        case PacketType::Event: if (size<2) return 0; length=size_t(p[1])+2; break;
        case PacketType::ISO: if (size<4) return 0; length=size_t((p[2]|(uint16_t(p[3])<<8))&0x3fff)+4; break;
        default: return 0;
    }
    return length<=size ? length : 0;
}
struct Pending {
    bool active=false;
    uint64_t generation=0,token=0,deadline=0;
    PacketType type=PacketType::Command;
    uint64_t binding=0; // Consumer identity, independent of device/ring generation.
};
// One entry is deliberately unused, so a full transfer ring never aliases an
// empty ring. PCI completions only reclaim DMA slots; they are not HCI events.
struct Ledger {
    Pending slots[be201bt::TxCount] {};
    uint16_t next=0, count=0;
    uint8_t commandCredits=1;
    uint64_t lastToken=0;
    bool allocate(PacketType type,uint64_t generation,uint64_t token,uint64_t deadline,uint16_t &index,uint64_t binding=0) {
        if (next>=be201bt::TxCount || !token || token<=lastToken || count>=MaxInFlight || slots[next].active ||
            (type==PacketType::Command && !commandCredits)) return false;
        // Tokens strictly increase and clear() resets lastToken only together
        // with every slot, so an active slot can never hold this token.
        lastToken=token; index=next; slots[index]={true,generation,token,deadline,type,binding};
        next=uint16_t((next+1)%be201bt::TxCount); ++count;
        if (type==PacketType::Command) --commandCredits;
        return true;
    }
    // The device consumes TFDs in ring order, so each completion reclaims the
    // oldest outstanding slot. Linux never faults on the raw URBD0 word; the
    // caller records out-of-range tfd_index values as hardware evidence.
    bool complete(uint32_t raw,uint64_t generation,Pending &completed) {
        (void)raw;
        if (!count) return false;
        const uint16_t index=uint16_t((next+be201bt::TxCount-count)%be201bt::TxCount);
        if (!slots[index].active || slots[index].generation!=generation) return false;
        completed=slots[index]; slots[index]={}; --count; return true;
    }
    void observeEvent(const uint8_t *data,size_t size) {
        if (!packetLength(PacketType::Event,data,size,true)) return;
        if (data[0]==0x0e && size>=5) commandCredits=data[2];
        if (data[0]==0x0f && size==6) commandCredits=data[3];
    }
    uint16_t writable() const {
        if (count>=MaxInFlight || next>=be201bt::TxCount) return 0;
        const uint16_t maximum=uint16_t(MaxInFlight-count);
        uint16_t available=0;
        while (available<maximum && !slots[(next+available)%be201bt::TxCount].active) ++available;
        return available;
    }
    void clear() { for (auto &slot:slots) slot={}; next=0; count=0; commandCredits=1; lastToken=0; }
};
// DMA completion and available command credits do not prove that every HCI
// command has received Command Complete/Status (controllers can grant >1 credit).
struct CommandLedger {
    struct Entry { bool active=false;uint16_t opcode=0;uint64_t deadline=0,token=0; } entries[256] {};
    unsigned count=0;
    // Linux include/net/bluetooth/hci.h HCI_CMD_TIMEOUT and
    // btintel_pcie_request_reset: a DMA completion is not an HCI response.
    // The owner supplies a monotonic deadline independently of the TX ring.
    bool add(uint16_t opcode,uint64_t deadline=UINT64_MAX,uint64_t token=0) {
        if(token)for(const auto &entry:entries)if(entry.active && entry.token==token)return false;
        for(auto &entry:entries)if(!entry.active) { entry={true,opcode,deadline,token};++count;return true; }
        return false;
    }
    bool remove(uint16_t opcode) {
        Entry *oldest=nullptr;
        for(auto &entry:entries)if(entry.active && entry.opcode==opcode &&
            (!oldest || entry.deadline<oldest->deadline ||
             (entry.deadline==oldest->deadline && entry.token<oldest->token)))oldest=&entry;
        if(!oldest)return false;
        *oldest={};--count;return true;
    }
    bool cancel(uint64_t token) {
        if(!token)return false;
        for(auto &entry:entries)if(entry.active && entry.token==token) { entry={};--count;return true; }
        return false;
    }
    bool expired(uint64_t now) const {
        for(const auto &entry:entries)if(entry.active && now>=entry.deadline)return true;
        return false;
    }
    void observeEvent(const uint8_t *data,size_t size) {
        if(!packetLength(PacketType::Event,data,size,true))return;
        if(data[0]==0x0e && size>=5)remove(uint16_t(uint16_t(data[3])|(uint16_t(data[4])<<8)));
        if(data[0]==0x0f && size==6)remove(uint16_t(uint16_t(data[4])|(uint16_t(data[5])<<8)));
    }
    void clear() { for(auto &entry:entries)entry={};count=0; }
};
// A consumer does not own the firmware-visible ring. Detaching invalidates only
// callbacks; keep DMA slots, HCI deadlines and credits until real completions.
struct ConsumerBinding {
    uint64_t serial=0,active=0;
    bool attach(Ledger &ledger,const CommandLedger &commands) {
        if(active || serial==UINT64_MAX || ledger.count || commands.count)return false;
        active=++serial;
        // Only the drained consumer token namespace restarts, never the ring.
        ledger.lastToken=0;
        return true;
    }
    void detach() { active=0; }
    bool accepts(uint64_t binding) const { return active && binding==active; }
};
inline bool restartAfterD0(Ledger &ledger,const CommandLedger &commands,uint64_t &generation) {
    if(ledger.count || commands.count || generation==UINT64_MAX)return false;
    for(const auto &slot:ledger.slots)if(slot.active)return false;
    const uint8_t credits=ledger.commandCredits;
    ledger.clear();ledger.commandCredits=credits;++generation;return true;
}
struct Status {
    uint32_t abiVersion=ABIVersion;
    State state=State::Stopped;
    uint64_t generation=0;
    uint32_t writableSlots=0,commandCredits=0;
    uint32_t nativeAdapterBound=0,lastError=0;
};
struct SubmitHeader {
    uint32_t abiVersion;
    PacketType type;
    uint64_t generation,token;
    uint32_t length,reserved;
};
enum class RecordKind : uint32_t { Packet=1, TXComplete=2, StateChanged=3 };
struct RecordHeader {
    uint32_t abiVersion=ABIVersion;
    RecordKind kind=RecordKind::StateChanged;
    uint64_t generation=0,token=0;
    uint32_t type=0,length=0,status=0,reserved=0;
};
static_assert(sizeof(SubmitHeader)==32,"packet ABI header");
static_assert(sizeof(RecordHeader)==40,"record ABI header");
}
