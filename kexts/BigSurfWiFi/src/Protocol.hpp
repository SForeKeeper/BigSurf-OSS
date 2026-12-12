// SPDX-License-Identifier: BSD-3-Clause
#pragma once
#include <stddef.h>
#include <stdint.h>

namespace bigsurf {
inline uint16_t u16(const uint8_t *p) {return static_cast<uint16_t>(p[0]|uint16_t(p[1])<<8);}
inline uint32_t u32(const uint8_t *p) {return uint32_t(p[0])|uint32_t(p[1])<<8|uint32_t(p[2])<<16|uint32_t(p[3])<<24;}
inline void put16(uint8_t *p,uint16_t v) {p[0]=v;p[1]=v>>8;}
inline void put32(uint8_t *p,uint32_t v) {for(unsigned i=0;i<4;++i)p[i]=v>>(8*i);}
inline void put64(uint8_t *p,uint64_t v) {for(unsigned i=0;i<8;++i)p[i]=v>>(8*i);}
struct Bytes {const uint8_t *data;size_t size;};
struct CommandId {uint8_t group,opcode;};
inline CommandId wireCommand(CommandId id) {if(!id.group && id.opcode!=2)id.group=1;return id;}
struct TxLedger {
    uint16_t read=0,write=0;unsigned pending=0;bool occupied[256]={};
    void initialize(uint16_t index) {read=write=index;pending=0;for(auto &slot:occupied)slot=false;}
    bool reserve(uint16_t &sequence) {
        if(pending>=255 || occupied[write&255])return false;
        sequence=write;occupied[write&255]=true;write=static_cast<uint16_t>(write+1);++pending;return true;
    }
    bool reclaim(uint16_t next,unsigned &count) {
        count=static_cast<uint16_t>(next-read);
        if(!count || count>pending)return false;
        for(unsigned i=0;i<count;++i)if(!occupied[(read+i)&255])return false;
        for(unsigned i=0;i<count;++i)occupied[(read+i)&255]=false;
        pending-=count;read=next;return true;
    }
};
constexpr CommandId Init={2,3},PhyConfiguration={0,0x6a},PhyContext={0,8},
    SessionProtection={3,5},SessionProtectionNotification={3,0xfb},MissedBeaconsNotification={3,0xf6},ScanCompleteNotification={0,0xf},
    MacConfiguration={3,8},LinkConfiguration={3,9},StationConfiguration={3,10},StationRemove={3,0xc},MacPowerTable={0,0xa9},DebugConfiguration={1,0xf6},
    ScanConfiguration={1,0xc},ScanRequest={1,0xd},ScanAbort={1,0xe},
    QueueConfiguration={5,0x17},SecurityKey={5,0x18},RateConfiguration={5,0xf},
    RxQueueSync={5,2},RxQueueSyncNotification={5,0xff},
    NvmGetInfo={0xc,2},MccUpdate={0,0xc8},MccChubNotification={0,0xc9},TemperatureThresholds={4,4},
    PlatformAntennaGain={4,7},TasConfiguration={0xc,3},CtdpConfiguration={4,3},ReduceTxPower={0,0x9f},GeographicSar={4,5},
    SarOffsetMapping={0xc,4},
    CriticalTemperatureNotification={4,0xfe},TemperatureNotification={4,0xff},
    ApTxPowerConstraints={4,0x0c};
enum class Error {None,Invalid,Unsupported,NoMemory,NotReady,Busy,Timeout,DeviceGone,Firmware,Cancelled,Thermal,NoCandidate};
// BZ RX descriptor v3 precedes the MPDU by 64 bytes. Keep AP disconnect
// candidates across key-fence data suppression; the controller later validates
// the selected AP/channel and complete management frame. Never classify a
// truncated/corrupt descriptor as a critical notification.
inline bool disconnectMpdu(CommandId id,Bytes packet) {
    return id.group==0 && id.opcode==0xc1 && packet.data && packet.size>=90 &&
        u16(packet.data)>=26 && u16(packet.data)<=packet.size-64 && (u32(packet.data+12)&3)==3 &&
        (packet.data[64]==0xa0 || packet.data[64]==0xc0);
}
// Exact versions for implemented payload layouts; never label an older struct
// with a newer firmware version. Other command payloads have separate contracts.
inline uint8_t runtimeCommandVersion(CommandId id) {
    id=wireCommand(id);
    switch((unsigned(id.group)<<8)|id.opcode) {
    case 0x203:return 1;
    case 0x16a:return 3;
    case 0x108:return 6;
    case 0x305:return 2;
    case 0x308:return 4;
    case 0x309:return 8;
    case 0x30a:return 3;
    case 0x1a9:return 3;
    // LDBG_CONFIG: c107 lists v9; Linux fw/dbg.c sends the same 8-byte
    // iwl_fw_dbg_config_cmd token to every version without a lookup.
    case 0x1f6:return 9;
    case 0x10c:return 5;
    case 0x10d:return 18;
    case 0x517:return 3;
    case 0x518:return 1;
    case 0x502:return 1;
    case 0x50f:return 6;
    case 0x516:return 2; // RX_BAID_ALLOCATION_CONFIG_CMD v2 (datapath.h:562-570)
    case 0xc02:return 1;
    case 0x1c8:return 1;
    case 0x404:return 1;
    case 0x403:return 1;
    case 0x19f:return 11;
    case 0x405:return 6;
    case 0x407:return 8;
    case 0xc03:return 5;
    case 0x40c:return 1; // AP_TX_POWER_CONSTRAINTS_CMD v1 (#673)
    default:return 99;
    }
}
// Linux mld/notif.c:iwl_mld_notif_is_valid rejects only payloads shorter than
// the advertised version's structure; newer firmware may append fields.
enum class SessionEvent {Malformed,Unrelated,Started,Ended,Rejected};
inline SessionEvent sessionEvent(Bytes packet,uint32_t link) {
    if(!packet.data || packet.size<16)return SessionEvent::Malformed;
    if(u32(packet.data)!=link || u32(packet.data+12)!=0)return SessionEvent::Unrelated;
    const auto status=u32(packet.data+4),start=u32(packet.data+8);
    if(status>1 || start>1)return SessionEvent::Malformed;
    if(!status)return SessionEvent::Rejected;
    return start?SessionEvent::Started:SessionEvent::Ended;
}

// SCAN_COMPLETE_UMAC v1 (iwl_umac_scan_complete): uid, last_schedule,
// last_iter, status, ebs_status, time_from_last_iter, reserved. Linux
// mld/scan.c:iwl_mld_handle_scan_complete_notif ends the scan for every
// status and reports anything but COMPLETED (1) as aborted; it never treats
// a valid completion as a firmware fault. Short payloads are dropped.
enum class ScanCompletion {Ignore,Completed,Aborted};
inline ScanCompletion scanCompletion(Bytes packet,uint32_t uid) {
    if(!packet.data || packet.size<16 || u32(packet.data)!=uid)return ScanCompletion::Ignore;
    return packet.data[6]==1?ScanCompletion::Completed:ScanCompletion::Aborted;
}

struct CommandVersions {
    const uint8_t *entries=nullptr;size_t count=0;
    uint8_t command(CommandId id,uint8_t fallback=99) const {
        const uint8_t group=id.group?id.group:1;
        for(size_t i=0;i<count;++i)if(entries[i*4]==id.opcode && entries[i*4+1]==group)
            return entries[i*4+2]==99?fallback:entries[i*4+2];
        return fallback;
    }
    bool supportsRuntimeCommand(CommandId id, uint8_t fallback) const {
        const auto version = command(id, fallback);
        const auto implemented = runtimeCommandVersion(id);
        return version != 99 && (implemented == 99 || version == implemented);
    }
    uint8_t notification(CommandId id,uint8_t fallback=99) const {
        for(size_t i=0;i<count;++i)if(entries[i*4]==id.opcode && entries[i*4+1]==id.group)
            return entries[i*4+3]==99?fallback:entries[i*4+3];
        return fallback;
    }
};

// One command remains owned until its exact response, or a transport reset.
// Timeout alone cannot release a slot that firmware can still DMA into.
struct CommandLedger {
    static constexpr unsigned Count=256;
    struct Slot {uint64_t generation=0;CommandId id={};bool pending=false,done=false;Error error=Error::None;};
    Slot slots[Count]={};uint8_t write=0;uint16_t producer=0;uint64_t generation=1;
    Error reserve(CommandId id,uint16_t &sequence) {
        auto &slot=slots[write];if(slot.pending)return Error::Busy;
        slot={generation,id,true,false,Error::None};sequence=write;
        write=static_cast<uint8_t>(write+1);producer=static_cast<uint16_t>(producer+1);return Error::None;
    }
    bool complete(uint16_t sequence,CommandId id,uint64_t observedGeneration,Error error) {
        if(sequence&0xff00)return false;
        auto &slot=slots[sequence&255];
        // Legacy commands go out as LONG_GROUP (1), as Linux DEF_ID does; the
        // firmware may echo group 0 in the reply. Linux matches replies by
        // sequence alone (iwl_pcie_hcmd_complete); keep the opcode check and
        // treat groups 0 and 1 as the same legacy group.
        const auto legacy=[](uint8_t g){return g<=1?uint8_t(1):g;};
        if(!slot.pending || slot.done || slot.generation!=observedGeneration ||
           legacy(slot.id.group)!=legacy(id.group) || slot.id.opcode!=id.opcode)return false;
        slot.error=error;slot.done=true;return true;
    }
    void release(uint16_t sequence) {auto &s=slots[sequence&255];if(s.done)s.pending=false;}
    void reset() {++generation;write=0;producer=0;for(auto &s:slots)s={};}
};

// SCAN_CHANNEL band's bit 30 is one for 2.4 GHz and zero for 5 GHz.
inline uint32_t scanChannelBandFlag(unsigned channel) {return channel<=14?(1U<<30):0;}

// The stack reports ENETRESET when a successful WPA parameter change requires
// the caller to reconfigure the interface. Treat only that signal as success.
inline bool configurationAccepted(int result,int resetResult) {return result==0 || result==resetResult;}

inline bool encodeCommand(uint8_t *destination,size_t capacity,CommandId id,uint8_t version,
                          uint16_t sequence,Bytes payload) {
    if(!destination || payload.size>65535 || capacity<8 || payload.size>capacity-8 ||
       (payload.size && !payload.data) || (sequence&0xff00))return false;
    destination[0]=id.opcode;destination[1]=id.group;put16(destination+2,sequence);
    put16(destination+4,static_cast<uint16_t>(payload.size));destination[6]=0;destination[7]=version;
    for(size_t i=0;i<payload.size;++i)destination[8+i]=payload.data[i];return true;
}
inline bool encodeRuntimeCommand(uint8_t *destination,size_t capacity,CommandId id,uint16_t sequence,Bytes payload) {
    return encodeCommand(destination,capacity,id,0,sequence,payload); // Linux WIDE_ID, independent of payload API version.
}
// BZ TFH TFD: 16-bit count, followed by 25 packed {u16 length,u64 IOVA} TBs.
inline bool encodeTfd(uint8_t *tfd,uint64_t first,uint16_t firstLength,uint64_t tail,uint16_t tailLength) {
    if(!tfd || !first || !firstLength || firstLength>20 || tailLength>4092)return false;
    for(unsigned i=0;i<256;++i)tfd[i]=0;
    put16(tfd,tailLength?2:1);put16(tfd+2,firstLength);put64(tfd+4,first);
    if(tailLength){put16(tfd+12,tailLength);put64(tfd+14,tail);}return true;
}
}
