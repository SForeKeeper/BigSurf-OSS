// Boot tunnel and resource inventory. The native CM worker supplies serialized TB_CFG
// transactions. Only a complete walk commits its exact per-port HopID reservations.
#pragma once
#include "wire/tunnel.h"
#include "NativeControl.hpp"
#include "NativeOsc.hpp"

namespace bstb { namespace native {
using namespace wire;

enum class ConfigRead { Ok, Unimplemented, Failed };

// One routed config read. The kernel waiter releases the NHI gate until RX
// and TX complete. A lost attachment cancels the software transaction. Only
// INVALID_CONFIG_SPACE on the addressed port header means an unused adapter
// (tb_cfg_get_error); an error from an intermediate router is indeterminate.
template<class Nhi, class Wait>
ConfigRead readBootConfig(Nhi &n, unsigned attachment, uint64_t route, unsigned p, tb_cfg_space space,
                          unsigned offset, unsigned count, uint32_t *words, Wait wait,
                          bool write = false, bool inventoryWrite = true, bool retry = true) {
    auto &c = n.ctl;
    if (attachment != c.attachmentChanges ||
        !c.begin(n, space, p, offset, count, write ? words : nullptr, route, write && inventoryWrite, retry) || !wait())
        return ConfigRead::Failed;
    if (attachment != c.attachmentChanges) return ConfigRead::Failed;
    if (c.result == Result::RouterError &&
        c.errorRoute == route && c.port == p && c.error == TB_CFG_ERROR_INVALID_CONFIG_SPACE)
        return ConfigRead::Unimplemented;
    if (c.result != Result::Complete || !c.requestTxDone) return ConfigRead::Failed;
    if (!write) __builtin_memcpy(words, c.payload, count * sizeof(*words));
    return ConfigRead::Ok;
}

// The request timer is the sole owner of a pending reply. A delayed IRQ
// can wake the worker for an attachment change before it completes the RX.
// Only the outstanding descriptor completion has a separate bounded wait.
template<class Live, class ReplyWait, class TxWait>
bool finishBootRequest(Control &c, Live live, ReplyWait replyWait, TxWait txWait) {
    while (live() && c.result == Result::Waiting) replyWait();
    while (live() && !c.requestTxDone && c.result != Result::Timeout)
        if (!txWait()) return false;
    return live();
}

// Undo an EEPROM selection or USB3 bandwidth handshake after an unrelated
// event. A departure on the route to a peer makes its old register image
// unsafe to write to the replacement. The host router has no parent lane.
template<class Action>
bool cleanupBootAccess(Control &c, unsigned &epoch, uint64_t route, Action action) {
    const unsigned original = epoch;
    if (epoch != c.attachmentChanges && route) {
        if (c.departures.overflow) return false;
        for (unsigned i = 0; i < c.departures.used; ++i) {
            const auto &e = c.departures.entries[i];
            if (static_cast<int32_t>(e.lastChange - epoch) <= 0) continue;
            uint64_t parent = 0;
            for (unsigned shift = 0; shift < 56 && (route >> shift); shift += 8) {
                unsigned lane = (route >> shift) & 255;
                if (e.route == parent && e.port == lane) return false;
                parent |= uint64_t(lane) << shift;
            }
        }
    }
    epoch = c.attachmentChanges;
    const bool ok = action();
    epoch = original;
    return ok;
}

// The worker releases the gate in both waits. Keep request ownership until
// the channel timer has exhausted its retries or a reply has arrived.
template<class Nhi, class Wait, class Sleep> struct BootChannel {
    Nhi &n;
    unsigned epoch;
    Wait wait;
    Sleep sleep;
    unsigned upstream() const { return n.ctl.port; }
    bool current() const { return epoch == n.ctl.attachmentChanges; }
    bool pause(unsigned ms) { return sleep(ms, epoch); }
    template<class Action> bool cleanup(uint64_t route, Action action) {
        return cleanupBootAccess(n.ctl, epoch, route, action);
    }
    ConfigRead operator()(uint64_t route, unsigned p, tb_cfg_space space, unsigned offset,
                          unsigned count, uint32_t *words) {
        return readBootConfig(n, epoch, route, p, space, offset, count, words, wait);
    }
    bool program(uint64_t route, unsigned p, tb_cfg_space space, unsigned offset, unsigned count,
                 uint32_t *words, bool retry = true) {
        return readBootConfig(n, epoch, route, p, space, offset, count, words, wait, true, false, retry) == ConfigRead::Ok;
    }
    uint64_t milliseconds() const { return n.milliseconds(); }
    bool write(uint64_t route, unsigned p, tb_cfg_space space, unsigned offset, uint32_t value) {
        return readBootConfig(n, epoch, route, p, space, offset, 1, &value, wait, true) == ConfigRead::Ok;
    }
};

// SSDT14 STCM compares its argument against the boot mode in U4CM before
// issuing CHCM. Even a query runs U4FN, so an unknown or changing fabric
// must be protected before the first platform _OSC.
inline bool mayNegotiate(bool readable, bool idle, unsigned bootMode, bool deferred = false) {
    return readable && (idle || (!deferred && (bootMode & 7) == 1));
}

enum class Handover { Ready, Deferred, Failed, DmaBusy };

// The disconnect worker re-enters this same sequence with the live-path
// latch set. A confirmed grant survives deferred ring takeover, since a
// second invocation of DOCM could change both controllers again.
struct BootTakeover {
    bool attempted {}, deferred {}, everDeferred {}, granted {};

    bool pending() const { return __atomic_load_n(&deferred, __ATOMIC_ACQUIRE); }

    // May be called repeatedly by coalesced disconnect notifications. The
    // caller arms the wakeup before the first census and disarms on failure.
    bool begin() {
        if (attempted && !pending()) return false;
        attempted = true;
        __atomic_store_n(&deferred, false, __ATOMIC_RELEASE);
        return true;
    }
    void arm() { __atomic_store_n(&deferred, true, __ATOMIC_RELEASE); }

    template<class Prepare, class Grant, class Start, class Protected>
    Handover run(bool allowed, Prepare prepare, Grant grant, Start start, Protected live) {
        Handover step = allowed ? prepare() : Handover::Deferred;
        if (step == Handover::Ready && !granted) {
            step = grant();
            granted = step == Handover::Ready;
        }
        if (step == Handover::Ready) step = start();
        if (step == Handover::DmaBusy && live()) step = Handover::Deferred;
        everDeferred |= step == Handover::Deferred;
        __atomic_store_n(&deferred, step == Handover::Deferred, __ATOMIC_RELEASE);
        return step;
    }
};

// IOPCIFamily may enable bus mastering during vector allocation. Reject a
// live data ring before masking any inherited interrupts.
template<class Device> bool isolateForPreparation(Device &d, bool master, uint32_t *saved) {
    if (!d.ctl.canIsolate(d, master)) return false;
    d.ctl.isolate(d, saved);
    return true;
}

// The native grant and D0 precede this operation. An inherited ring's
// enable bit must clear before ctl.start can publish any replacement base.
template<class Device> Handover takeControlRings(Device &d) {
    auto &ctl = d.ctl;
    if (!ctl.canIsolate(d, true) || (ctl.dmaLive && !ctl.stop(d)) || !ctl.start(d))
        return Handover::DmaBusy;
    return Handover::Ready;
}

// CHCM may clear bus mastering. Install owned ring bases before allowing
// a PCI fetch, then arm interrupts. Bootstrap reads the root here. Standby
// leaves submission to the worker that restores the root configuration.
template<class Device, class Pci, class Enable, class Disable>
Handover startRootChannel(Device &d, Pci &pci, Enable enable, Disable disable, const char *&state, bool readRoot = true) {
    pci.setMemoryEnable(true);
    if (!(pci.configRead16(4) & 2)) { state = "memory decode unavailable"; return Handover::Failed; }
    Handover rings = takeControlRings(d);
    if (rings != Handover::Ready) { state = "inherited DMA unavailable"; return rings; }
    pci.setBusMasterEnable(true);
    if (!(pci.configRead16(4) & 4)) {
        d.ctl.stop(d);
        state = "bus mastering refused";
        return Handover::Failed;
    }
    enable();
    if (!readRoot) {
        state = "root resume pending";
        return Handover::Ready;
    }
    if (!d.ctl.begin(d, TB_CFG_SWITCH, 0, 0, 5)) {
        disable();
        d.ctl.stop(d);
        state = "root submission failed";
        return Handover::Failed;
    }
    state = "root read";
    return Handover::Ready;
}

struct BootFabric {
    // A router has six-bit port selectors. A bounded inventory lives off the
    // kernel stack; exhaustion leaves the entire domain protected.
    static constexpr unsigned MaxRouters = 16, MaxTunnels = 64, MaxHops = 512;
    static constexpr unsigned ClxStates = LANE_ADP_CS_1_CL0S_ENABLE | LANE_ADP_CS_1_CL1_ENABLE |
                                           LANE_ADP_CS_1_CL2_ENABLE;
    struct Port {
        tb_port_type type;
        uint16_t maxIn, maxOut, remote;
        uint16_t nfc, buffers, clx;
        // A DPRX failure quarantines this IN for the current OUT attachment.
        // A zero key leaves availability entirely to the IN's own events.
        uint16_t dpTimeoutOut;
        uint8_t phyState, cap, usb4Cap, width, speed, partner, tmuCap, dromLength;
        bool disabled, secondary, dromPair;
        bool primary, dpUnavailable;
        uint32_t cs0, cs2;
    };
    struct Router {
        uint64_t route, uid;
        uint16_t vendor, device;
        struct { bool read, allocated; uint16_t aux, main, usb, pci; } credits;
        bool titanRidge() const {
            return vendor == 0x8086 && (device == 0x15e7 || device == 0x15ea || device == 0x15ef);
        }
        bool alpineRidge() const {
            return vendor == 0x8086 && (device == 0x1576 || device == 0x1578 || device == 0x15c0 ||
                                       device == 0x15d3 || device == 0x15da);
        }
        // tb_switch_get_generation treats unknown legacy routers as generation 1.
        // Only its generation 2/3 Intel devices use the per-connector LC registers.
        bool usesLegacyLc() const {
            if (usb4 || vendor != 0x8086) return false;
            switch (device) {
                case 0x156b: case 0x156d: case 0x157e: // Falcon and Win Ridge
                case 0x8a0d: case 0x8a17: // Ice Lake
                    return true;
                default: return alpineRidge() || titanRidge();
            }
        }
        uint8_t version;
        bool ready, configured, fresh, reattached, noClx;
        uint8_t depth, maxPort, up;
        uint16_t parentLane, tmuCap, tmuInterval, plugCap, lcCap, timeVsec;
        bool usb4, usbEligible, bootPcie, tmuUcap, tmuUni, tmuEnhanced;
        unsigned dpEndpoints;
        Port ports[64];
    } routers[MaxRouters];
    // A port key packs the router index and adapter. Port zero never carries
    // a tunnel, so zero also represents an unattached lane.
    struct Hop { uint16_t in, inId, out, outId; uint8_t credits;
        // Written before ringing the doorbell. A lost write reply still needs rollback.
        bool programmed = false;
        uint16_t nfcBefore = 0, nfcAdded = 0;
    } hops[MaxHops];
    struct Path { uint16_t first, count; };
    struct Tunnel { uint16_t src, dst; bool dp, usb3, boot; unsigned paths;
        bool created, incomplete, retiring, resource, allocationUnconfirmed, dprxDone;
        unsigned epoch, endpointWrites, encapsulationWrites;
        // First-hop CS2 allocations and CS3 scale before the first CM write.
        // Keep the receipt through rediscovery and ambiguous config replies.
        bool usbRestore, usbCmPending, usbQuotaUncertain;
        unsigned usbOriginalFields, usbOriginalScale, usbMaxMbps;
        bool l1Failed;
        uint32_t commonCap;
        unsigned group, dpMbps, requestedMbps, usbUp, usbDown, usbScale, bwNotifications; bool dpRequest, bandwidthMode; Path path[3]; } tunnels[MaxTunnels];
    // A config route can be reused. Only restore a direct display link for the
    // UID that drove it, even after the unplug event leaves the RX journal.
    struct DisplayPeers {
        uint64_t uid[64];
        void remember(const Router &sw) {
            if (sw.usb4 && sw.depth == 1 && sw.uid) uid[sw.parentLane] = sw.uid;
        }
        bool returning(const Router &sw) const {
            return sw.fresh && sw.usb4 && sw.depth == 1 && sw.uid &&
                   uid[sw.parentLane] == sw.uid;
        }
    } displayPeers;
    // Largest DROM length field is 12 bits plus the 13-byte prefix. The
    // worker reuses this aligned buffer for one router at a time.
    uint32_t drom[1028];
    unsigned routerCount, tunnelCount, hopCount;
    uint64_t lastRoute;
    unsigned lastPort, lastOffset;
    tb_cfg_space lastSpace;
    const char *fault, *displayState, *pciState, *usbState;

    Port &port(unsigned key) { return routers[key >> 6].ports[key & 63]; }
    const Port &port(unsigned key) const { return routers[key >> 6].ports[key & 63]; }

    bool fail(const char *why) { fault = why; return false; }

    template<class Reader> ConfigRead read(Reader &io, unsigned router, unsigned p, tb_cfg_space space,
                                           unsigned offset, unsigned count, uint32_t *data) {
        lastRoute = routers[router].route;
        lastPort = p;
        lastOffset = offset;
        lastSpace = space;
        auto result = io(lastRoute, p, space, offset, count, data);
        if (result == ConfigRead::Failed) fault = "config read failed";
        return result;
    }

    // tb_init_port and tb_port_find_cap. The header already contains the
    // capability link and adapter enables. Follow only the list relevant to
    // this adapter. The 8-bit next field bounds a broken firmware chain.
    template<class Reader> bool scanPort(Reader &io, unsigned r, unsigned p) {
        if (routers[r].ports[p].disabled) return true;
        uint32_t data[8];
        auto result = read(io, r, p, TB_CFG_PORT, 0, 8, data);
        if (result == ConfigRead::Unimplemented) return true;
        if (result != ConfigRead::Ok) return false;
        tb_regs_port_header hdr;
        __builtin_memcpy(&hdr, data, sizeof(hdr));
        auto &a = routers[r].ports[p];
        a.type = hdr.type;
        a.maxIn = hdr.max_in_hop_id;
        a.maxOut = hdr.max_out_hop_id;
        a.nfc = hdr.nfc_credits & ADP_CS_4_NFC_BUFFERS_MASK;
        a.buffers = (hdr.nfc_credits & ADP_CS_4_TOTAL_BUFFERS_MASK) >> ADP_CS_4_TOTAL_BUFFERS_SHIFT;
        if (a.type == TB_TYPE_PORT && a.dromLength) {
            if (a.dromLength != 8) return fail("invalid DROM lane descriptor");
            if (a.dromPair && (!a.partner || a.partner > routers[r].maxPort || a.partner == p))
                return fail("invalid DROM lane partner");
        }
        const uint32_t cs5 = data[ADP_CS_5];
        const bool lane = a.type == TB_TYPE_PORT;
        const bool dp = a.type == TB_TYPE_DP_HDMI_IN || a.type == TB_TYPE_DP_HDMI_OUT;
        if (!lane && !dp && a.type != TB_TYPE_PCIE_DOWN && a.type != TB_TYPE_PCIE_UP &&
            a.type != TB_TYPE_USB3_DOWN && a.type != TB_TYPE_USB3_UP) return true;
        unsigned cap = hdr.first_cap_offset;
        bool found = false;
        for (unsigned n = 0; cap && n < 255; ++n) {
            if (read(io, r, p, TB_CFG_PORT, cap, 1, data) != ConfigRead::Ok) return false;
            const unsigned next = data[0] & 255;
            const unsigned kind = (data[0] >> 8) & 255;
            if (lane && kind == TB_PORT_CAP_TIME1) a.tmuCap = uint8_t(cap);
            if (lane && kind == TB_PORT_CAP_USB4) {
                a.usb4Cap = uint8_t(cap);
                a.primary = true;
                // usb4_port_hotplug_enable clears only DHP. Arm before
                // sampling connectivity so a concurrent change is replayed.
                if ((cs5 & ADP_CS_5_DHP) && !io.write(routers[r].route, p, TB_CFG_PORT, ADP_CS_5,
                                                       cs5 & ~ADP_CS_5_DHP)) return fail("hotplug enable failed");
            }
            if (kind == (lane ? TB_PORT_CAP_PHY : TB_PORT_CAP_ADAP)) {
                found = true;
                a.cs0 = data[0];
                a.cap = uint8_t(cap);
                if (lane) {
                    a.primary |= !routers[r].usb4 && !a.secondary;
                }
                if (!lane) return true;
            }
            cap = next;
        }
        // A USB4 subordinate lane has no addressable path table. Only the primary
        // needs a readable PHY state to decide whether to visit a child.
        return (!cap && (found || (lane && !a.primary))) || fail("missing or cyclic adapter capability");
    }

    // tb_wait_for_port polls the lane's PHY for up to ten observations.
    // Leave allocations protected if a connected link stays transitional.
    template<class Reader> bool link(Reader &io, unsigned r, unsigned p, bool wait, bool required = true) {
        auto &a = routers[r].ports[p];
        for (unsigned i = 0; i < 10; ++i) {
            uint32_t word;
            if (read(io, r, p, TB_CFG_PORT, a.cap + LANE_ADP_CS_1, 1, &word) != ConfigRead::Ok) return false;
            a.phyState = (word >> 26) & 15;
            a.width = (word & LANE_ADP_CS_1_CURRENT_WIDTH_MASK) >> LANE_ADP_CS_1_CURRENT_WIDTH_SHIFT;
            a.speed = (word & LANE_ADP_CS_1_CURRENT_SPEED_MASK) >> LANE_ADP_CS_1_CURRENT_SPEED_SHIFT;
            a.clx = uint16_t(word & ClxStates);
            if (!wait || a.phyState == TB_PORT_DISABLED || a.phyState == TB_PORT_UNPLUGGED ||
                (a.phyState >= TB_PORT_UP && a.phyState <= TB_PORT_CL2)) return true;
            if (i != 9 && !io.pause(100)) return false;
        }
        return !required || fail("link changing");
    }

#include "NativeRouter.inc"
#include "NativeHotplug.inc"
#include "NativeDisplay.inc"
#include "NativePci.inc"
#include "NativeUsb.inc"

    // tb_scan_port accepts a primary downstream lane. The outer walk visits
    // newly appended routers only after all of their parent's ports are known.
    template<class Reader> bool scanLane(Reader &io, unsigned r, unsigned p, const Changes &changes) {
        const auto &sw = routers[r];
        const auto &a = sw.ports[p];
        if (!a.primary || a.secondary || a.remote || p == sw.up) return true;
        const uint64_t route = sw.route | (uint64_t(p) << (8 * sw.depth));
        const auto *prior = changes.priorRouter(route);
        const unsigned eventPartner = prior && !prior->usb4 ? 0 : a.partner;
        auto *edge = changes.latest(sw.route, p, eventPartner);
        const auto discardPendingLink = [&] {
            return !changes.started || !changes.started->contains(route) ||
                   abandonRouter(io, (r << 6) | p, route, *changes.started);
        };
        // A lane edge can predate the blind interval. Trust PHY on the
        // standby walk even when the last delivered level was unplugged.
        if (!changes.afterIdleStandby && !sw.fresh && edge && edge->unplug && !changes.stillPresent(route)) {
            // A child can disappear between port configuration and CR, before
            // it enters the committed graph. Its parent still owns PC.
            return discardPendingLink();
        }
        if (!link(io, r, p, true)) return false;
        if (a.phyState == TB_PORT_UNPLUGGED || a.phyState == TB_PORT_DISABLED) return discardPendingLink();
        if (a.phyState < TB_PORT_UP || a.phyState > TB_PORT_CL2) return fail("link changing");
        if (sw.depth >= USB4_SWITCH_MAX_DEPTH || routerCount == MaxRouters) return fail("router inventory full");
        auto &child = routers[routerCount++];
        child.route = route;
        child.fresh = changes.started && changes.newRouter(sw.route, p, eventPartner, child.route, sw.fresh);
        child.reattached = changes.reattached(sw.route, p, eventPartner, route);
        child.depth = sw.depth + 1;
        child.parentLane = uint16_t((r << 6) | p);
        return true;
    }

    // Walk configured routes breadth first. Use the reply ingress as in
    // tb_cfg_get_upstream_port and wire both lanes as in tb_configure_link.
    // An enabled route is required before adopting its programmed paths.
    template<class Reader> bool scan(Reader &io, const tb_regs_switch_header &root, unsigned rootPort,
                                     const Changes &changes, unsigned firstRouter = 0) {
        if (!firstRouter) routerCount = 1;
        for (unsigned r = firstRouter; r < routerCount; ++r) {
            auto &sw = routers[r];
            auto hdr = root;
            if (r) {
                uint32_t data[5];
                // tb_switch_alloc unlocks the downstream adapter before
                // probing. During first adoption an edge can be a duplicate
                // for a boot router whose lock setting must be preserved.
                if (sw.fresh && (changes.previous || routers[sw.parentLane >> 6].fresh) &&
                    routers[sw.parentLane >> 6].usb4 &&
                    !update(io, sw.parentLane, TB_CFG_PORT, ADP_CS_4, ADP_CS_4_LCK, 0)) return false;
                if (read(io, r, 0, TB_CFG_SWITCH, 0, 5, data) != ConfigRead::Ok) return false;
                __builtin_memcpy(&hdr, data, sizeof(hdr));
                sw.up = uint8_t(io.upstream());
                if (!sw.up || sw.up > hdr.max_port_number) return fail("invalid upstream port");
                // A duplicate plug can arrive during initial boot adoption. Preserve
                // a route already configured by firmware until its first departure.
                if (!changes.previous && hdr.enabled && !(changes.started && changes.started->contains(sw.route)))
                    sw.fresh = false;
                // CS1..4 may have enabled a new route before a lost reply or
                // event overflow. Its receipt still requires setup through CR.
                // A committed route requires departure evidence instead.
                if (changes.started && !changes.priorRouter(sw.route) &&
                    (!hdr.enabled || changes.started->contains(sw.route))) sw.fresh = true;
            } else {
                sw.up = uint8_t(rootPort);
            }
            sw.version = (hdr.thunderbolt_version & USB4_VERSION_MAJOR_MASK) >> 5;
            sw.usb4 = sw.version != 0;
            sw.vendor = hdr.vendor_id;
            sw.device = hdr.device_id;
            if (r) {
                if (sw.fresh && changes.started) changes.started->add(sw.route);
                if (sw.fresh && !sw.usb4 &&
                    (!routerCaps(io, r, hdr.first_cap_offset, true) || !sw.plugCap))
                    return fail("legacy plug events capability unavailable");
                if (sw.fresh && !configureRouter(io, r, hdr, changes.protocols, changes.usbPorts)) return false;
                if (!hdr.enabled || ((uint64_t(hdr.route_hi) << 32) | hdr.route_lo) != sw.route)
                    return fail("child route unconfirmed");
            }
            // tb_switch_clx_is_supported excludes Tiger Lake. quirks.c
            // excludes AMD Yellow Carp and Pink Sardine at either end.
            sw.noClx = (sw.vendor == 0x8086 && sw.device >= 0x9a1b && sw.device <= 0x9a21 && (sw.device & 1)) ||
                       (sw.vendor == 0x0438 && sw.device >= 0x0208 && sw.device <= 0x020b);
            if (sw.usb4) {
                uint32_t id[2];
                if (read(io, r, 0, TB_CFG_SWITCH, ROUTER_CS_7, 2, id) != ConfigRead::Ok) return false;
                sw.uid = id[0] | (uint64_t(id[1]) << 32);
            }
            sw.maxPort = hdr.max_port_number;
            if (!routerInfo(io, r, hdr.first_cap_offset)) return false;
            for (unsigned p = 1; p <= sw.maxPort; ++p)
                if (!scanPort(io, r, p)) return false;
            // tb_switch_default_link_ports pairs adjacent lanes only in
            // the absence of explicit DROM pairing.
            for (unsigned p = 1; p < sw.maxPort; ++p) {
                auto &a = sw.ports[p], &b = sw.ports[p+1];
                if (a.type == TB_TYPE_PORT && b.type == TB_TYPE_PORT && !a.partner && !b.partner) {
                    a.partner = uint8_t(p + 1);
                    b.partner = uint8_t(p);
                    b.secondary = true;
                }
            }
            if (r) {
                auto &parent = routers[sw.parentLane >> 6];
                unsigned down = sw.parentLane & 63;
                auto &up = sw.ports[sw.up];
                if (!up.primary) return fail("child upstream lane missing");
                if (!link(io, r, sw.up, false)) return false;
                if (sw.fresh && (up.phyState < TB_PORT_UP || up.phyState > TB_PORT_CL2))
                    return fail("child upstream link down");
                if (up.tmuCap) {
                    uint32_t mode;
                    if (sw.tmuUcap) {
                        if (read(io, r, sw.up, TB_CFG_PORT, up.tmuCap + TMU_ADP_CS_3, 1, &mode) != ConfigRead::Ok)
                            return false;
                        sw.tmuUni = mode & TMU_ADP_CS_3_UDM;
                    }
                    if ((hdr.thunderbolt_version >> 5) > 1) {
                        if (read(io, r, sw.up, TB_CFG_PORT, up.tmuCap + TMU_ADP_CS_8, 1, &mode) != ConfigRead::Ok)
                            return false;
                        sw.tmuEnhanced = mode & TMU_ADP_CS_8_EUDM;
                    }
                }
                up.remote = sw.parentLane;
                auto &lane = parent.ports[down];
                lane.remote = uint16_t((r << 6) | sw.up);
                if (lane.partner && up.partner) {
                    parent.ports[lane.partner].remote = uint16_t((r << 6) | up.partner);
                    sw.ports[up.partner].remote = uint16_t((sw.parentLane & ~63) | lane.partner);
                }
            }
            if (r && !finishRouter(io, r, changes.started)) return false;
            for (unsigned p = 1; p <= sw.maxPort; ++p)
                if (!scanLane(io, r, p, changes)) return false;
        }
        return true;
    }

    // The hop list is the allocation table. Ingress and egress are distinct
    // namespaces even for the same adapter and numeric ID (tb_port_alloc_hopid).
    bool reserved(unsigned key, unsigned id, bool ingress) const {
        for (unsigned i = 0; i < hopCount; ++i) {
            const auto &h = hops[i];
            if (ingress ? (h.in == key && h.inId == id) : (h.out == key && h.outId == id)) return true;
        }
        return false;
    }

    // Match reverse paths by their far endpoint and final HopID, as in
    // tb_path_find_src_hopid. Probing a disabled or unrelated candidate leaves
    // no reservations. The forward walk fixes the actual remote endpoint.
    template<class Reader> bool path(Reader &io, Tunnel &t, unsigned src, unsigned startId,
                                     unsigned expected, bool reverse, bool *missing = nullptr) {
        for (unsigned candidate = startId; candidate <= port(src).maxIn; ++candidate) {
            Hop pending[TB_PATH_MAX_HOPS];
            unsigned key = src, id = candidate, count = 0, end = 0;
            while (key && count < TB_PATH_MAX_HOPS) {
                if (id < TB_PATH_MIN_HOPID || id > port(key).maxIn) return fail("invalid ingress HopID");
                uint32_t words[2];
                if (read(io, key >> 6, key & 63, TB_CFG_HOPS, 2 * id, 2, words) != ConfigRead::Ok) return false;
                tb_regs_hop h;
                __builtin_memcpy(&h, words, sizeof(h));
                if (!h.enable) break;
                end = (key & ~63U) | h.out_port;
                if (!h.out_port || h.next_hop < TB_PATH_MIN_HOPID || h.next_hop > port(end).maxOut)
                    return fail("invalid egress HopID");
                pending[count++] = {uint16_t(key), uint16_t(id), uint16_t(end),
                                    uint16_t(h.next_hop), uint8_t(h.initial_credits)};
                key = port(end).remote;
                id = h.next_hop;
            }
            if (!key && count && (!expected || end == expected) && (!reverse || id == startId)) {
                if (hopCount + count > MaxHops) return fail("hop inventory full");
                auto &p = t.path[t.paths++];
                p = {uint16_t(hopCount), uint16_t(count)};
                for (unsigned j = 0; j < count; ++j) {
                    const auto &h = pending[j];
                    if (reserved(h.in, h.inId, true) || reserved(h.out, h.outId, false))
                        return fail("occupied HopID");
                    hops[hopCount++] = h;
                }
                if (!expected) t.dst = uint16_t(end);
                return true;
            }
            if (!reverse) break;
        }
        if (missing) *missing = true;
        return fail("incomplete enabled path");
    }

    // usb4_usb3_port_cm_request arbitrates first-hop CS1..3 with xHCI.
    // Its HCA transition has a 1.5 s deadline in either direction.
    template<class Reader> bool usbCm(Reader &io, unsigned p, bool take) {
        const auto &a = port(p);
        uint32_t val;
        if (read(io, 0, p, TB_CFG_PORT, a.cap + ADP_USB3_CS_2, 1, &val) != ConfigRead::Ok) return false;
        val = take ? val | ADP_USB3_CS_2_CMR : val & ~ADP_USB3_CS_2_CMR;
        if (!io.write(0, p, TB_CFG_PORT, a.cap + ADP_USB3_CS_2, val)) return false;
        const uint64_t deadline = io.milliseconds() + 1500;
        for (;;) {
            if (read(io, 0, p, TB_CFG_PORT, a.cap + ADP_USB3_CS_1, 1, &val) != ConfigRead::Ok) return false;
            if (bool(val & ADP_USB3_CS_1_HCA) == take) return true;
            if (io.milliseconds() >= deadline) return fail("USB3 bandwidth handshake timed out");
            if (!io.pause(10)) return false;
        }
    }

    // Release the inventory handshake even if an attachment edge interrupted
    // the read. The first-hop downstream adapter is on the surviving host.
    template<class Reader> bool usbAllocation(Reader &io, Tunnel &t, unsigned p) {
        auto &a = port(p);
        uint32_t words[2];
        const bool ok = usbCm(io, p, true) && read(io, 0, p, TB_CFG_PORT, a.cap + ADP_USB3_CS_2, 2, words) == ConfigRead::Ok;
        if (!io.cleanup(0, [&] { return usbCm(io, p, false); }) || !ok) return false;
        t.usbUp = words[0] & ADP_USB3_CS_2_AUBW_MASK;
        t.usbDown = (words[0] & ADP_USB3_CS_2_ADBW_MASK) >> ADP_USB3_CS_2_ADBW_SHIFT;
        t.usbScale = words[1] & ADP_USB3_CS_3_SCALE_MASK;
        return true;
    }

    // Recover the programmed reservation in bandwidth mode. Otherwise the
    // DPRX handshake selects the negotiated or copied remote link capability
    // as in tb_dp_consumed_bandwidth.
    template<class Reader> bool dpAllocation(Reader &io, unsigned r, unsigned p, Tunnel &t) {
        auto &a = port(t.src);
        uint32_t caps[4];
        if (read(io, r, p, TB_CFG_PORT, a.cap + DP_LOCAL_CAP, routers[r].usb4 ? 4 : 2, caps) != ConfigRead::Ok)
            return false;
        if (routers[r].usb4) t.commonCap = caps[3];
        t.dprxDone = t.commonCap & DP_COMMON_CAP_DPRX_DONE;
        if (routers[r].usb4 && (caps[0] & DP_COMMON_CAP_BW_MODE)) {
            uint32_t request;
            if (read(io, r, p, TB_CFG_PORT, a.cap + ADP_DP_CS_8, 1, &request) != ConfigRead::Ok) return false;
            if (request & ADP_DP_CS_8_DPME) {
                t.bandwidthMode = true;
                if (read(io, r, p, TB_CFG_PORT, a.cap + ADP_DP_CS_2, 1, &a.cs2) != ConfigRead::Ok) return false;
                unsigned gr = (a.cs2 & ADP_DP_CS_2_GR_MASK) >> ADP_DP_CS_2_GR_SHIFT;
                if (gr > ADP_DP_CS_2_GR_1G) return fail("unknown DP allocation granularity");
                t.group = (a.cs2 & ADP_DP_CS_2_GROUP_ID_MASK) >> ADP_DP_CS_2_GROUP_ID_SHIFT;
                t.dpRequest = request & ADP_DP_CS_8_DR;
                t.requestedMbps = (request & ADP_DP_CS_8_REQUESTED_BW_MASK) * (250U << gr);
                // tb_dp_consumed_bandwidth charges the copied remote caps
                // while DPRX is pending, before DPME's allocation counts.
                if (t.dprxDone) {
                    t.dpMbps = (caps[2] >> DP_STATUS_ALLOCATED_BW_SHIFT) * (250U << gr);
                    return true;
                }
            }
        }
        uint32_t cap = t.dprxDone ? caps[3] : caps[1];
        const unsigned rates[] = {1620, 2700, 5400, 8100};
        unsigned rate = (cap & DP_COMMON_CAP_RATE_MASK) >> DP_COMMON_CAP_RATE_SHIFT;
        unsigned width = (cap & DP_COMMON_CAP_LANES_MASK) >> DP_COMMON_CAP_LANES_SHIFT;
        if (rate >= 4 || width > 2) return fail("unknown DP link bandwidth");
        t.dpMbps = rates[rate] * (1U << width) * 8 / 10;
        return true;
    }

    // A dock reset can clear its half of a created USB3 tunnel before the
    // host PE drops. Preserve the old receipt so the retry can drain it.
    void retireBrokenUsb(BootFabric *previous, unsigned key) const {
        if (!previous) return;
        const auto &sw = routers[key >> 6];
        for (unsigned i = 0; i < previous->tunnelCount; ++i) {
            auto &t = previous->tunnels[i];
            const auto &old = previous->routers[t.src >> 6];
            if (t.usb3 && t.created && (t.src & 63) == (key & 63) && old.route == sw.route && old.uid == sw.uid) {
                t.retiring = true;
                return;
            }
        }
    }

    template<class Reader> bool discoverTunnels(Reader &io, unsigned first = 0, BootFabric *previous = nullptr) {
        for (unsigned r = first; r < routerCount; ++r) {
            for (unsigned p = 1; p <= routers[r].maxPort; ++p) {
                const unsigned key = (r << 6) | p;
                auto &a = port(key);
                const bool dp = a.type == TB_TYPE_DP_HDMI_IN;
                const bool usb = a.type == TB_TYPE_USB3_DOWN;
                if (!dp && !usb && a.type != TB_TYPE_PCIE_DOWN) continue;
                if (read(io, r, p, TB_CFG_PORT, a.cap, 1, &a.cs0) != ConfigRead::Ok) return false;
                const unsigned enable = dp ? ADP_DP_CS_0_AE | ADP_DP_CS_0_VE :
                    usb ? ADP_USB3_CS_0_PE : ADP_PCIE_CS_0_PE;
                if (!(a.cs0 & enable)) continue;
                if ((a.cs0 & enable) != enable) return fail("source partially enabled");
                if (tunnelCount == MaxTunnels) return fail("tunnel inventory full");
                auto &t = tunnels[tunnelCount];
                t.src = uint16_t(key);
                t.dp = dp;
                t.usb3 = usb;
                unsigned pairId = usb ? TB_USB3_HOPID : TB_PCI_HOPID;
                bool missing = false;
                if (!path(io, t, key, dp ? TB_DP_VIDEO_HOPID : pairId, 0, false, &missing)) {
                    if (usb && missing) retireBrokenUsb(previous, key);
                    return false;
                }
                auto &dst = port(t.dst);
                if (dst.type != (dp ? TB_TYPE_DP_HDMI_OUT : usb ? TB_TYPE_USB3_UP : TB_TYPE_PCIE_UP)) return fail("wrong destination type");
                if (dp && !path(io, t, key, TB_DP_AUX_TX_HOPID, t.dst, false)) return false;
                if (!path(io, t, t.dst, dp ? TB_DP_AUX_RX_HOPID : pairId, key, true, &missing)) {
                    if (usb && missing) retireBrokenUsb(previous, key);
                    return false;
                }
                // tb_tunnel_discover_dp/pci validate the far adapter after
                // the reverse walk. Read OUT HPD in the same reply as CS0.
                uint32_t final[3];
                if (read(io, t.dst >> 6, t.dst & 63, TB_CFG_PORT, dst.cap, dp ? 3 : 1, final) != ConfigRead::Ok)
                    return false;
                dst.cs0 = final[0];
                if ((dst.cs0 & enable) != enable) {
                    if (usb) retireBrokenUsb(previous, key);
                    return fail("destination disabled");
                }
                if (dp) {
                    dst.cs2 = final[2];
                    if (!(dst.cs2 & ADP_DP_CS_2_HPD)) return fail("destination HPD low");
                }
                if (dp) {
                    if (!dpAllocation(io, r, p, t)) return false;
                    if (!r) displayPeers.remember(routers[t.dst >> 6]);
                    ++routers[r].dpEndpoints;
                    ++routers[t.dst >> 6].dpEndpoints;
                } else if (usb) {
                    if (!r && !usbAllocation(io, t, p)) return false;
                    t.endpointWrites = 3;
                    for (unsigned n = 0; n < t.paths; ++n)
                        for (unsigned k = 0; k < t.path[n].count; ++k)
                            hops[t.path[n].first+k].programmed = true;
                } else {
                    unsigned ancestor = t.dst >> 6;
                    t.endpointWrites = 3;
                    for (unsigned n = 0; n < t.paths; ++n)
                        for (unsigned k = 0; k < t.path[n].count; ++k)
                            hops[t.path[n].first+k].programmed = true;
                    // tb_pci_set_ext_encapsulation clears EE on v2 endpoints
                    // during retirement regardless of the current link speed.
                    if (routers[r].version >= 2 && routers[ancestor].version >= 2)
                        t.encapsulationWrites = 3;
                    while (ancestor != r) {
                        if (!ancestor) return fail("PCIe destination outside source subtree");
                        routers[ancestor].bootPcie = true;
                        ancestor = routers[ancestor].parentLane >> 6;
                    }
                }
                ++tunnelCount;
            }
        }
        return true;
    }

    // tb_attach_bandwidth_group shares a group between DP INs on the same
    // router pair. Preserve hardware-assigned groups during adoption.
    unsigned displayGroup(const Tunnel &t) const {
        unsigned occupied = 0;
        for (unsigned i = 0; i < tunnelCount; ++i) {
            const auto &other = tunnels[i];
            if (!other.dp || !other.group) continue;
            if ((t.src >> 6) == (other.src >> 6) && (t.dst >> 6) == (other.dst >> 6)) return other.group;
            occupied |= 1U << other.group;
        }
        for (unsigned g = 1; g <= 7; ++g) if (!(occupied & (1U << g))) return g;
        return 0;
    }

    // Keep notification addresses until the active adapter's latched request
    // and allocated bandwidth have been sampled.
    void recoverGroups(const BootUnplugs &requests) {
        for (unsigned i = 0; i < tunnelCount; ++i) {
            auto &t = tunnels[i];
            if (!t.dp) continue;
            if (!t.group) t.group = displayGroup(t);
            for (unsigned j = 0; j < requests.used; ++j) {
                const auto &e = requests.entries[j];
                if (e.route == routers[t.src >> 6].route && e.port == (t.src & 63)) t.bwNotifications = e.count;
            }
        }
    }

    // A duplicate plug leaves an inherited path in place. A falling edge on
    // any adapter traversed by this path ends its boot ancestry.
    bool departed(const Tunnel &t, const BootUnplugs &journal) const {
        if (journal.overflow) return true;
        for (unsigned i = 0; i < journal.used; ++i) {
            const auto &e = journal.entries[i];
            for (unsigned j = 0; j < t.paths; ++j) {
                const auto &path = t.path[j];
                for (unsigned k = 0; k < path.count; ++k) {
                    const auto &h = hops[path.first+k];
                    if (routers[h.in >> 6].route == e.route &&
                        ((h.in & 63) == e.port || (h.out & 63) == e.port)) return true;
                }
            }
        }
        return false;
    }

    // Resolve buffered plug events after reading the topology, just as
    // tb_handle_hotplug resolves the event's originating router and adapter.
    // An unreachable router makes its event ambiguous (lane or DP adapter).
    template<class Journal> bool dpUnplugs(const Journal &journal, unsigned &count) const {
        count = 0;
        if (journal.overflow) return false;
        for (unsigned i = 0; i < journal.used; ++i) {
            const auto &event = journal.entries[i];
            unsigned r = 0;
            while (r < routerCount && routers[r].route != event.route) ++r;
            if (r == routerCount || event.port > routers[r].maxPort) return false;
            if (routers[r].ports[event.port].type == TB_TYPE_DP_HDMI_OUT) count += event.count;
        }
        return true;
    }

    // Adapter events have no UID. Compare their journal sequence with the
    // attachment boundary on each fresh ancestor, including its partner lane.
    // A duplicate rise on a connected lane does not move that boundary.
    const PlugEvents::Edge *displayEdge(const Changes &changes, unsigned r, unsigned p) const {
        const auto seq = changes.latestSequence(routers[r].route, p);
        if (!seq) return nullptr;
        for (unsigned a = r; a && routers[a].fresh; a = routers[a].parentLane >> 6) {
            const unsigned key = routers[a].parentLane;
            const auto &lane = port(key);
            const auto parent = routers[key >> 6].route;
            if (seq < changes.attachSequence(parent, key & 63, routers[a].usb4 ? lane.partner : 0)) return nullptr;
        }
        return &changes.events->at(seq);
    }

    unsigned survivingOut(const Changes &changes, unsigned oldKey) const {
        const auto &out = changes.previous->routers[oldKey >> 6];
        if (changes.lost(oldKey >> 6)) return 0;
        for (unsigned r = 1; r < routerCount; ++r)
            if (!routers[r].fresh && routers[r].route == out.route && routers[r].uid == out.uid)
                return (r << 6) | (oldKey & 63);
        return 0;
    }

    // Apply the edges since the last committed graph to a separate candidate.
    // With lost history only a PHY or UID observation can retire a route.
    template<class Reader> bool refresh(Reader &io, const tb_regs_switch_header &root, unsigned rootPort,
                                        const PlugEvents &events, uint64_t consumed, BootFabric *previous,
                                        unsigned grants, Changes::Started &started, bool otherChange = false, bool lostFrames = false,
                                        bool afterIdleStandby = false, unsigned usbPorts = 0) {
        Changes changes {};
        changes.previous = previous;
        changes.afterIdleStandby = afterIdleStandby;
        changes.protocols = grants;
        changes.usbPorts = usbPorts;
        changes.started = &started;
        if (!lostFrames && consumed + 1 >= events.oldest()) {
            changes.events = &events;
            changes.first = consumed + 1;
            changes.last = events.count;
        }
        if (!changes.markDepartures(io)) {
            __builtin_memset(this, 0, sizeof(*this));
            return fail("departure interrupted");
        }
        if (changes.events) {
            // A lane plug enumerates just its branch. A removed boot tunnel
            // also changes adapters and hops on surviving routers; re-read
            // those allocations before releasing their IDs.
            if (previous && !afterIdleStandby && !changes.gone && !changes.retained && !otherChange &&
                !previous->unfinishedTunnel() && changes.onlyLanes()) {
                *this = *previous;
                fault = nullptr;
                const unsigned firstNew = routerCount;
                for (unsigned r = 0; r < firstNew; ++r) {
                    auto &sw = routers[r];
                    sw.fresh = false;
                    for (unsigned p = 1; p <= sw.maxPort; ++p) {
                        auto *edge = changes.latest(sw.route, p, sw.ports[p].partner);
                        if (edge && !scanLane(io, r, p, changes))
                            return fail(fault ? fault : "parent lane unavailable");
                    }
                }
                if (scan(io, root, rootPort, changes, firstNew) && discoverTunnels(io, firstNew, previous) &&
                    io.current()) return true;
                return fail(fault ? fault : "child enumeration interrupted");
            }
        }
        if (!adopt(io, root, rootPort, changes)) return false;
        for (unsigned r = 0; r < routerCount; ++r) {
            auto &sw = routers[r];
            const Router *old = nullptr;
            if (previous) for (unsigned i = 0; i < previous->routerCount; ++i) {
                const auto &prior = previous->routers[i];
                if (!changes.lost(i) && sw.route == prior.route && sw.uid == prior.uid) {
                    old = &prior;
                    break;
                }
            }
            if (old && !sw.fresh) sw.usbEligible = old->usbEligible;
            for (unsigned p = 1; p <= sw.maxPort; ++p) {
                auto &a = sw.ports[p];
                if (a.type != TB_TYPE_DP_HDMI_IN && a.type != TB_TYPE_DP_HDMI_OUT) continue;
                auto *edge = displayEdge(changes, r, p);
                // A live OUT's HPD can recover a lost plug event. A timeout
                // belongs to the sink that failed, while an explicit IN
                // unplug remains in force until its own next edge.
                if (edge) a.dpUnavailable = edge->unplug;
                else if (old && (changes.events || a.type == TB_TYPE_DP_HDMI_IN)) {
                    const auto &prior = old->ports[p];
                    if (prior.dpTimeoutOut) a.dpTimeoutOut = uint16_t(survivingOut(changes, prior.dpTimeoutOut));
                    a.dpUnavailable = prior.dpTimeoutOut ? a.dpTimeoutOut != 0 : prior.dpUnavailable;
                }
            }
        }
        return !previous || recoverCreated(*previous);
    }

    // Called once per inventory attempt, with the root header from hop zero.
    // Discard every temporary reservation on indeterminate reachability; a
    // partially inventoried domain cannot supply IDs for a new tunnel.
    template<class Reader> bool adopt(Reader &io, const tb_regs_switch_header &root, unsigned rootPort,
                                      const Changes &changes) {
        __builtin_memset(this, 0, sizeof(*this));
        if (changes.previous) displayPeers = changes.previous->displayPeers;
        if (changes.retire(io, *this) && scan(io, root, rootPort, changes) &&
            discoverTunnels(io, 0, changes.previous) && io.current()) return true;
        tunnelCount = hopCount = 0;
        if (!fault) fault = "config space unavailable";
        return false;
    }
    template<class Reader> bool adopt(Reader &io, const tb_regs_switch_header &root, unsigned rootPort) {
        Changes idle {};
        return adopt(io, root, rootPort, idle);
    }

};
// Router indices can move on a rescan. Keep the boot endpoint identities
// in route/adapter coordinates until the NHI channel is restarted.
struct BootOrigins {
    struct Endpoints { uint64_t src, dst; unsigned in, out; } entries[BootFabric::MaxTunnels] {};
    unsigned used {};
    bool initialized {};
    void classify(BootFabric &f, const BootUnplugs &departures, bool firstChannel) {
        for (unsigned i = 0; i < f.tunnelCount; ++i) {
            auto &t = f.tunnels[i];
            Endpoints e {f.routers[t.src >> 6].route, f.routers[t.dst >> 6].route,
                         unsigned(t.src & 63), unsigned(t.dst & 63)};
            t.boot = false;
            if (t.created || !firstChannel || f.departed(t, departures)) continue;
            if (!initialized) entries[used++] = e;
            for (unsigned j = 0; j < used; ++j) {
                const auto &b = entries[j];
                if (e.src == b.src && e.dst == b.dst && e.in == b.in && e.out == b.out) t.boot = true;
            }
        }
        initialized = true;
    }
};
// One physical TRP per instance, owned by the CM gate. IOPCI2PCIBridge
// gives a newly active link 2000 ms by default before probing.
struct PciPublication {
    bool seeded {}, up {}, pending {}, probed {}, stable {};
    unsigned generation {};
    uint64_t began {}, stableSince {}, lastChild {}, previousChild {};

    // Sample before the CM makes its first PE write. Adopted links only
    // start a fallback window when they change, preserving the boot subtree.
    void seed(bool adopted, uint64_t child) {
        seeded = true;
        up = adopted;
        lastChild = child;
    }

    void change(bool active, unsigned epoch, uint64_t now) {
        if (active == up && (!up || generation == epoch)) return;
        previousChild = lastChild;
        up = active;
        generation = epoch;
        began = now;
        pending = true;
        stable = probed = false;
    }

    static bool linkMatches(uint16_t status, bool up) {
        constexpr uint16_t Training = 0x0800, Dllla = 0x2000;
        // IOPCIConfigurator::waitForLinkUp includes the Training bit.
        // DLLLA alone can survive retraining on an already active link.
        return status != 0xffff && !(status & Training) && bool(status & Dllla) == up;
    }

    bool observe(uint64_t now, bool registryValid, uint16_t status, uint64_t firstChild) {
        if (!pending) return false;
        if (registryValid && linkMatches(status, up)) {
            if (up ? firstChild && firstChild != previousChild : !firstChild) {
                if (up) lastChild = firstChild;
                pending = false;
                return false;
            }
            if (!stable) { stable = true; stableSince = now; }
        } else stable = false;
        // Bound the observation of a link that never trains or a bridge
        // that cannot enumerate. A later attachment starts its own window.
        if (now - began >= 7500) pending = false;
        return pending && stable && !probed && now - stableSince >= 2250;
    }

    // The worker samples again just before handing the TRP to IOPCIFamily.
    // A retrain between the registry sample and dispatch restarts the wait.
    bool claimProbe(uint16_t status) {
        if (!linkMatches(status, up)) { stable = false; return false; }
        probed = true;
        return true;
    }
};
}} // namespace bstb::native
