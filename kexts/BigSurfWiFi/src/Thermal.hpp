// SPDX-License-Identifier: BSD-3-Clause
#pragma once
#include "Protocol.hpp"
namespace bigsurf {
// Linux mld/thermal.c clears CT-kill after five seconds. This guard belongs to
// the controller, not the service lease, so disconnect/rebind cannot bypass it.
class ThermalHoldoff {
    uint64_t since_=0;
    bool held_=false;
public:
    static constexpr uint64_t DurationMs=5000;
    void enter(uint64_t milliseconds){since_=milliseconds;held_=true;}
    bool blocked(uint64_t milliseconds) {
        if(!held_)return false;
        if(milliseconds<since_ || milliseconds-since_<DurationMs)return true;
        held_=false;return false;
    }
};
struct CriticalTemperature {
    uint16_t celsius=0;uint8_t sensors=0,scheme=0;
    bool parse(Bytes packet,uint8_t version) {
        if(!packet.data || packet.size!=4 || (version!=1 && version!=2))return false;
        if((version==1 && (packet.data[2] || packet.data[3])) ||
           (version==2 && ((packet.data[2]&0xc0) || packet.data[3]>1)))return false;
        celsius=u16(packet.data);sensors=packet.data[2];scheme=packet.data[3];return true;
    }
};
struct TemperatureReport {
    uint32_t celsius=0,threshold=255;
    bool parse(Bytes packet,uint8_t version) {
        if(!packet.data || version!=2 || packet.size!=12 || (u32(packet.data)&0x80000000))return false;
        const auto trip=u32(packet.data+8);if(trip!=255 && trip>=8)return false;
        celsius=u32(packet.data);threshold=trip;return true;
    }
};
// Dedicated mailbox: CT-kill is never dropped behind a full ordinary RX queue.
// A malformed critical event still stops the radio; only validated fields may
// be used as telemetry. Repeated events share the bounded recovery budget.
class CriticalTemperatureMailbox {
    bool pending_=false,fault_=false;uint8_t data_[4]={};size_t size_=0;
public:
    bool observe(CommandId id,Bytes packet) {
        if(id.group!=CriticalTemperatureNotification.group || id.opcode!=CriticalTemperatureNotification.opcode)return false;
        fault_=true;
        if(!pending_) {
            size_=packet.data && packet.size==4?4:0;
            for(unsigned i=0;i<size_;++i)data_[i]=packet.data[i];
            pending_=true;
        }
        return true;
    }
    bool take(uint8_t out[4],size_t &size) {
        if(!pending_)return false;
        size=size_;for(unsigned i=0;i<size_;++i)out[i]=data_[i];pending_=false;return true;
    }
    // DMA shutdown discards old callback bytes, but must retain the fault until
    // the controller installs its holdoff, including a synchronous restart.
    void reset(){pending_=false;size_=0;}
    bool consumeFault(){const bool fault=fault_;fault_=false;return fault;}
};
}
