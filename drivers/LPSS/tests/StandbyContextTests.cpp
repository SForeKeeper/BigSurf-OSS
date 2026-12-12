// Exercises the private window through the production LPSS and PCI transition.
// The double loses its MMIO context in D3 and can lose config access on wake.
#include "../StandbyContext.hpp"
#include "../I2C/Dependencies/BigSurfTransfer.hpp"
#include <array>
#include <cassert>
#include <cstdio>

struct Endpoint {
    std::array<uint32_t, 64> mmio {};
    uint16_t state {}, command {2};
    uint32_t bar {0x80000000};
    bool locked {};
    bool accessible {true}, loseAccessInD3 {};
    unsigned reads {}, writes {}, saves {}, restores {}, delays {};

    bool lockForArbitration() { assert(!locked); locked = true; return true; }
    void unlockForArbitration() { assert(locked); locked = false; }
    uint8_t configRead8(unsigned a) { return a == 0x34 ? 0x80 : 1; }
    uint16_t configRead16(unsigned a) {
        if (!accessible) return 0xffff;
        if (a == 0x06) return 0x10;
        return a == 0x04 ? command : state;
    }
    uint32_t configRead32(unsigned a) { return !accessible ? 0xffffffff : a == 0 ? 0xa8508086 : bar; }
    void configWrite16(unsigned a, uint16_t value) {
        assert(a == 0x84 && accessible);
        state = value & 3;
        if (state == 3) {
            mmio.fill(0);
            if (loseAccessInD3) accessible = false;
        }
    }
    void configWrite8(unsigned, uint8_t) { assert(false); }
    void setMemoryEnable(bool on) { assert(on && !state); }
    int saveDeviceState(unsigned) { ++saves; return 0; }
    int restoreDeviceState(unsigned) { ++restores; return 0; }
};

enum class Fault { None, EntryReadback, WakeConfig, WakeDecode, WakeBar };

void roundTrip(bool uart, Fault fault) {
    Endpoint ep;
    BigSurfLPSS::StandbyContext standby;
    for (unsigned i = 0; i < ep.mmio.size(); ++i) ep.mmio[i] = 0x1000 + i;
    const auto original = ep.mmio;
    auto read = [&](unsigned offset) {
        assert(ep.accessible && !ep.state && offset == 0x200 + 4 * ep.reads);
        return ep.mmio[ep.reads++];
    };
    auto write = [&](uint32_t value, unsigned offset) {
        assert(ep.accessible && !ep.state && offset >= 0x200 && offset < 0x300);
        if (ep.locked && !ep.restores) assert(!uart && offset == 0x204 && value == 0);
        else if (ep.writes == unsigned(!uart)) assert(offset == 0x204 && value == 7);
        else assert(offset == 0x200 + 4 * (ep.writes - unsigned(!uart) - 1));
        ++ep.writes;
        ep.mmio[(offset - 0x200) / 4] = value;
    };
    auto delay = [&](unsigned ms) { assert(ms == 10); ++ep.delays; };
    ep.loseAccessInD3 = fault == Fault::EntryReadback;
    assert(standby.enter(ep, ep.bar, uart, read, write, delay, [&]() { assert(ep.locked); return true; }) == !ep.loseAccessInD3);
    assert(ep.reads == 64 && ep.writes == unsigned(!uart) && ep.state == 3);
    if (fault != Fault::None) {
        if (fault == Fault::WakeDecode) ep.command = 0;
        else if (fault == Fault::WakeBar) ep.bar = 0x81000000;
        else ep.accessible = false;
        assert(!standby.leave(ep, 0x80000000, write, delay) && standby.saved);
        assert(ep.writes == unsigned(!uart));
        ep.accessible = true; ep.command = 2; ep.bar = 0x80000000;
    }
    assert(standby.leave(ep, ep.bar, write, delay) && !standby.saved);
    assert(standby.leave(ep, ep.bar, write, delay));
    assert(ep.state == 0 && ep.mmio == original && ep.writes == 65 + unsigned(!uart));
    assert(ep.saves == 1 && ep.restores == 1 + unsigned(fault == Fault::WakeDecode || fault == Fault::WakeBar) && ep.delays == 2);
}

// SCL can remain held with an empty TX FIFO after the caller times out.
void disableAdapter(bool held, bool stuck) {
    uint32_t enable = 0;
    unsigned aborts = 0, polls = 0, clears = 0, masks = 0, delayUs = 0;
    auto read = [&](unsigned reg) -> uint32_t {
        if (reg == DW_IC_STATUS) return held ? DW_IC_STATUS_MASTER_HOLD_TX_FIFO_EMPTY : 0;
        if (reg == DW_IC_ENABLE) return enable;
        if (reg == DW_IC_ENABLE_STATUS) { ++polls; return stuck; }
        if (reg == DW_IC_CLR_INTR) { assert(masks == 1); ++clears; }
        return 0;
    };
    auto write = [&](uint32_t value, unsigned reg) {
        if (reg == DW_IC_INTR_MASK) { assert(value == 0); ++masks; return; }
        assert(reg == DW_IC_ENABLE);
        if (value & DW_IC_ENABLE_ABORT) { assert(enable == 1); ++aborts; }
        enable = value;
    };
    auto delay = [&](unsigned us) { delayUs += us; if (!stuck) enable &= ~DW_IC_ENABLE_ABORT; };
    assert(BigSurfI2C::disableForPower(read, write, delay) == !stuck);
    assert(aborts == unsigned(held) && polls == (stuck ? 101U : 1U) && clears == 1);
    assert(delayUs == (held ? 25U + (stuck ? 100U : 10U) : 0U) + (stuck ? 2525U : 0U));
}

int main() {
    for (bool uart : {false, true})
        for (auto fault : {Fault::None, Fault::EntryReadback, Fault::WakeConfig, Fault::WakeDecode, Fault::WakeBar}) roundTrip(uart, fault);
    // D0 alone cannot authorize child quiesce or a private register access:
    // the BAR can be disabled, relocated or entirely inaccessible.
    for (unsigned fault = 0; fault < 4; ++fault) {
        Endpoint ep;
        BigSurfLPSS::StandbyContext standby;
        if (fault == 0) ep.accessible = false;
        if (fault == 1) ep.command = 0;
        if (fault == 2) ep.bar = 0x81000000;
        if (fault == 3) ep.state = 3;
        auto read = [](unsigned) -> uint32_t { assert(false); return 0; };
        auto write = [](uint32_t, unsigned) { assert(false); };
        auto delay = [](unsigned) {};
        assert(!standby.enter(ep, 0x80000000, true, read, write, delay, []() { assert(false); return false; }));
        assert(ep.saves == 0 && !standby.saved && !standby.leave(ep, 0x80000000, write, delay));
        ep.command = 2; ep.bar = 0x80000000; ep.state = 0; ep.accessible = true;
        assert(standby.leave(ep, ep.bar, write, delay));
    }
    // Native-off owners have no mapping. Leave an existing D3 alone or
    // restore only PCI for an unclocked child whose parent was still in D0.
    for (uint16_t state : {0, 3}) {
        Endpoint ep;
        ep.state = state;
        BigSurfLPSS::StandbyContext standby;
        auto write = [](uint32_t, unsigned) { assert(false); };
        auto delay = [](unsigned) {};
        assert(standby.enter(ep, 0, false, [](unsigned) { assert(false); return 0; },
            write, delay, []() { assert(false); return false; }));
        assert(ep.state == 3 && !standby.saved);
        assert(standby.leave(ep, 0, write, delay) && ep.state == state);
    }
    for (bool held : {false, true})
        for (bool stuck : {false, true}) disableAdapter(held, stuck);
    std::puts("16 LPSS context and 4 DesignWare disable cases passed");
}
