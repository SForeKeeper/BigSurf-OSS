// Exercise the native display-standby transaction against real ring-stop
// code and a USB4 host register model. PCI save can sleep through a plug.
#include "NativeDevice.hpp"
#include "../NativeStandby.hpp"
#include <cstdio>

namespace {
using namespace bstb;
std::vector<uint8_t> plugFrame(unsigned port) {
    std::vector<uint8_t> frame(16);
    put(frame.data(), 0x80000000);
    put(frame.data() + 8, port);
    checksum(frame);
    return frame;
}

struct Native : Device {
    BootFabric snapshot {}, *fabric = &snapshot;
    PciPublication pciPublication[2] {};
    RootStandby rootStandby {};
    bool standbyConfig {}, scanning {}, scanPending {}, rootConfirmed = true, inventoryValid = true, reconcile {};
    bool haveSnapshot = true, rescanAfterStandby {}, rxAtDisable {};
    unsigned inventoryEpoch {};
    unsigned committedEpoch {}, committedOverflow {}, committedBadCrc {};
    uint64_t consumedEvent {};
    explicit Native(bool msix = false) : Device(msix) {
        snapshot.routerCount = 1;
        auto &sw = snapshot.routers[0];
        sw.usb4 = true;
        sw.maxPort = 6;
        sw.up = 1;
        for (unsigned p : {1U, 3U, 5U}) {
            sw.ports[p].type = TB_TYPE_PORT;
            sw.ports[p].usb4Cap = 0x18;
        }
    }
    bool pause(bool &rxLost) { return ctl.stopForStandby(*this, rxLost); }
    void write(unsigned reg, uint32_t value) {
        if (rxAtDisable && reg == REG_RX_OPTIONS_BASE && !value) {
            rxAtDisable = false;
            deliver(plugFrame(3), TB_CFG_PKG_EVENT);
        }
        Device::write(reg, value);
    }
};

struct RootConfig {
    uint32_t cs5 = ROUTER_CS_5_CV, lane[7] {}, clock {}, polls {}, writes {};
    tb_regs_switch_header header {};
    unsigned loseWrite {}, readyAfter = 1, uploads {}, rootReads {};
    bool requireReplay {}, loseDisarmReplies {};
    RootConfig() {
        header.enabled = true;
        header.max_port_number = 6;
        header.cmuv = ROUTER_CS_4_CMUV_V2;
        header.plug_events_delay = 254;
        lane[1] = PORT_CS_19_WOD;
        lane[3] = PORT_CS_19_PID | PORT_CS_19_WOU4;
        lane[5] = PORT_CS_19_PC | PORT_CS_19_WOC;
    }
    uint32_t milliseconds() const { return clock; }
    bool pause(unsigned ms) { clock += ms; return true; }
    ConfigRead operator()(uint64_t route, unsigned port, tb_cfg_space space, unsigned off,
                          unsigned count, uint32_t *word) {
        assert(!route);
        if (requireReplay) return ConfigRead::Failed;
        if (space == TB_CFG_SWITCH && !off) {
            assert(!port && count == 5);
            ++rootReads;
            std::memcpy(word, &header, sizeof(header));
            return ConfigRead::Ok;
        }
        assert(count == 1);
        if (space == TB_CFG_PORT) {
            assert((port == 3 || port == 5) && off == 0x18 + PORT_CS_19);
            *word = lane[port];
        } else {
            assert(!port && space == TB_CFG_SWITCH);
            if (off == ROUTER_CS_5) *word = cs5;
            else {
                assert(off == ROUTER_CS_6 && (cs5 & ROUTER_CS_5_SLP));
                *word = ++polls >= readyAfter ? ROUTER_CS_6_SLPR : 0;
            }
        }
        return ConfigRead::Ok;
    }
    bool write(uint64_t route, unsigned port, tb_cfg_space space, unsigned off, uint32_t value) {
        uint32_t old;
        (*this)(route, port, space, off, 1, &old);
        if (space == TB_CFG_SWITCH) cs5 = value;
        else lane[port] = value;
        ++writes;
        if (space == TB_CFG_SWITCH && off == ROUTER_CS_5 && !(value & ROUTER_CS_5_SLP) && loseDisarmReplies)
            return false;
        return writes != loseWrite;
    }
    bool program(uint64_t route, unsigned port, tb_cfg_space space, unsigned off, unsigned count, uint32_t *words) {
        assert(!route && !port && space == TB_CFG_SWITCH && off == ROUTER_CS_1 && count == 4);
        ++uploads;
        requireReplay = false;
        const unsigned version = header.thunderbolt_version;
        std::memcpy(reinterpret_cast<uint8_t *>(&header) + off * 4, words, count * 4);
        header.thunderbolt_version = version;
        return ++writes != loseWrite;
    }
};

struct Power {
    uint32_t vs22 = ForcePower | DmaDelay;
    uint16_t link[2] {};
    uint32_t iom[2] {0x80000000U | (3U << 6), 0}; // plain USB
    unsigned samples {}, saves {};
    uint16_t linkStatus(unsigned i) const { return link[i]; }
    uint32_t read(unsigned reg) const { assert(reg == VsCap22); return vs22; }
    void write(unsigned reg, uint32_t word) { assert(reg == VsCap22); vs22 = word; }
};

struct Interval {
    Native n;
    RootConfig cfg;
    Power power;
    bool plugDuringArm {}, plugWithoutIRQ {}, plugDuringSave {}, newerEdgeDuringSave {}, newerEdgeDuringSample {};
    bool leave() { return n.rootStandby.configure(cfg) && n.rootStandby.leave(cfg, *n.fabric); }
    ReleaseReport release() {
        return releaseNativeStandby(n, power, [&] { ++power.samples; return power.iom; },
            [&] {
                assert(n.standbyConfig && n.ctl.running);
                bool ready = n.rootStandby.enter(cfg, *n.fabric, cfg.header);
                if (plugDuringArm || plugWithoutIRQ) n.deliver(plugFrame(3), TB_CFG_PKG_EVENT);
                if (plugDuringArm) {
                    n.irq();
                    n.transmit(TB_CFG_PKG_ERROR);
                    n.irq();
                    assert(n.ctl.plugs.completions == 1);
                }
                return ready;
            },
            [&] { return !(newerEdgeDuringSave && power.saves) && !(newerEdgeDuringSample && power.samples == 2); },
            [&](auto prepare) {
                assert(n.standbyConfig && !n.ctl.running && !n.ctl.dmaLive);
                assert(power.vs22 & ForcePower);
                ++power.saves;
                if (plugDuringSave) power.iom[1] = 0x80000000U | (7U << 6);
                return prepare();
            });
    }
};

void usbRelease(bool attached) {
    Interval i;
    if (!attached) i.power.iom[0] = 0;
    i.cfg.readyAfter = 3;
    const auto r = i.release();
    assert(r.enteredD3 && r.forceCleared && !i.n.ctl.dmaLive && !i.n.rootConfirmed);
    assert(i.power.samples == 2 && i.power.saves == 1 && !(i.power.vs22 & ForcePower));
    assert(i.cfg.polls == 3 && i.cfg.clock == 2);
    assert(i.cfg.lane[1] == PORT_CS_19_WOD && i.cfg.lane[3] == (PORT_CS_19_PID | PORT_CS_19_WOC));
    assert(i.cfg.lane[5] == (PORT_CS_19_PC | PORT_CS_19_WOD | PORT_CS_19_WOU4));
    assert(i.leave() && !i.n.rootStandby.ports && !i.n.rootStandby.sleep);
    assert(i.cfg.lane[3] == PORT_CS_19_PID && i.cfg.lane[5] == PORT_CS_19_PC && i.cfg.cs5 == ROUTER_CS_5_CV);
}

// Topology protection runs before any root wake, DMA or PCI change.
void holds() {
    Interval i;
    auto check = [&](Kept why) {
        const auto r = i.release();
        assert(r.kept == why && !r.forceCleared && !i.cfg.writes && !i.power.saves && i.n.ctl.running);
    };
    i.n.fabric->tunnelCount = 1;
    i.n.fabric->tunnels[0].usb3 = i.n.fabric->tunnels[0].created = true;
    i.n.fabric->tunnels[0].epoch = 83;
    check(Kept::Tunnel);
    assert(i.n.fabric->tunnels[0].epoch == 83 && i.n.ctl.generation == 1);
    i.n.fabric->tunnels[0].retiring = true;
    i.n.inventoryValid = false;
    check(Kept::PortsUnread);
    i.n.inventoryValid = true;
    i.n.fabric->tunnelCount = 0;
    i.n.fabric->routerCount = 2; check(Kept::ThunderboltDevice);
    i.n.fabric->routerCount = 1;
    auto &out = i.n.fabric->routers[0].ports[6];
    out.type = TB_TYPE_DP_HDMI_OUT;
    out.cs0 = ADP_DP_CS_0_AE; check(Kept::Tunnel);
    out.cs0 = 0;
    out.cs2 = ADP_DP_CS_2_HPD; check(Kept::Tunnel);
    out.cs2 = 0;
    i.n.inventoryValid = false; check(Kept::PortsUnread);
    i.n.inventoryValid = true;
    i.n.pciPublication[1].pending = true; check(Kept::TopologyWork);
    i.n.pciPublication[1].pending = false;
    i.n.scanning = true; check(Kept::TopologyWork);
    i.n.scanning = false;
    i.power.link[1] = 0xffff; check(Kept::PortsUnread);
    i.power.link[1] = 0x2000; check(Kept::Tunnel);
    i.power.link[1] = 0;
    i.power.iom[1] = ~0U; check(Kept::PortsUnread);
}

// Router changes, a new display edge and a link appearing during PCI save
// all leave the root settings owed, even when there was no PCI D3 write.
void veto(bool atSave, bool newerEdge) {
    Interval i;
    i.plugDuringArm = !atSave;
    i.plugDuringSave = atSave && !newerEdge;
    i.newerEdgeDuringSave = newerEdge;
    const auto r = i.release();
    assert(!r.forceCleared && !r.enteredD3 && i.n.reconcile && !i.n.rootConfirmed && !i.n.ctl.running);
    assert(r.kept == (i.plugDuringSave ? Kept::ThunderboltDevice : Kept::TopologyWork));
    assert(i.power.saves == unsigned(atSave) && (i.power.vs22 & ForcePower));
    assert(i.leave() && i.cfg.cs5 == ROUTER_CS_5_CV);
}

// The sleep-ready bit never asserts, or a wake write reaches a port but
// its reply is lost. A failed disarm retains that port for the next retry.
void routerFault(bool sleepTimeout) {
    Interval i;
    if (sleepTimeout) i.cfg.readyAfter = 1000;
    else i.cfg.loseWrite = 2;
    const auto r = i.release();
    assert(r.kept == Kept::RouterSleep && i.n.reconcile && !i.power.saves && (i.power.vs22 & ForcePower));
    if (sleepTimeout) assert(i.cfg.clock == 500 && i.cfg.polls == 501);
    i.cfg.loseWrite = i.cfg.writes + (sleepTimeout ? 2 : 1);
    assert(!i.leave() && i.n.rootStandby.ports);
    assert(i.leave() && !i.n.rootStandby.ports && !i.n.rootStandby.sleep);
}

void ringRefusesStop() {
    Interval i;
    i.n.inheritedRxBusy = true;
    const auto r = i.release();
    assert(r.kept == Kept::PciD3 && !r.forceCleared && i.n.reconcile && i.n.ctl.dmaLive);
    assert(!i.power.saves && (i.power.vs22 & ForcePower));
}

// RX0 finishes a plug while the gate holds the secondary interrupt, or
// during RX disable itself. Both arrivals keep the NHI powered.
void plugAtRingStop(bool duringDisable) {
    Interval i;
    i.plugWithoutIRQ = !duringDisable;
    i.n.rxAtDisable = duringDisable;
    const auto r = i.release();
    assert(r.kept == Kept::TopologyWork && i.n.reconcile && i.n.ctl.attachmentChanges == 1);
    assert(!r.forceCleared && !i.power.saves && !i.n.ctl.dmaLive);
    assert(i.n.ctl.plugs.count == unsigned(!duringDisable));
}

// Wake can arrive during the final physical read, after the PCI shadow
// has been saved. A stale entry must leave both power writes unissued.
void wakeDuringFinalSample() {
    Interval i;
    i.newerEdgeDuringSample = true;
    StandbyState state;
    state.apply(1, [&] { return i.release(); }, [] { assert(false); return false; });
    assert(state.kept == 1 && !state.releases && !state.restores && !state.held);
    assert(i.power.saves == 1 && i.power.samples == 2 && (i.power.vs22 & ForcePower));
}

// After a D3 reset, route 0 can answer before its runtime configuration
// fields have returned. A lost write reply keeps the wake work owed.
void rootHeaderLostInD3() {
    Interval i;
    i.cfg.header.enabled = true;
    i.cfg.header.plug_events_delay = 255;
    i.cfg.header.cmuv = ROUTER_CS_4_CMUV_V2;
    assert(i.release().enteredD3);
    i.cfg.cs5 &= ~ROUTER_CS_5_SLP;
    i.cfg.header = {};
    i.cfg.header.thunderbolt_version = 0x40;
    i.cfg.loseWrite = i.cfg.writes + 1;
    assert(!i.leave() && i.n.rootStandby.ports);
    assert(i.cfg.header.enabled && i.cfg.header.plug_events_delay == 255 &&
           i.cfg.header.cmuv == ROUTER_CS_4_CMUV_V2 && i.cfg.header.thunderbolt_version == 0x40);
    assert(i.leave() && !i.n.rootStandby.ports);
}

// A missed MSI-X TX edge must not discard a valid RX0 root reply. The
// deadline harvests the DMA completion before attempting a ring restart.
void rootTxInterruptLost() {
    Native n(true);
    n.readRoot();
    const auto tx = n.transmit(TB_CFG_PKG_READ);
    std::vector<uint8_t> reply(36);
    put(reply.data(), 0x80000000);
    put(reply.data() + 8, word(tx.data() + 8));
    put(reply.data() + 16, 6U << 14);
    checksum(reply);
    n.deliver(reply, TB_CFG_PKG_READ);
    n.irq(2);
    assert(n.ctl.result == bstb::native::Result::Complete && !n.ctl.rootReady());
    n.ctl.interrupt(n, 3, true);
    assert(n.ctl.rootReady() && n.ctl.generation == 1);
}

// Feed the standby worker real config frames and DMA completions. A routed
// timeout still completes TX when the router withholds its response.
bool serviceRootConfig(Native &n, RootConfig &cfg) {
    auto &c = n.ctl;
    while (c.result == bstb::native::Result::Waiting) {
        const auto tx = n.transmit(c.operation);
        const auto a = c.address;
        const auto space = static_cast<tb_cfg_space>(a.space);
        uint32_t words[5] {};
        assert(a.length <= 5 && !c.requestRoute);
        bool answer;
        if (c.operation == TB_CFG_PKG_WRITE) {
            for (unsigned k = 0; k < a.length; ++k) words[k] = word(tx.data() + 12 + 4 * k);
            answer = a.length == 1 ? cfg.write(0, a.port, space, a.offset, words[0]) :
                                    cfg.program(0, a.port, space, a.offset, a.length, words);
        } else {
            answer = cfg(0, a.port, space, a.offset, a.length, words) == ConfigRead::Ok;
        }
        if (answer) {
            const unsigned payloadWords = c.operation == TB_CFG_PKG_READ ? a.length : 0;
            std::vector<uint8_t> reply(16 + 4 * payloadWords);
            put(reply.data(), 0x80000000);
            put(reply.data() + 8, word(tx.data() + 8));
            for (unsigned k = 0; k < payloadWords; ++k) put(reply.data() + 12 + 4 * k, words[k]);
            checksum(reply);
            n.deliver(reply, c.operation);
        }
        n.irq();
        if (!answer) c.deadline(n);
    }
    return true;
}

// A short second D3 retains the header values. The router requires the
// cached configuration upload before it will answer reads. It can also
// apply the SLP clear and lose all its replies while TX0 remains healthy.
void backToBackDisplayWake(bool loseDisarmReplies) {
    Interval i;
    auto &n = i.n;
    auto &cfg = i.cfg;
    StandbyState state;
    auto release = [&] { return i.release(); };
    auto beginWake = [&] {
        i.power.vs22 |= ForcePower;
        n.reconcile = true;
        assert(n.ctl.start(n));
        beginNativeRootInventory(n);
        return false;
    };
    auto endWake = [&] {
        auto wait = [&] { return serviceRootConfig(n, cfg); };
        auto pause = [&](unsigned ms, unsigned) { return cfg.pause(ms); };
        BootChannel<Native, decltype(wait), decltype(pause)> io {n, n.ctl.attachmentChanges, wait, pause};
        bool ready = resumeNativeRoot(n, io, [&] {
            assert(n.ctl.rootReady());
            n.rootConfirmed = true;
        });
        if (ready) n.reconcile = false;
        return state.resume([&] { return ready; });
    };

    state.apply(1, release, beginWake);
    state.apply(2, release, beginWake);
    assert(endWake() && state.releases == 1 && state.restores == 1 && !state.held);
    n.inventoryValid = true;

    state.apply(3, release, beginWake);
    cfg.requireReplay = true;
    cfg.loseDisarmReplies = loseDisarmReplies;
    state.apply(4, release, beginWake);
    const auto generation = n.ctl.generation;
    if (loseDisarmReplies) {
        assert(!endWake() && state.held && state.restores == 1 && n.reconcile);
        assert(n.rootConfirmed && n.ctl.timeouts == 4 && canRetryNativeRoot(n.ctl));
        cfg.loseDisarmReplies = false;
    }
    assert(endWake() && state.releases == 2 && state.restores == 2 && !state.held && !n.reconcile);
    assert(n.ctl.generation == generation && generation == 3 && cfg.uploads == 2 && cfg.rootReads == 2);
    assert(n.rootConfirmed && !n.rootStandby.ports && !n.rootStandby.sleep);
}

// On an unwind or a second root-channel start, preserve the cursor of the
// committed idle graph so adapter events received since it remain visible.
void recoveryKeepsObservedEdges() {
    Interval i;
    i.plugDuringArm = true;
    assert(i.release().kept == Kept::TopologyWork);
    auto &n = i.n;
    assert(n.ctl.start(n));
    beginNativeRootInventory(n);
    n.deliver(plugFrame(6), TB_CFG_PKG_EVENT);
    n.irq();
    assert(n.ctl.stop(n) && n.ctl.start(n));
    beginNativeRootInventory(n);
    assert(n.haveSnapshot && n.rescanAfterStandby && !n.rootConfirmed && !n.inventoryValid);
    assert(n.consumedEvent == 0 && n.committedEpoch == 0 && n.ctl.plugs.count == 2);
    assert(n.ctl.plugs.at(1).port == 3 && n.ctl.plugs.at(2).port == 6);
}
}

int main() {
    usbRelease(false);
    usbRelease(true);
    holds();
    veto(false, false);
    veto(true, false);
    veto(true, true);
    routerFault(false);
    routerFault(true);
    ringRefusesStop();
    plugAtRingStop(false);
    plugAtRingStop(true);
    wakeDuringFinalSample();
    rootHeaderLostInD3();
    rootTxInterruptLost();
    recoveryKeepsObservedEdges();
    backToBackDisplayWake(false);
    backToBackDisplayWake(true);
    std::puts("17 native standby cases passed");
}
