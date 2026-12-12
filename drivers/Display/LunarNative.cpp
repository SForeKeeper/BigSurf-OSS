// SPDX-License-Identifier: MIT
// Copyright (c) 2026 BigSurf contributors
// Reused Linux data/sequences: Copyright (c) 2006-2007, 2012, 2020, 2023
// Intel Corporation.
// See LICENSE.md for the preserved MIT permission notice and pinned sources.
#include "LunarNative.hpp"

namespace BigSurfDisplay {
namespace {
constexpr uint32_t Pending = 1U << 31, ResponseReady = 1U << 31;
constexpr uint32_t ResponseError = 1U << 15, TransactionReset = 1U << 15;
constexpr uint32_t Demand0 = 0x45230, Demand1 = 0x45234, DemandStatus = 0x46440;
constexpr uint32_t DemandMask0 = 0xffff7ff7U, DemandMask1 = 0x7ff7ff77U;
Status readRegister(Registers &r, uint32_t offset, uint32_t &value) {
    Status status = r.read32(offset, value);
    // An absent/inaccessible PCI function commonly returns all ones. None of
    // the registers used here has that as a valid readback.
    if (status == Status::Ok && value == UINT32_MAX) return Status::IO;
    return status;
}
Status updateRegister(Registers &r, uint32_t offset, uint32_t clear, uint32_t set) {
    uint32_t value;
    Status status = readRegister(r, offset, value);
    if (status != Status::Ok) return status;
    return r.write32(offset, (value & ~clear) | set);
}
Status poll(Registers &r, Delay &d, uint32_t offset, uint32_t mask,
            uint32_t expected, uint32_t timeoutUs, uint32_t *last = nullptr) {
    uint32_t value, slept = 0;
    const auto start = d.nowUs();
    auto previous = start;
    for (;;) {
        Status status = readRegister(r, offset, value);
        if (status != Status::Ok) return status;
        if (last) *last = value;
        if ((value & mask) == expected) return Status::Ok;
        status = pollDelay(d, start, previous, slept, timeoutUs, timeoutUs < 1000 ? 1 : 10);
        if (status != Status::Ok) return status;
    }
}
uint32_t maximum(uint32_t a, uint32_t b) { return a > b ? a : b; }
} // namespace

Status c10RegisterMap(C10Port port, C10Registers &out) {
    if (port != C10Port::A && port != C10Port::B) return Status::Invalid;
    const uint32_t p = port == C10Port::A ? 0 : 1;
    const uint32_t base = 0x16fa00U + p * 0x200U;
    C10Registers map{};
    map.buffer1 = base; map.buffer2 = base + 4; map.buffer3 = base + 8;
    map.clock = base + 0x60;
    for (unsigned lane = 0; lane < 2; ++lane) {
        map.message[lane] = base + 0x40 + lane * 4;
        map.response[lane] = base + 0x48 + lane * 4;
        map.timer[lane] = base + 0x58 + lane * 4;
    }
    map.ddiBuffer = 0x64000U + p * 0x100;
    map.ddiClock = map.ddiBuffer + 0x30; map.auxControl = base + 0x10;
    out = map; return Status::Ok;
}
Status validateC10MessageProfile(const C10MessageProfile &p) {
    if (!p.qualified) return Status::Unqualified;
    if (p.port != C10Port::A && p.port != C10Port::B) return Status::Invalid;
    if (p.referenceClockKHz != 38400) return Status::Unsupported;
    return Status::Ok;
}
Status C10MessageBus::begin() {
    prepared_ = false;
    Status status = validateC10MessageProfile(profile_);
    if (status != Status::Ok) return status;
    status = lease_.c10MessageReady(profile_.port);
    if (status != Status::Ok) return status;
    status = c10RegisterMap(profile_.port, map_);
    if (status != Status::Ok) return status;
    for (unsigned lane = 0; lane < 2; ++lane) {
        status = updateRegister(registers_, map_.timer[lane], 0x00ffffffU, 0xa000);
        if (status != Status::Ok) return status;
    }
    prepared_ = true; return Status::Ok;
}
Status C10MessageBus::clearResponse(uint8_t lane) {
    // intel_cx0_clear_response_ready_flag(): these two flags are W1C.
    return updateRegister(registers_, map_.response[lane], 0, ResponseReady | ResponseError);
}
Status C10MessageBus::resetWire(uint8_t lane) {
    Status status = registers_.write32(map_.message[lane], TransactionReset);
    if (status != Status::Ok) return status;
    status = poll(registers_, delay_, map_.message[lane], TransactionReset, 0, 1000);
    if (status != Status::Ok) return status;
    return clearResponse(lane);
}
Status C10MessageBus::reset(uint8_t lane) {
    if (lane > 1) return Status::Invalid;
    return prepared_ ? resetWire(lane) : Status::NotReady;
}
Status C10MessageBus::acknowledge(uint8_t lane, uint8_t command, uint32_t &value) {
    Status status = poll(registers_, delay_, map_.response[lane], ResponseReady,
                         ResponseReady, 1000, &value);
    if (status != Status::Ok) return status;
    if (value & ResponseError) return Status::IO;
    return ((value >> 27) & 15) == command ? Status::Ok : Status::Protocol;
}
Status C10MessageBus::once(uint8_t lane, uint16_t address, uint8_t &data,
                          bool writing, bool committed) {
    Status status = poll(registers_, delay_, map_.message[lane], Pending, 0, 1000);
    if (status != Status::Ok) return status;
    status = clearResponse(lane);
    if (status != Status::Ok) return status;
    uint32_t command = writing ? (committed ? 2 : 1) : 3;
    status = registers_.write32(map_.message[lane], Pending | (command << 27) |
                                (writing ? uint32_t(data) << 16 : 0) | address);
    if (status != Status::Ok) return status;
    uint32_t value = 0;
    if (writing) {
        status = poll(registers_, delay_, map_.message[lane], Pending, 0, 1000);
        if (status != Status::Ok) return status;
    }
    if (!writing || committed) {
        status = acknowledge(lane, writing ? 5 : 4, value);
        if (status != Status::Ok) return status;
    } else {
        status = readRegister(registers_, map_.response[lane], value);
        if (status != Status::Ok) return status;
        if (value & ResponseError) return Status::IO;
    }
    status = clearResponse(lane);
    if (status != Status::Ok) return status;
    // Display20 workaround: return message bus to a known state after EVERY
    // transaction, including uncommitted writes (intel_cx0_phy.c:335).
    status = resetWire(lane);
    if (status != Status::Ok) return status;
    if (!writing) data = uint8_t(value >> 16);
    return Status::Ok;
}
Status C10MessageBus::read(uint8_t lane, uint16_t address, uint8_t &value) {
    if (lane > 1 || address > 0xfff) return Status::Invalid;
    if (!prepared_) return Status::NotReady;
    Status status = Status::Ok;
    uint8_t data = 0;
    for (unsigned attempt = 0; attempt < 3; ++attempt) {
        status = once(lane, address, data, false, false);
        if (status == Status::Ok) { value = data; return status; }
        Status resetStatus = resetWire(lane);
        if (resetStatus != Status::Ok) return resetStatus;
    }
    return status;
}
Status C10MessageBus::write(uint8_t lane, uint16_t address, uint8_t value, bool committed) {
    if (lane > 1 || address > 0xfff) return Status::Invalid;
    if (!prepared_) return Status::NotReady;
    Status status = Status::Ok;
    for (unsigned attempt = 0; attempt < 3; ++attempt) {
        status = once(lane, address, value, true, committed);
        if (status == Status::Ok) return status;
        Status resetStatus = resetWire(lane);
        if (resetStatus != Status::Ok) return resetStatus;
    }
    return status;
}
Status C10MessageBus::update(uint8_t lane, uint16_t address, uint8_t clear,
                            uint8_t set, bool committed) {
    uint8_t value;
    Status status = read(lane, address, value);
    if (status != Status::Ok) return status;
    return write(lane, address, uint8_t((value & ~clear) | set), committed);
}

Status encodePmDemand(const PmDemandParams &p, uint32_t &out0, uint32_t &out1) {
    if (p.qclkBandwidth > 65535 || p.voltageIndex > 7 || p.qclkIndex > 15 ||
        p.pipes > 3 || p.dbufs > 3 || p.phys > 7 || p.plls > 7 ||
        p.cdclkMHz > 2047 || p.ddiMHz > 2047 || p.scalers > 7) return Status::Overflow;
    out0 = (p.qclkBandwidth << 16) | (p.voltageIndex << 12) |
           (p.qclkIndex << 8) | (p.pipes << 6) | (p.dbufs << 4) | p.phys;
    out1 = (p.cdclkMHz << 20) | (p.ddiMHz << 8) | (p.scalers << 4) | p.plls;
    return Status::Ok;
}
Status decodePmDemand(uint32_t d0, uint32_t d1, PmDemandParams &out) {
    PmDemandParams p{};
    p.qclkBandwidth = d0 >> 16; p.voltageIndex = (d0 >> 12) & 7;
    p.qclkIndex = (d0 >> 8) & 15; p.pipes = (d0 >> 6) & 3;
    p.dbufs = (d0 >> 4) & 3; p.phys = d0 & 7;
    p.cdclkMHz = (d1 >> 20) & 2047; p.ddiMHz = (d1 >> 8) & 2047;
    p.scalers = (d1 >> 4) & 7; p.plls = d1 & 7;
    out = p; return Status::Ok;
}
Status PmDemand::idle() {
    Status status = poll(registers_, delay_, Demand1, 1U << 31, 0, 10000);
    if (status != Status::Ok) return status;
    return poll(registers_, delay_, DemandStatus, 1U << 26, 0, 10000);
}
Status PmDemand::read(PmDemandParams &out) {
    if (!qualified_) return Status::Unqualified;
    if (dirty_) return Status::NotReady;
    Status status = idle();
    if (status != Status::Ok) return status;
    uint32_t d0, d1;
    status = readRegister(registers_, Demand0, d0);
    if (status != Status::Ok) return status;
    status = readRegister(registers_, Demand1, d1);
    if(status!=Status::Ok)return status;
    PmDemandParams captured{};
    status=decodePmDemand(d0,d1,captured);
    if(status==Status::Ok)out=captured;
    return status;
}
Status PmDemand::program(const PmDemandParams &p,bool forceRequest) {
    uint32_t encoded0, encoded1;
    Status status = encodePmDemand(p, encoded0, encoded1);
    if (status != Status::Ok) return status;
    if (!qualified_) return Status::Unqualified;
    status = idle();
    if (status != Status::Ok) return status;
    uint32_t d0, d1;
    status = readRegister(registers_, Demand0, d0);
    if (status != Status::Ok) return status;
    status = readRegister(registers_, Demand1, d1);
    if (status != Status::Ok) return status;
    uint32_t next0 = (d0 & ~DemandMask0) | encoded0;
    uint32_t next1 = (d1 & ~DemandMask1) | encoded1;
    if (next0 == d0 && next1 == d1 && !dirty_ && !forceRequest) return Status::Ok;
    // Once any parameter may be staged, equality no longer establishes that
    // Punit accepted it. Every error retains this obligation for a later retry.
    dirty_ = true;
    if (next0 != d0) {
        status = registers_.write32(Demand0, next0);
        if (status != Status::Ok) return status;
    }
    if (next1 != d1) {
        status = registers_.write32(Demand1, next1);
        if (status != Status::Ok) return status;
    }
    status = registers_.write32(Demand1, next1 | (1U << 31));
    if (status != Status::Ok) return status;
    // Wa_14024400148: Lunar Lake polls request clear, never relies on IRQ.
    status = idle();
    if (status == Status::Ok) dirty_ = false;
    return status;
}
Status PmDemand::pre(const PmDemandParams &oldState, const PmDemandParams &newState,bool forceRequest) {
    uint32_t ignored0, ignored1;
    Status status = encodePmDemand(oldState, ignored0, ignored1);
    if (status != Status::Ok) return status;
    status = encodePmDemand(newState, ignored0, ignored1);
    if (status != Status::Ok) return status;
    if (newState.qclkIndex) return Status::Unsupported;
    PmDemandParams p{};
#define DEMAND_MAX(field) p.field = maximum(oldState.field, newState.field)
    DEMAND_MAX(qclkBandwidth); DEMAND_MAX(voltageIndex); DEMAND_MAX(qclkIndex);
    DEMAND_MAX(pipes); DEMAND_MAX(dbufs); DEMAND_MAX(phys); DEMAND_MAX(plls);
    DEMAND_MAX(cdclkMHz); DEMAND_MAX(ddiMHz); DEMAND_MAX(scalers);
#undef DEMAND_MAX
    return program(p,forceRequest);
}
Status PmDemand::post(const PmDemandParams &p,bool forceRequest) {
    if (p.qclkIndex) return Status::Unsupported;
    return program(p,forceRequest);
}
Status PmDemand::programDbufs(uint8_t count) {
    if (count > 3) return Status::Overflow;
    if (!qualified_) return Status::Unqualified;
    Status status = idle();
    if (status != Status::Ok) return status;
    dirty_ = true;
    status = updateRegister(registers_, Demand0, 0x30, uint32_t(count) << 4);
    if (status != Status::Ok) return status;
    status = updateRegister(registers_, Demand1, 0, 1U << 31);
    if (status != Status::Ok) return status;
    status = idle();
    if (status == Status::Ok) dirty_ = false;
    return status;
}
} // namespace BigSurfDisplay
