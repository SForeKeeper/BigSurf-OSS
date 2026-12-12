// SPDX-License-Identifier: MIT
#pragma once
#include "DisplayCore.hpp"

namespace BigSurfDisplay {
enum class C10Port : uint8_t { A, B };
// Message transport/readout qualification only. It cannot authorize programming
// a PLL, changing lane placement, or enabling sink downspread. Inherited
// readout discovers these fields from the retained running hardware state.
struct C10MessageProfile {
    bool qualified=false;
    C10Port port=C10Port::A;
    bool laneReversal=false;
    uint32_t referenceClockKHz=0;
};
// Borrowed, already-acquired power/exclusion lease. No implementation may return
// Ok without owning the real resources. The caller retains the lease on every
// failure and until hardware is safely disabled; these helpers never release it.
// Implementations may compose AuxPower, but AUX/VDD alone is insufficient.
class C10MessageLease {
public:
    // Own this A/B port and BOTH physical lanes, main/PG1 power, DC/PSR
    // exclusion and serialization against PLL, reset and message-bus users.
    // This authorizes message transport only, not a new PLL/display state.
    // Checked once per PHY transaction (intel_cx0_phy_transaction_begin); the
    // owner's public operation has already made its live hardware check.
    virtual Status c10MessageReady(C10Port port) const = 0;
protected:
    ~C10MessageLease() = default;
};
// Used by FlipQueuePause only.
class DisplayCoreLease {
public:
    // Own display-core power and serialize global PMDemand, resets and firmware
    // configuration changes. Autonomous firmware work needs separate guards.
    // This permits negotiation of resources; it does not claim an already
    // qualified port, clock configuration or sufficient scanout bandwidth.
    virtual Status displayReady() const = 0;
protected:
    ~DisplayCoreLease() = default;
};
struct C10Registers {
    uint32_t buffer1, buffer2, buffer3, clock;
    uint32_t message[2], response[2], timer[2];
    uint32_t ddiBuffer, ddiClock, auxControl;
};
Status c10RegisterMap(C10Port, C10Registers &);
Status validateC10MessageProfile(const C10MessageProfile &);

// intel_cx0_phy.c:89-362 at Linux c03c1a14507d. begin() checks the profile and
// lease once and programs both timers; read/write/update/reset then access the
// message registers raw and require a successful begin(). Wire failures retry
// at most three times; all pending/ACK/reset waits are bounded. No failed byte
// becomes data zero.
class C10MessageBus {
public:
    C10MessageBus(Registers &r, Delay &d, C10MessageLease &l, C10MessageProfile p)
        : registers_(r), delay_(d), lease_(l), profile_(p) {}
    Status begin();
    Status read(uint8_t lane, uint16_t address, uint8_t &value);
    Status write(uint8_t lane, uint16_t address, uint8_t value, bool committed);
    Status update(uint8_t lane, uint16_t address, uint8_t clear, uint8_t set, bool committed);
    Status reset(uint8_t lane);
private:
    Registers &registers_; Delay &delay_; C10MessageLease &lease_; C10MessageProfile profile_;
    C10Registers map_{}; bool prepared_ = false;
    Status clearResponse(uint8_t lane);
    Status resetWire(uint8_t lane);
    Status acknowledge(uint8_t lane, uint8_t command, uint32_t &value);
    Status once(uint8_t lane, uint16_t address, uint8_t &value, bool write, bool committed);
};
struct C10PllState { uint32_t rateKHz; bool ssc; uint8_t tx, common, pll[20]; };
// Decode actual C10 DP PLL bytes; rateKHz/ssc inputs are ignored. No table
// selection or HDMI multiplier fallback. Output is transactional.
Status decodeC10DpPll(const C10PllState &,uint32_t &rateKHz,bool &ssc);
struct C10ActiveClock {
    C10PllState pll{};
    C10Port port=C10Port::A;
    uint8_t lanes=0;
    bool laneReversal=false;
};
struct C10PortState { uint32_t buffer1=0,buffer2=0,clock=0,ddi=0; };
// Read-only physical-port guards. Caller retains main/PG1/DC-off power and
// serializes port access; this snapshot does not acquire a message lease.
Status readActiveC10Port(Registers &,const C10MessageProfile &,C10PortState &);
// Observe an already-active A/B C10 port using a borrowed message/power lease.
// Programs message timers, W1C responses, bus resets and VDR msgbus-access bit;
// never writes PLL bytes, lane enables, port clocks or display control. Requires
// two identical captures, active matching clock requests/ACKs, lane placement
// and SSC agreement. Retain the lease on failure (a bus operation may be pending).
// Inherited SSC is observed, not enabled; sink permission to enable SSC belongs
// from the running PLL and is not inferred as permission to program it.
// No bandwidth, sink link-training, PPS or modesetting qualification is implied.
Status readActiveC10Clock(Registers &,Delay &,C10MessageLease &,const C10MessageProfile &,
                          C10ActiveClock &out);
struct PmDemandParams {
    uint32_t qclkBandwidth; // qualified QGV peak bandwidth, encoded source units
    uint32_t voltageIndex, qclkIndex; // new requests use zero; readback may differ
    uint32_t pipes, dbufs, phys, plls, cdclkMHz, ddiMHz, scalers;
};
// Reject overflowing fields, never silently truncate. Frequency inputs are
// already ceil(kHz/1000); bandwidth/voltage must come from the real core state.
// Encoding preserves all legal qclkIndex values for old-state readback;
// pre()/post() require zero in the new state, as firmware selects the index.
Status encodePmDemand(const PmDemandParams &, uint32_t &dword0, uint32_t &dword1);
Status decodePmDemand(uint32_t dword0, uint32_t dword1, PmDemandParams &);
class PmDemand {
public:
    // The caller's public operation has checked display-core ownership and
    // serializes PMDemand; this object adds only the hardware handshake.
    PmDemand(Registers &r, Delay &d, bool qualified)
        : registers_(r), delay_(d), qualified_(qualified) {}
    PmDemand(const PmDemand &)=delete;
    PmDemand &operator=(const PmDemand &)=delete;
    // A dirty transaction is staged, not committed: read returns NotReady until
    // a subsequent programming request completes under the same retained lease.
    Status read(PmDemandParams &);
    // oldState must be the actual committed state under this serialized lease.
    // Keep this object and the lease after partial failure; retry pre/post with
    // a fully known safe state. Do not reconstruct an object around staged words.
    // forceRequest establishes a fresh request/acknowledgment even if words
    // already match. Use it when adopting inherited parameters: equality alone
    // does not establish a policy negotiation in our ownership interval.
    Status pre(const PmDemandParams &oldState, const PmDemandParams &newState,
               bool forceRequest=false);
    Status post(const PmDemandParams &newState,bool forceRequest=false);
    // Display initialization: update only the DBUF count and initiate request.
    // Recovery also negotiates any words already staged under this object's
    // retained lease; after a failed full update prefer pre/post with known state.
    Status programDbufs(uint8_t count);
private:
    Registers &registers_; Delay &delay_; bool qualified_;
    bool dirty_ = false; // retained across staging, request-write and completion failures
    Status idle();
    Status program(const PmDemandParams &,bool forceRequest);
};
} // namespace BigSurfDisplay
