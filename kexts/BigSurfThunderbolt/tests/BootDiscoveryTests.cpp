// Feed actual NHI read frames to two enumerated USB4 routers. Each direction
// has its own lane HopIDs. Boot adoption permits only maintenance writes.
// The hotplug cases also model router setup and surviving-hop teardown.
#include "NativeDevice.hpp"
#include "../NativeDiscovery.hpp"
#include "../NativeOsc.hpp"
#include <cstdio>
#include <map>
#include <tuple>

namespace {
using Address = std::tuple<unsigned, unsigned, unsigned, unsigned>;
struct FabricDevice {
    Device nhi {false, false};
    std::map<unsigned, std::vector<uint8_t>> rom;
    unsigned pciCommand = 6;
    bool interruptsEnabled = false;
    void setMemoryEnable(bool enable) { if (enable) pciCommand |= 2; else pciCommand &= ~2U; }
    void setBusMasterEnable(bool enable) {
        assert(nhi.ctl.running && nhi.rxDoorbells);
        if (enable) pciCommand |= 4;
        else pciCommand &= ~4U;
    }
    unsigned configRead16(unsigned off) const { assert(off == 4); return pciCommand; }
    Handover start() {
        const char *state;
        return startRootChannel(nhi, *this, [&] { interruptsEnabled = true; },
                                [&] { interruptsEnabled = false; }, state);
    }
    unsigned delays = 0, connectingReads = 0;
    unsigned legacyClock = 0, legacyCommand = 0, legacyCtl = 0x82;
    unsigned legacyRoute = UINT32_MAX;
    bool holdUsbHca = false, ignoreUsbPe = false, unplugOnUsbPe = false;
    bool holdUsbDownPe = false, holdUsbDownHop = false;
    unsigned loseUsbQuotaReplies = 0;
    unsigned usbHcaReadMs = 0;
    std::vector<std::pair<unsigned, bool>> usbEnables;
    unsigned losePciDownReplies = 0;
    bool unplugOnPciUp = false, bridgeTimeout = false;
    std::vector<std::pair<unsigned, bool>> pciEnables;
    std::vector<uint32_t> bridgeData, bridgeCommands;
    unsigned ingress(unsigned route) const { return route ? 1 : 0; }
    std::map<Address, uint32_t> config;
    unsigned epoch = 0, clockMs = 0, enumerations = 0;
    bool hotplug = false, childGone = false, duringHeader = false, holdCR = false;
    bool unplugOnParentTime = false;
    unsigned dropHeaderReplies = 0;
    std::map<unsigned, unsigned> rrReads, crReads, operations;
    bool dpReleased = false, timePosted = false, bonded = false;
    bool display = false, dpBusy = false, dpAllocated = false, refuseAux = false, unplugDuringDprx = false;
    bool opUnsupported = false, bufferTable = false, refuseRelease = false, bufferTableError = false;
    bool unplugOnAlloc = false;
    bool refuseParentClx = false, holdTimePost = false;
    unsigned parentPhyWrites = 0, timePostReads = 0;
    bool awaitingDisplayReturn = false;
    unsigned displayAllocations = 0, dropAuxReplies = 0, dropAllocReplies = 0, dpOwner = 0;
    std::vector<Address> displayHopWrites;
    unsigned injectedPort = 3;
    void addDownstream(unsigned parent, unsigned lane) {
        // These cabinets have a second independent cable connector.
        for (unsigned i = 0; i < 8; ++i)
            reg(parent, lane, 1, i) = reg(3, 1, 1, i);
        reg(parent, lane, 1, 0x10) = 0x118;
        reg(parent, lane, 1, 0x18) = 0x600;
        reg(parent, lane, 1, 0x11) = (2U << 26) | (2U << 20) | (4U << 16);
        unsigned route = parent ? parent | (lane << 8) : lane;
        const auto source = config;
        for (const auto &entry : source) {
            const auto &addr = entry.first;
            if (std::get<0>(addr) == 3)
                reg(route, std::get<1>(addr), std::get<2>(addr), std::get<3>(addr)) = entry.second;
        }
        rom[route] = rom[3];
        reg(route, 0, 2, 3) = 0;
        reg(route, 0, 2, 2) = 0;
        // The new router has no other devices or enabled protocol endpoints.
        if (parent) reg(route, lane, 1, 0x11) = 7U << 26;
        reg(route, 5, 1, 0x10) &= 0x3fffffff;
        reg(route, 8, 1, 0x10) &= 0x7fffffff;
        reg(route, 0, 2, 7) = route + 0x100;
    }
    uint64_t milliseconds() const { return clockMs; }
    void event(unsigned route, unsigned p, bool unplug) {
        std::vector<uint8_t> frame(16);
        put(frame.data(), 0x80000000);
        put(frame.data()+4, route);
        put(frame.data()+8, (uint32_t(unplug) << 31) | p);
        checksum(frame);
        nhi.deliver(frame, 5);
        nhi.irq();
        auto ack = nhi.transmit(3);
        assert(word(ack.data()+4) == route && word(ack.data()+8) == ((2U + unplug) << 30 | p << 8 | 7));
        nhi.irq();
    }
    bool detachDuringWalk = false;
    unsigned missingRoute = 99, missingAdapter = 0;
    // The router supports one bonded connector (two lanes but one path
    // table), a DP adapter, and a PCIe adapter. Root lane 3 leads to child
    // lane 1. Video, AUX and PCIe use distinct IDs on the shared link.
    FabricDevice() {
        for (unsigned route : {0U, 3U}) {
            // A revision-3 DROM with explicit dual-link port entries.
            auto &bytes = rom[route];
            bytes.resize(32);
            bytes[13] = 3;
            bytes[14] = 19;
            unsigned lane = route ? 1 : 3;
            bytes[16] = bytes[24] = 8;
            bytes[17] = 128 | lane;
            bytes[18] = 128;
            bytes[19] = lane + 1;
            bytes[25] = 128 | (lane + 1);
            bytes[26] = 144;
            bytes[27] = lane;
            uint32_t crc = crc32c(bytes.data()+13, 19);
            memcpy(bytes.data()+9, &crc, 4);
            reg(route, 0, 2, 0) = 0x12348086;
            reg(route, 0, 2, 1) = (8 << 14) | (route ? (1 << 8) | (1 << 20) : 0);
            reg(route, 0, 2, 2) = route;
            reg(route, 0, 2, 3) = 0x80000000;
            reg(route, 0, 2, 4) = 0x20001000;
            for (unsigned p = 1; p <= 8; ++p) {
                unsigned lane = route ? 1 : 3;
                unsigned type = p == lane || p == lane + 1 ? 1 : 0;
                if (p == (route ? 5U : 6U)) type = route ? 0xe0102 : 0xe0101;
                if (p == 8) type = route ? 0x100102 : 0x100101;
                if (!route && p == 1) type = 2; // NHI
                reg(route, p, 1, 1) = type ? 0x10 : 0;
                reg(route, p, 1, 2) = 0x20000000 | type;
                reg(route, p, 1, 3) = p << 20;
                reg(route, p, 1, 4) = (64 << 20) | 12;
                reg(route, p, 1, 5) = (31 << 11) | 31;
                if (type == 1) {
                    reg(route, p, 1, 0x10) = 0x100 | (p == lane ? 0x18 : 0);
                    reg(route, p, 1, 0x11) = (2 << 26) | (2 << 20) | (4 << 16) | 0x30; // CL0
                    if (p == lane) reg(route, p, 1, 0x18) = 0x600;
                } else if (type >> 16 == 0xe) {
                    reg(route, p, 1, 0x10) = 0xc0090400;
                    reg(route, p, 1, 0x17) = 0x80002300; // DPRX done, four HBR3 lanes
                    reg(route, p, 1, 0x11) = (8 << 11) | 8;
                    reg(route, p, 1, 0x12) = route ? 0x40 : 0;
                } else if (type >> 16 == 0x10) {
                    reg(route, p, 1, 0x10) = 0x80000400;
                }
            }
        }
        forward(6, 9, 16, 5);
        forward(6, 8, 17, 5);
        forward(8, 8, 18, 8);
        reverse(5, 19, 6);
        reverse(8, 20, 8);
    }
    uint32_t &reg(unsigned r, unsigned p, unsigned space, unsigned offset) {
        return config[{r, p, space, offset}];
    }
    void hop(unsigned r, unsigned in, unsigned id, unsigned out, unsigned next) {
        reg(r, in, 0, 2 * id) = 0x80000000 | (4 << 17) | (out << 11) | next;
    }
    void forward(unsigned src, unsigned id, unsigned mid, unsigned dst) {
        hop(0, src, id, 3, mid);
        hop(3, 1, mid, dst, id);
    }
    void reverse(unsigned src, unsigned mid, unsigned dst) {
        hop(3, src, 8, 1, mid);
        hop(0, 3, mid, dst, 8);
    }

    // Decode the transmitted frame independently of Control's pending address.
    // Replies carry their upstream adapter, including errors for unused ports.
    ConfigRead operator()(uint64_t route, unsigned p, tb_cfg_space space, unsigned offset,
                          unsigned count, uint32_t *result) {
        return readBootConfig(nhi, epoch, route, p, space, offset, count, result, [&] {
            reply(route, p, space, offset, count);
            if (detachDuringWalk && route == 3 && space == TB_CFG_HOPS) {
                std::vector<uint8_t> frame(16);
                put(frame.data(), 0x80000000);
                put(frame.data() + 8, 0x80000003); // host lane 3 disconnected
                checksum(frame);
                nhi.deliver(frame, 5);
                nhi.irq();
            }
            return true;
        });
    }
    unsigned upstream() const { return nhi.ctl.port; }
    bool current() const { return epoch == nhi.ctl.attachmentChanges; }
    template<class Action> bool cleanup(uint64_t route, Action action) {
        return cleanupBootAccess(nhi.ctl, epoch, route, action);
    }
    bool pause(unsigned ms) {
        assert(ms == 100 || ms == 50 || ms == 10 || ms == 1);
        clockMs += ms;
        ++delays;
        if (ms == 50 && awaitingDisplayReturn) {
            assert((reg(0, 6, 1, 0x10) & reg(3, 5, 1, 0x10) & 0xc0000000U) == 0xc0000000U);
            reg(0, 6, 1, 0x17) |= DP_COMMON_CAP_DPRX_DONE;
            awaitingDisplayReturn = false;
        }
        if (ms == 50 && unplugDuringDprx) {
            childGone = true;
            reg(0, 3, 1, 0x11) = 7U << 26;
            event(0, 3, true);
            return false;
        }
        return true;
    }

    // Accept only the maintenance transactions used for DROM, CMR and
    // notification arming. A fabric reset or endpoint write fails the test.
    bool write(uint64_t route, unsigned p, tb_cfg_space space, unsigned off, uint32_t value) {
        return readBootConfig(nhi, epoch, route, p, space, off, 1, &value, [&] {
            reply(route, p, space, off, 1, true);
            return true;
        }, true) == ConfigRead::Ok;
    }
    bool program(uint64_t route, unsigned p, tb_cfg_space space, unsigned off, unsigned count,
                 uint32_t *words, bool retry = true) {
        assert(hotplug);
        return readBootConfig(nhi, epoch, route, p, space, off, count, words, [&] {
            do {
                reply(route, p, space, off, count, true, true);
                if (nhi.ctl.result == Result::Waiting) nhi.ctl.deadline(nhi);
            } while (nhi.ctl.result == Result::Waiting);
            return true;
        }, true, false, retry) == ConfigRead::Ok;
    }
    std::map<unsigned, uint32_t> metadata;
    uint32_t readWord(unsigned route, unsigned p, unsigned space, unsigned off) {
        if (hotplug && route && space == TB_CFG_SWITCH && off == 6) {
            auto &status = reg(route, 0, 2, 6);
            if (rrReads[route] && !--rrReads[route]) status |= 1U << 24;
            if (crReads[route] && !--crReads[route] && !holdCR) status |= 1U << 25;
            return status;
        }
        if (space == TB_CFG_SWITCH && rom.count(route) && route != legacyRoute) {
            if (off == ROUTER_CS_26) return operations[route];
            if (display && operations[route] == USB4_SWITCH_OP_BUFFER_ALLOC) {
                if (off == ROUTER_CS_25) return 5;
                const unsigned table[] = {0x80001, 0x20002, 0x120003, 0x80004, 0x40005};
                if (off >= ROUTER_CS_9 && off < ROUTER_CS_9 + 5) return table[off - ROUTER_CS_9];
            }
            if (off >= ROUTER_CS_9 && off < ROUTER_CS_25) {
                const unsigned at = (metadata[route] & 0x7ffc) + 4 * (off - ROUTER_CS_9);
                uint32_t word = 0;
                auto &bytes = rom[route];
                for (unsigned b = 0; b < 4 && at+b < bytes.size(); ++b)
                    word |= uint32_t(bytes[at+b]) << (8*b);
                return word;
            }
        }
        if (route == legacyRoute && space == TB_CFG_SWITCH && off == 0x34) return legacyCtl;
        auto it = config.find({route, p, space, off});
        uint32_t word = it == config.end() ? 0 : it->second;
        if (!route && p == 7 && space == TB_CFG_PORT && off == 0x11) clockMs += usbHcaReadMs;
        if (!route && p == 3 && space == TB_CFG_PORT && off == 0x11 && connectingReads) {
            --connectingReads;
            return (word & ~(15U << 26)) | (1U << 26);
        }
        return word;
    }
    void writeWord(unsigned route, unsigned p, unsigned space, unsigned off, uint32_t value) {
        if (space == TB_CFG_SWITCH) {
            if (route == legacyRoute && off == 0x31) {
                auto &events = reg(route, p, space, off);
                assert(value == (events & ~0x78U));
                events = value;
                return;
            }
            if (route == legacyRoute && off == 0x34) {
                if ((value & 2) || !(value & 16)) legacyClock = legacyCommand = 0;
                if ((value & 0x13) == 0x11 && !(legacyCtl & 1)) {
                    if (legacyClock < 24) legacyCommand = (legacyCommand << 1) | ((value >> 2) & 1);
                    else {
                        assert(legacyCommand >> 16 == 3);
                        unsigned bit = legacyClock - 24;
                        auto byte = rom[route].at((legacyCommand & 0xffff) + bit / 8);
                        value = (value & ~8U) | (((byte >> (7 - bit % 8)) & 1U) << 3);
                    }
                    ++legacyClock;
                }
                legacyCtl = value;
                return;
            }
            if (off == ROUTER_CS_25) metadata[route] = value;
            else {
                assert(off == ROUTER_CS_26 && value == (ROUTER_CS_26_OV | USB4_SWITCH_OP_DROM_READ));
                operations[route] = USB4_SWITCH_OP_DROM_READ;
            }
        } else if (space == TB_CFG_PORT && off == ADP_CS_5) {
            auto &cs5 = reg(route, p, space, off);
            assert(value == (cs5 & ~ADP_CS_5_DHP));
            cs5 = value;
        } else {
            assert(!route && p == 7 && space == TB_CFG_PORT && off == 0x12);
            auto &cs2 = reg(route, p, space, off);
            assert(((value ^ cs2) & ~ADP_USB3_CS_2_CMR) == 0);
            cs2 = value;
            auto &usage = reg(route, p, space, 0x11);
            usage = (usage & ~ADP_USB3_CS_1_HCA) | (holdUsbHca ? 0U : value & ADP_USB3_CS_2_CMR);
        }
    }
    void reply(uint64_t route, unsigned p, tb_cfg_space space, unsigned offset, unsigned count, bool write = false, bool programming = false) {
        assert(!childGone || !route);
        auto tx = nhi.transmit(write ? 2 : 1);
        auto original = tx;
        checksum(tx);
        assert(tx == original && tx.size() == (write ? 16 + 4 * count : 16));
        unsigned addr = word(tx.data() + 8);
        unsigned r = word(tx.data() + 4), selector = (addr >> 19) & 63;
        assert(!word(tx.data()) && r == route && selector == p && ((addr >> 25) & 3) == space);
        assert((addr & 8191) == offset && ((addr >> 13) & 63) == count);
        tx[0] = 0x80;
        bool unsupported = space == TB_CFG_PORT && r == missingRoute && selector == missingAdapter;
        // A fresh legacy switch exposes its TMU rate after CS1..4 enable it.
        if (!write && r == legacyRoute && space == TB_CFG_SWITCH && offset == 0x43 &&
            !(reg(r, 0, 2, 3) & (1U << 31))) unsupported = true;
        if (refuseAux && programming && r == 3 && p == 1 && space == TB_CFG_HOPS &&
            (word(tx.data()+12) >> 31) && ((word(tx.data()+12) & 0x7ff) == 8)) {
            unsupported = true;
            refuseAux = false;
        }
        if (refuseRelease && programming && !r && space == TB_CFG_SWITCH &&
            offset == ROUTER_CS_26 && word(tx.data()+12) == (ROUTER_CS_26_OV | USB4_SWITCH_OP_DEALLOC_DP_RESOURCE)) {
            unsupported = true;
            refuseRelease = false;
        }
        if (programming && !r && p == 3 && space == TB_CFG_PORT && offset == 0x11) {
            ++parentPhyWrites;
            if (refuseParentClx && (word(tx.data()+12) & LANE_ADP_CS_1_CL1_ENABLE)) {
                refuseParentClx = false;
                unsupported = true;
            }
        }
        if (!write && r && space == TB_CFG_SWITCH && offset == 0x58) ++timePostReads;
        if (unsupported) {
            put(tx.data() + 8, (p << 8) | 2);
        } else {
            if (programming) {
                for (unsigned i = 0; i < count; ++i) {
                    uint32_t value = word(tx.data()+12+i*4);
                    auto &cs = reg(r, p, space, offset+i);
                    // The capability header is read-only, including on a PE=0 write.
                    if (space == TB_CFG_PORT && offset+i == 0x10) value = (value & ~0xffffU) | (cs & 0xffffU);
                    cs = value;
                }
                if (holdUsbDownHop && !r && p == 7 && space == TB_CFG_HOPS && offset == 16)
                    reg(r, p, space, offset) |= 1U << 31;
                if (space == TB_CFG_PORT && offset == 0x10 &&
                    (reg(r, p, 1, 2) & 0xffff00U) == 0x200100U) {
                    bool enable = word(tx.data()+12) & ADP_USB3_CS_0_PE;
                    assert(word(tx.data()+12) & ADP_USB3_CS_0_V);
                    usbEnables.emplace_back(r, enable);
                    if (!r && !enable && holdUsbDownPe) reg(r, p, space, offset) |= ADP_USB3_CS_0_PE;
                    if (r && ignoreUsbPe) reg(r, p, space, offset) &= ~ADP_USB3_CS_0_PE;
                    if (r && enable && unplugOnUsbPe) {
                        childGone = true;
                        reg(0, 3, 1, 0x11) = 7U << 26;
                        event(0, 3, true);
                    }
                }
                if (space == TB_CFG_PORT && offset == 0x10 &&
                    ((reg(r, p, 1, 2) & 0xffff00U) == 0x100100U)) {
                    bool enable = (word(tx.data()+12) & ADP_PCIE_CS_0_PE) != 0;
                    pciEnables.emplace_back(r, enable);
                    if (enable && r && unplugOnPciUp) {
                        unplugOnPciUp = false;
                        childGone = true;
                        reg(0, 3, 1, 0x11) = 7U << 26;
                        event(0, 3, true);
                    }
                }
                if (r && space == TB_CFG_SWITCH && offset == 0x30 + TB_PLUG_EVENTS_PCIE_WR_DATA)
                    bridgeData.push_back(word(tx.data()+12));
                if (r && space == TB_CFG_SWITCH && offset == 0x30 + TB_PLUG_EVENTS_PCIE_CMD) {
                    bridgeCommands.push_back(word(tx.data()+12));
                    reg(r, p, space, offset) = bridgeTimeout ? TB_PLUG_EVENTS_PCIE_CMD_TIMEOUT : 0;
                }
                if (!r && p == 3 && space == TB_CFG_PORT && offset == 0x11 &&
                    (reg(r, p, space, offset) & (1U << 15))) {
                    for (unsigned router : {0U, 3U}) {
                        for (unsigned lane : {0U, 1U}) {
                            auto &phy = reg(router, (router ? 1 : 3) + lane, 1, 0x11);
                            assert((phy & 0x30) == 0x30);
                            phy = (phy & ~(63U << 20)) | (2U << 20);
                        }
                    }
                    bonded = true;
                }
                if (r && space == TB_CFG_SWITCH && offset == 0x59 && !reg(r, p, space, offset)) {
                    assert(reg(r, 0, 2, 0x40) & (1U << 27));
                    assert(reg(r, 0, 2, 0x56) == 0xabcd1234 && reg(r, 0, 2, 0x57) == 0x567889ab);
                    assert(reg(r, 0, 2, 0x58) == 1);
                    if (!holdTimePost) reg(r, 0, 2, 0x58) = 0;
                    timePosted = true;
                }
                if (display && space == TB_CFG_PORT && offset == 0x16 &&
                    (reg(r, p, 1, 2) & 0xffffff) == TB_TYPE_DP_HDMI_OUT)
                    reg(r, p, space, offset) &= ~DP_STATUS_CTRL_CMHS;
                if (display && space == TB_CFG_HOPS && (word(tx.data()+12) >> 31))
                    displayHopWrites.emplace_back(r, p, space, offset);
                if (display && space == TB_CFG_SWITCH && offset == 26) {
                    unsigned op = word(tx.data()+12) & 0xffff;
                    operations[r] = op;
                    if (op == USB4_SWITCH_OP_BUFFER_ALLOC) {
                        if (bufferTableError) operations[r] |= 1U << 24;
                        else if (!bufferTable) operations[r] |= ROUTER_CS_26_ONS;
                    } else {
                        unsigned adapter = reg(0, 0, 2, 25);
                        assert(!r && (adapter == 6 || adapter == 7));
                        if (opUnsupported) operations[r] |= ROUTER_CS_26_ONS;
                        else if (op == USB4_SWITCH_OP_QUERY_DP_RESOURCE && (dpBusy || dpAllocated))
                            operations[r] |= 1U << 24;
                        else if (op == USB4_SWITCH_OP_ALLOC_DP_RESOURCE) {
                            if (dpBusy || dpAllocated) operations[r] |= 1U << 24;
                            else {
                                dpAllocated = true;
                                dpOwner = adapter;
                                ++displayAllocations;
                                if (unplugOnAlloc) {
                                    unplugOnAlloc = false;
                                    childGone = true;
                                    reg(0, 3, 1, 0x11) = 7U << 26;
                                    event(0, 3, true);
                                }
                            }
                        } else if (op == USB4_SWITCH_OP_DEALLOC_DP_RESOURCE) {
                            assert(!dpAllocated || dpOwner == adapter);
                            dpAllocated = false;
                            dpReleased = true;
                        }
                    }
                } else if (!r && space == TB_CFG_SWITCH && offset == 26) {
                    assert(word(tx.data()+12) == 0x80000012 && reg(0, 0, 2, 25) == 6);
                    assert(!(reg(0, 6, 0, 18) >> 31));
                    operations[0] = 0x12;
                    dpReleased = true;
                }
                if (r && space == TB_CFG_SWITCH && offset == 1) {
                    assert(count == 4);
                    ++enumerations;
                    if (duringHeader) {
                        duringHeader = false;
                        assert(nhi.ctl.result == Result::Waiting);
                        event(0, injectedPort, false);
                        assert(nhi.ctl.result == Result::Waiting);
                    }
                }
                if (unplugOnParentTime && !r && p == 3 && space == TB_CFG_PORT && offset == 0x38 &&
                    (reg(r, p, space, offset) & TMU_ADP_CS_8_EUDM)) {
                    unplugOnParentTime = false;
                    auto &phy = reg(0, 3, 1, 0x11);
                    phy = (phy & BootFabric::ClxStates) | (7U << 26);
                    childGone = true;
                    event(0, 3, true);
                }
                if (r && space == TB_CFG_SWITCH && offset == 5) {
                    if (reg(r, p, space, 5) >> 31) {
                        assert(reg(r, p, space, 6) & (1U << 24));
                        unsigned parent = r > 255 ? r & 255 : 0;
                        unsigned lane = parent ? r >> 8 : r;
                        assert(reg(parent, lane, 1, 0x2b) & 8);
                        assert(reg(r, 1, 1, 0x2b) & 8);
                        if (awaitingDisplayReturn) {
                            assert(timePosted && !reg(r, 0, 2, 0x58));
                            assert(!(reg(r, 0, 2, 0x40) & TMU_RTR_CS_0_TD));
                        }
                        crReads[r] = 2;
                    } else rrReads[r] = 2;
                }
            } else if (write) writeWord(r, p, space, offset, word(tx.data()+12));
            tx.resize(write ? 16 : 16 + count * 4);
            put(tx.data() + 8, (addr & ~(63U << 19)) | (ingress(r) << 19));
            for (unsigned i = 0; !write && i < count; ++i)
                put(tx.data() + 12 + i*4, readWord(r, selector, space, offset+i));
        }
        if (loseUsbQuotaReplies && programming && !r && p == 7 && space == TB_CFG_PORT && offset == 0x12) {
            --loseUsbQuotaReplies;
            nhi.irq();
            return;
        }
        if (losePciDownReplies && programming && !r && p == 8 && space == TB_CFG_PORT &&
            offset == 0x10 && (reg(r, p, space, offset) & ADP_PCIE_CS_0_PE)) {
            --losePciDownReplies;
            nhi.irq();
            return;
        }
        if (dropAuxReplies && programming && r == 3 && p == 1 && space == TB_CFG_HOPS &&
            (reg(r, p, space, offset) >> 31) && (reg(r, p, space, offset) & 0x7ff) == 8) {
            --dropAuxReplies;
            nhi.irq();
            return;
        }
        if (dropAllocReplies && programming && !r && space == TB_CFG_SWITCH && offset == ROUTER_CS_26 &&
            reg(r, p, space, offset) == (ROUTER_CS_26_OV | USB4_SWITCH_OP_ALLOC_DP_RESOURCE)) {
            --dropAllocReplies;
            nhi.irq();
            return;
        }
        if (programming && r && space == TB_CFG_SWITCH && offset == ROUTER_CS_1 && dropHeaderReplies) {
            --dropHeaderReplies;
            nhi.irq();
            return;
        }
        checksum(tx);
        nhi.deliver(tx, unsupported ? 3 : write ? 2 : 1);
        nhi.irq();
    }
    bool adopt(BootFabric &f) {
        if (!nhi.ctl.running) assert(takeControlRings(nhi) == Handover::Ready);
        epoch = nhi.ctl.attachmentChanges;
        uint32_t header[5];
        if (nhi.ctl.rootRead && nhi.ctl.result == Result::Waiting) {
            assert(interruptsEnabled);
            reply(0, 0, TB_CFG_SWITCH, 0, 5);
        } else (*this)(0, 0, TB_CFG_SWITCH, 0, 5, header);
        assert(nhi.ctl.rootReady());
        return f.adopt(*this, nhi.ctl.root, nhi.ctl.port);
    }
};

// DOCM only issues CHCM when the boot mode differs. Model its disruptive
// effect on the trained path so a query/commit across the wrong mode fails
// the handover test even if the later config walker itself is read-only.
struct Platform {
    unsigned setup, calls = 0, switches = 0;
    bool lit = true;
    FabricDevice *fabric = nullptr;
    bool support(uint32_t &mask) { mask = 0; return true; }
    OscReply call(bool usb, bool query, uint32_t mask) {
        ++calls;
        if (!usb && !query && (setup & 7) != 1) {
            ++switches;
            lit = false;
            if (fabric) fabric->reg(0, 6, TB_CFG_PORT, 0x10) &= ~(ADP_DP_CS_0_AE | ADP_DP_CS_0_VE);
        }
        OscReply reply {};
        reply.valid = true;
        reply.data[0] = unsigned(query);
        reply.data[usb ? 2 : 1] = mask;
        return reply;
    }
};

void bootPaths() {
    FabricDevice d;
    BootFabric f;
    Platform platform {0xa1};
    Osc ownership;
    platform.fabric = &d;
    BootTakeover takeover;
    assert(takeover.begin());
    takeover.arm();
    auto prepare = [&] { return isolateForPreparation(d.nhi, true, nullptr) ? Handover::Ready : Handover::DmaBusy; };
    auto grant = [&] {
        assert(!d.nhi.ctl.running && !d.nhi.txDoorbells && !d.nhi.rxDoorbells);
        return ownership.negotiate(platform, [&] { return mayNegotiate(true, false, platform.setup); }) ?
            Handover::Ready : Handover::Failed;
    };
    auto start = [&] { assert(takeover.granted && platform.calls == 4); return d.start(); };
    d.nhi.csr[REG_RX_OPTIONS_BASE/4] = RING_FLAG_ENABLE;
    assert(takeover.run(true, prepare, grant, start, [] { return true; }) == Handover::Ready);
    assert(platform.lit && !platform.switches && platform.calls == 4);
    const auto before = d.config;
    d.missingRoute = 3;
    d.missingAdapter = 4; // fused-off port returns INVALID_CONFIG_SPACE
    assert(d.adopt(f));
    assert(f.routerCount == 2 && f.tunnelCount == 2 && f.hopCount == 10);
    const auto &dp = f.tunnels[0];
    const auto &pci = f.tunnels[1];
    assert(dp.dp && dp.src == 6 && dp.dst == 64 + 5 && dp.paths == 3);
    assert(!pci.dp && pci.src == 8 && pci.dst == 64 + 8 && pci.paths == 2);
    for (unsigned j = 0; j < dp.paths; ++j) assert(dp.path[j].count == 2);
    for (unsigned j = 0; j < pci.paths; ++j) assert(pci.path[j].count == 2);
    for (unsigned id : {16U, 17U, 18U}) {
        assert(f.reserved(3, id, false) && f.reserved(65, id, true));
        assert(!f.reserved(3, id, true));
    }
    for (unsigned id : {19U, 20U}) {
        assert(f.reserved(65, id, false) && f.reserved(3, id, true));
    }
    assert(d.nhi.ctl.unclassifiedWrites == 0 && d.nhi.ctl.nonRootTx > 0 && d.config == before);
}

void disconnectedDuringAdoption() {
    FabricDevice d;
    BootFabric f;
    // Firmware left the PCIe endpoints enabled while the last return hop was
    // deactivated. Even the already-discovered DP tunnel must stay running.
    d.reg(0, 3, 0, 40) &= 0x7fffffff;
    const auto before = d.config;
    assert(!d.adopt(f) && !f.hopCount && !f.tunnelCount);
    assert(!f.reserved(65, 16, true) && d.config == before && !d.nhi.ctl.unclassifiedWrites);
}

void sinkLostHpd() {
    FabricDevice d;
    BootFabric f;
    d.reg(3, 5, 1, 0x12) = 0;
    assert(!d.adopt(f) && !f.tunnelCount && !f.hopCount && !d.nhi.ctl.unclassifiedWrites);
}

void deferredModeChange() {
    // A firmware USB3 tunnel uses a USB4 link even with no PCIe child or HPD.
    // Setup 0xa0 would send CHCM, so the gate must defer the first _OSC.
    Platform platform {0xa0};
    Osc ownership;
    uint32_t port0 = 0x80000340;
    const uint32_t port1 = 0x800000e8;
    const auto eligible = [&] {
        return mayNegotiate(true, idlePort(port0) && idlePort(port1), platform.setup);
    };
    assert(!ownership.negotiate(platform, eligible) && !platform.calls && platform.lit);
    // Surface ioreg iom-port-status-now with the iPad and Realtek LAN at
    // 480 Mb/s on PCH xHCI: the two enabled TRPs are down, with no children.
    port0 = 0x80000928;
    assert(ownership.negotiate(platform, eligible) && platform.calls == 4 && platform.switches == 1);
    assert(ownership.platformQuery.valid && (ownership.platform & NativeUsb4) && (ownership.protocols & Dp));
    assert(!mayNegotiate(true, false, 0xa1, true));
    assert(!mayNegotiate(false, false, 0xa1));
    assert(!mayNegotiate(false, true, 0xa0));
    assert(mayNegotiate(true, true, 0xa0));
}
// The same DP OUT can disconnect and reconnect before a subsequent port
// read. Exercise both routed ACKs and the cumulative boot-edge evidence.
void transientUnplug() {
    FabricDevice d;
    BootFabric f;
    assert(takeControlRings(d.nhi) == Handover::Ready);
    d.nhi.ctl.bootUnplugs.armed = true;
    for (unsigned unplug : {1U, 0U}) {
        std::vector<uint8_t> event(16);
        put(event.data(), 0x80000000);
        put(event.data() + 4, 3);
        put(event.data() + 8, (unplug << 31) | 5);
        checksum(event);
        d.nhi.deliver(event, 5);
        d.nhi.irq();
        auto ack = d.nhi.transmit(3);
        assert(word(ack.data() + 4) == 3 && word(ack.data() + 8) == ((2U + unplug) << 30 | 5 << 8 | 7));
        d.nhi.irq();
    }
    assert(d.adopt(f));
    unsigned count = 0;
    assert(f.dpUnplugs(d.nhi.ctl.bootUnplugs, count) && count == 1);
    assert(!d.nhi.ctl.changedPorts && !d.nhi.ctl.unpluggedPorts && d.nhi.ctl.attachmentChanges == 2);
}

void conflictingHop() {
    FabricDevice d;
    BootFabric f;
    // Two active sources claim the same outgoing lane ID. Firmware can
    // leave an incomplete old path behind when the downstream device changes.
    d.forward(8, 8, 17, 8);
    // AUX's forward hop still leads to the DP OUT, provoking the conflict
    // at the shared egress reservation before PCIe endpoint validation.
    d.hop(3, 1, 17, 5, 8);
    assert(!d.adopt(f) && !f.hopCount && !f.tunnelCount && !d.nhi.ctl.unclassifiedWrites);
}
// A valid read reply may be queued next to the parent's unplug event.
// Do not apply that reply to the replacement attachment.
void attachmentChangedDuringRead() {
    FabricDevice d;
    BootFabric f;
    d.detachDuringWalk = true;
    assert(!d.adopt(f) && !f.hopCount && !f.tunnelCount && !d.nhi.ctl.unclassifiedWrites);
    assert(d.nhi.ctl.attachmentChanges == 1 && d.nhi.ctl.unpluggedPorts == 8);
    assert(d.nhi.transmit(3).size() == 16);
}
// Firmware can leave DHP set with a trained link, or return CONNECTING
// while the PHY is entering CL0. Arm and settle before publishing HopIDs.
void armAndSettle() {
    FabricDevice d;
    BootFabric f;
    d.reg(0, 3, TB_CFG_PORT, ADP_CS_5) |= ADP_CS_5_DHP;
    d.reg(3, 0, TB_CFG_SWITCH, 1) &= ~(63U << 8); // stale upstream-port header
    d.connectingReads = 1;
    assert(d.adopt(f) && d.delays == 1 && !d.connectingReads);
    assert(!(d.reg(0, 3, TB_CFG_PORT, ADP_CS_5) & ADP_CS_5_DHP));
    assert(f.tunnelCount == 2 && f.routers[1].up == 1);
    assert(f.port(3).width == 2 && f.port(3).speed == 4 && f.port(4).remote == 66);
    d.connectingReads = 11;
    assert(!d.adopt(f) && d.connectingReads == 1 && d.delays == 10 && !f.hopCount);
}

// An inherited data ring blocks isolation before the grant. A busy RX0
// disable readback fails after it. Unplug retries both paths and preserves
// the original grant and firmware DMA base across the latter deferral.
void inheritedDma() {
    for (bool afterGrant : {false, true}) {
        FabricDevice d;
        Osc osc;
        Platform platform {0xa1};
        BootTakeover takeover;
        bool live = true;
        auto &n = d.nhi;
        n.csr[REG_RX_RING_BASE/4] = 0x1000;
        n.csr[REG_RX_OPTIONS_BASE/4] = RING_FLAG_ENABLE;
        n.inheritedRxBusy = afterGrant;
        if (!afterGrant) n.csr[(REG_TX_OPTIONS_BASE+32)/4] = RING_FLAG_ENABLE;
        auto attempt = [&] {
            assert(takeover.begin());
            takeover.arm();
            auto allowed = [&] { return mayNegotiate(true, !live, platform.setup, takeover.everDeferred); };
            auto prepare = [&] { return isolateForPreparation(n, true, nullptr) ? Handover::Ready : Handover::DmaBusy; };
            auto grant = [&] { return osc.negotiate(platform, allowed) ? Handover::Ready : Handover::Failed; };
            auto start = [&] { assert(takeover.granted); return d.start(); };
            return takeover.run(allowed(), prepare, grant, start, [&] { return live; });
        };
        assert(attempt() == Handover::Deferred);
        assert(takeover.pending() && takeover.everDeferred);
        assert(attempt() == Handover::Deferred);
        assert(platform.lit && !n.ctl.running && platform.calls == (afterGrant ? 4 : 0));
        assert(n.csr[REG_RX_RING_BASE/4] == 0x1000 && !n.rxDoorbells);
        live = false;
        n.inheritedRxBusy = false;
        n.csr[(REG_TX_OPTIONS_BASE+32)/4] = 0;
        assert(attempt() == Handover::Ready && n.ctl.running && platform.calls == 4);
        assert(n.ctl.rootRead && !takeover.pending() && !takeover.begin());
    }
}

// USB3 and DP can both consume bandwidth on the same bonded link.
// Discovery reserves the ungranted USB3 protocol and reads the DP request.
void bandwidthAndCredits() {
    FabricDevice d;
    BootFabric f;
    for (unsigned r : {0U, 3U}) {
        d.reg(r, 7, 1, 1) = 0x10;
        d.reg(r, 7, 1, 2) = r ? TB_TYPE_USB3_UP : TB_TYPE_USB3_DOWN;
        d.reg(r, 7, 1, 0x10) = ADP_USB3_CS_0_PE | 0x400;
    }
    d.reg(0, 7, 1, 0x12) = (7 << 12) | 5;
    d.reg(0, 7, 1, 0x13) = 3;
    d.reg(0, 6, 1, 0x14) = DP_COMMON_CAP_BW_MODE;
    d.reg(0, 6, 1, 0x18) = ADP_DP_CS_8_DPME | ADP_DP_CS_8_DR | 24;
    d.reg(0, 6, 1, 0x12) = (3 << 13) | (1 << 11);
    d.reg(0, 6, 1, 0x16) = 20 << 24;
    d.forward(7, 8, 21, 7);
    d.reverse(7, 22, 7);
    assert(d.adopt(f) && f.tunnelCount == 3 && f.hopCount == 14);
    assert(f.reserved(3, 21, false) && f.reserved(65, 22, false));
    const auto &dp = f.tunnels[0], &usb = f.tunnels[1];
    assert(dp.group == 3 && dp.dpMbps == 10000 && dp.dpRequest && dp.requestedMbps == 12000);
    assert(usb.usb3 && usb.paths == 2 && usb.usbUp == 5 && usb.usbDown == 7 && usb.usbScale == 3);
    assert(!(d.reg(0, 7, 1, 0x12) & ADP_USB3_CS_2_CMR));
    assert(f.port(3).nfc == 12 && f.port(65).buffers == 64 && f.routers[1].bootPcie);
    // Allocation mode can be set before DPRX finishes and still report
    // zero allocated bandwidth. The fixed remote cap owns the link budget.
    d.reg(0, 6, 1, 0x15) = 0x2300;
    d.reg(0, 6, 1, 0x16) = 0;
    d.reg(0, 6, 1, 0x17) = 0;
    assert(d.adopt(f) && f.tunnels[0].dpMbps == 25920 && f.tunnels[0].dpRequest);
    d.nhi.ctl.bandwidthEvents.armed = true;
    std::vector<uint8_t> event(16);
    put(event.data(), 0x80000000);
    put(event.data()+8, (6 << 8) | TB_CFG_ERROR_DP_BW);
    checksum(event);
    d.nhi.deliver(event, TB_CFG_PKG_ERROR);
    d.nhi.irq();
    assert(d.nhi.transmit(TB_CFG_PKG_NOTIFY_ACK).size() == 12);
    const auto &pending = d.nhi.ctl.bandwidthEvents;
    assert(pending.used == 1 && pending.entries[0].route == 0 && pending.entries[0].port == 6);
    f.recoverGroups(pending);
    assert(f.tunnels[0].bwNotifications == 1 && f.tunnels[0].group == 3);
}

// A second, legacy router exposes a serial EEPROM. Its disabled port has
// no readable config space. Its presence must preserve the XDR inventory.
void legacySibling() {
    FabricDevice d;
    BootFabric f;
    d.legacyRoute = 5;
    for (unsigned off = 0; off <= 0x18; ++off)
        d.reg(0, 5, 1, off) = d.readWord(0, 3, 1, off);
    d.reg(5, 0, 2, 1) = (4 << 14) | 0x30;
    d.reg(5, 0, 2, 2) = 5;
    d.reg(5, 0, 2, 3) = 1U << 31;
    d.reg(5, 0, 2, 0x30) = 0x0d010540; // PLUG_EVENTS -> TMU
    d.reg(5, 0, 2, 0x31) = 0x7c;
    d.reg(5, 0, 2, 0x40) = 0x300;
    d.reg(5, 0, 2, 0x43) = 16U << 16;
    for (unsigned p : {1U, 2U}) {
        d.reg(5, p, 1, 1) = 0x10;
        d.reg(5, p, 1, 2) = TB_TYPE_PORT;
        d.reg(5, p, 1, 0x10) = 0x100;
        d.reg(5, p, 1, 0x11) = 0x08240030;
    }
    auto &rom = d.rom[5];
    rom.resize(40);
    rom[0] = 219; // CRC8 of the following eight zero UID bytes
    rom[13] = 1;
    rom[14] = 27;
    rom[22] = rom[30] = 8;
    rom[23] = 0x81; rom[24] = 0x80; rom[25] = 2;
    rom[31] = 0x82; rom[32] = 0x90; rom[33] = 1;
    rom[38] = 2; rom[39] = 0xc4;
    uint32_t crc = crc32c(rom.data()+13, 27);
    memcpy(rom.data()+9, &crc, 4);
    assert(d.adopt(f) && f.tunnelCount == 2 && f.routerCount == 3);
    assert(!f.routers[2].usb4 && f.routers[2].tmuInterval == 16);
    assert(f.routers[2].ports[4].disabled && f.routers[2].ports[1].remote == 5);
    assert((d.legacyCtl & 0x12) == 2 && d.reg(5, 0, 2, 0x31) == 4);
    // A missed unplug can leave the PHY up by the time it is sampled.
    // Protect the replacement Titan Ridge's adapter and hop registers.
    BootFabric::Changes changes {};
    changes.previous = &f;
    assert(changes.markDepartures(d) && !changes.gone);
    rom[8] = 1;
    rom[0] ^= 7; // CRC8 delta for the final UID byte changing by one bit.
    assert(changes.markDepartures(d) && changes.gone == (1U << 2));
}

// A duplicate plug and connector notification precede the first scan.
// A later DP unplug changes provenance only for paths crossing that port.
void bootAncestry() {
    FabricDevice d;
    BootFabric f;
    BootOrigins origins;
    auto &n = d.nhi;
    assert(takeControlRings(n) == Handover::Ready);
    n.ctl.departures.armed = true;
    auto event = [&](unsigned type, unsigned field, unsigned ack) {
        std::vector<uint8_t> bytes(16);
        put(bytes.data(), 0x80000000);
        put(bytes.data()+4, 3);
        put(bytes.data()+8, field);
        checksum(bytes);
        n.deliver(bytes, type); n.irq(); n.transmit(ack); n.irq();
    };
    event(3, (5 << 8) | TB_CFG_ERROR_DP_CON_CHANGE, 4);
    event(5, 1, 3);
    assert(d.adopt(f));
    origins.classify(f, n.ctl.departures, true);
    assert(f.tunnels[0].boot && f.tunnels[1].boot);
    event(5, (1U << 31) | 5, 3);
    assert(d.adopt(f));
    origins.classify(f, n.ctl.departures, true);
    assert(!f.tunnels[0].boot && f.tunnels[1].boot);
}
// A plug IRQ wakes the waiter before the delayed config completion. The
// old worker must retain the request slot until the reply has retired.
void delayedReply() {
    FabricDevice d;
    auto &n = d.nhi;
    assert(takeControlRings(n) == Handover::Ready);
    uint32_t data = 0;
    unsigned wakes = 0;
    auto stale = readBootConfig(n, 0, 3, 5, TB_CFG_PORT, 2, 1, &data, [&] {
        return finishBootRequest(n.ctl, [&] { return n.ctl.running; }, [&] {
            if (++wakes == 1) {
                std::vector<uint8_t> event(16);
                put(event.data(), 0x80000000);
                put(event.data()+8, 3);
                checksum(event); n.deliver(event, 5); n.irq();
            } else {
                assert(wakes == 2);
                d.reply(3, 5, TB_CFG_PORT, 2, 1);
            }
        }, [] { assert(false); return false; });
    });
    assert(stale == ConfigRead::Failed && n.ctl.result == Result::Complete);
    n.transmit(3); n.irq();
    BootFabric f;
    assert(d.adopt(f) && f.tunnelCount == 2);
}
// The device starts with either an empty link or two firmware tunnels.
// Swap candidates at the same commit point as the native discovery worker.
struct HotplugDomain {
    FabricDevice d;
    BootFabric fabric[2] {};
    unsigned active = 0, protocols = Pcie, usbPorts = 0;
    uint64_t cursor = 0;
    unsigned badCrc = 0;
    BootFabric::Changes::Started started {};
    BootOrigins origins {};
    explicit HotplugDomain(bool inherited = false, bool secondConnector = false, bool onlyBootPci = false) {
        if (onlyBootPci) {
            d.reg(0, 6, 1, 0x10) &= ~0xc0000000U;
            d.reg(3, 5, 1, 0x10) &= ~0xc0000000U;
            for (auto &entry : d.config)
                if (std::get<2>(entry.first) == TB_CFG_HOPS) entry.second = 0;
            d.forward(8, 8, 8, 8);
            d.reverse(8, 8, 8);
        }
        if (!inherited) {
            d.reg(0, 3, 1, 0x11) = 7U << 26;
            for (unsigned r : {0U, 3U}) {
                d.reg(r, r ? 5 : 6, 1, 0x10) &= 0x3fffffff;
                d.reg(r, 8, 1, 0x10) &= 0x7fffffff;
            }
            d.reg(3, 0, 2, 2) = d.reg(3, 0, 2, 3) = 0;
            d.reg(3, 0, 2, 1) &= ~((63U << 8) | (7U << 20));
        }
        d.reg(3, 0, 2, 7) = 0x12345678;
        d.reg(3, 0, 2, 8) = 0xabcdef00;
        if (secondConnector) {
            d.addDownstream(0, 5);
            d.reg(0, 5, 1, 0x11) = 7U << 26;
        }
        d.nhi.ctl.departures.armed = true;
        assert(d.adopt(fabric[0]));
        origins.classify(fabric[0], d.nhi.ctl.departures, true);
        d.hotplug = true;
    }
    void plug(unsigned eventPort = 3) {
        d.childGone = false;
        d.reg(0, 3, 1, 0x11) = (2U << 26) | (2U << 20) | (4U << 16);
        d.reg(3, 0, 2, 5) = 1U << 23;
        d.reg(3, 0, 2, 6) = 1U << 18;
        d.event(0, eventPort, false);
    }
    void unplug(unsigned eventPort = 3) {
        d.reg(0, 3, 1, 0x11) = 7U << 26;
        d.childGone = true;
        d.event(0, eventPort, true);
    }
    bool refresh() {
        d.epoch = d.nhi.ctl.attachmentChanges;
        auto &log = d.nhi.ctl.plugs;
        uint64_t end = log.count;
        if (!fabric[1-active].refresh(d, d.nhi.ctl.root, 0, log, cursor, &fabric[active], protocols, started,
                                       false, badCrc != d.nhi.ctl.badCrc, false, usbPorts))
            return false;
        active = 1-active;
        origins.classify(fabric[active], d.nhi.ctl.departures, true);
        cursor = end;
        badCrc = d.nhi.ctl.badCrc;
        started = {};
        return fabric[active].connectDisplay(d, protocols, d.epoch);
    }
};

// Start with a cold, disabled XDR adapter and empty hop tables. The NHI
// double transports every production config request, including teardown.
struct DisplayDomain : HotplugDomain {
    DisplayDomain() {
        protocols |= Dp;
        d.display = true;
        for (auto &entry : d.config)
            if (std::get<2>(entry.first) == TB_CFG_HOPS) entry.second = 0;
        d.reg(0, 6, 1, 0x14) = d.reg(3, 5, 1, 0x14) = 0x2300;
        // A USB4 protocol ingress owns its vendor-defined FC/credit bits.
        d.reg(0, 6, 0, 18) = 4U << 17;
        d.reg(0, 6, 0, 19) = 1U << 24;
        plug();
    }
    BootFabric &live() { return fabric[active]; }
    void empty(bool child) {
        assert(!live().tunnelCount && !live().hopCount && !d.dpAllocated);
        assert(!(d.reg(0, 6, 1, 0x10) & 0xc0000000));
        if (child) {
            assert(!(d.reg(3, 5, 1, 0x10) & 0xc0000000));
            assert((d.reg(3, 1, 1, 4) & 1023) == 12);
        }
        for (auto &entry : d.config) {
            auto &addr = entry.first;
            if ((child || !std::get<0>(addr)) && std::get<2>(addr) == TB_CFG_HOPS &&
                !(std::get<3>(addr) & 1)) assert(!(entry.second >> 31));
        }
    }
};

void createDisplay(bool preferences, bool unsupported) {
    DisplayDomain domain;
    auto &d = domain.d;
    d.bufferTable = preferences;
    d.opUnsupported = unsupported;
    assert(domain.refresh());
    auto &f = domain.live();
    assert(f.tunnelCount == 1 && f.hopCount == 6);
    const auto &t = f.tunnels[0];
    assert(t.created && !t.boot && !t.incomplete && t.dprxDone && t.dpMbps == 25920 && t.paths == 3);
    assert(t.epoch == d.epoch && t.src == 6 && t.dst == 69);
    assert((d.reg(0, 6, 1, 0x10) & d.reg(3, 5, 1, 0x10) & 0xc0000000) == 0xc0000000);
    // The pinned driver builds video, AUX TX and AUX RX from source to
    // destination. In particular, the return path starts on the peer.
    const std::vector<Address> order = {{0, 6, TB_CFG_HOPS, 18}, {3, 1, TB_CFG_HOPS, 16},
                                        {0, 6, TB_CFG_HOPS, 16}, {3, 1, TB_CFG_HOPS, 18},
                                        {3, 5, TB_CFG_HOPS, 16}, {0, 3, TB_CFG_HOPS, 16}};
    assert(d.displayHopWrites == order);
    assert(d.reg(0, 6, 1, 0x15) == 0x2300 && d.reg(3, 5, 1, 0x15) == 0x2300);
    assert((d.reg(3, 1, 1, 4) & 1023) == (preferences ? 30U : 24U));
    for (unsigned n = 0; n < 3; ++n) {
        const auto &path = t.path[n];
        assert(path.count == 2);
        const auto &first = f.hops[path.first], &last = f.hops[path.first+1];
        assert(first.outId == last.inId && first.inId == (n ? 8 : 9) && last.outId == first.inId);
        assert(first.in == (n == 2 ? t.dst : t.src) && last.out == (n == 2 ? t.src : t.dst));
        for (unsigned k = 0; k < path.count; ++k) {
            const auto &h = f.hops[path.first+k];
            auto route = f.routers[h.in >> 6].route;
            unsigned p = h.in & 63;
            auto lo = d.reg(route, p, 0, 2*h.inId), hi = d.reg(route, p, 0, 2*h.inId+1);
            assert((lo >> 31) && (lo & 2047) == h.outId && ((lo >> 11) & 63) == (h.out & 63));
            assert((hi & 15) == 1 && ((hi >> 8) & 7) == (n ? 2U : 1U));
            assert(bool(hi & (1U << 25)) == (n && !k));
            if (k) assert(((lo >> 17) & 127) == (n ? (preferences ? 2U : 1U) : 0U));
        }
    }
    assert((d.reg(0, 6, 0, 18) & (127U << 17)) == (4U << 17) && (d.reg(0, 6, 0, 19) & (1U << 24)));
    // A redundant OUT plug forces a full re-walk before removal.
    unsigned created = t.epoch;
    d.event(3, 5, false);
    assert(domain.refresh() && domain.live().tunnels[0].created && domain.live().tunnels[0].epoch == created);
    assert(d.displayAllocations == (unsupported ? 0U : 1U));
    d.reg(3, 5, 1, 0x12) = 0;
    d.event(3, 5, true);
    assert(domain.refresh());
    domain.empty(true);
}

void displayActivationFault(bool timeout) {
    DisplayDomain domain;
    if (timeout) domain.d.reg(0, 6, 1, 0x17) = 0x2300;
    else domain.d.refuseAux = true;
    assert(!domain.refresh() && domain.d.dpReleased && !domain.d.refuseAux);
    if (timeout) assert(domain.d.clockMs >= 12000);
    domain.empty(true);
}

// The peer accepts the AUX hop write but every config reply is lost.
// Rollback includes that last possibly active hop as well as earlier hops.
void displayLostAuxWriteReply() {
    DisplayDomain domain;
    domain.d.dropAuxReplies = 4;
    assert(!domain.refresh() && !domain.d.dropAuxReplies && domain.d.dpReleased);
    domain.empty(true);
}

// The router executes ALLOC and drops only the write completion. A replay
// would return BUSY and hide the resource the first command acquired.
void displayLostAllocReply() {
    DisplayDomain domain;
    auto &d = domain.d;
    d.dropAllocReplies = 1;
    assert(domain.refresh() && !d.dropAllocReplies && d.nhi.ctl.timeouts == 1);
    assert(domain.live().tunnelCount == 1 && d.dpAllocated && d.displayAllocations == 1);
    d.reg(3, 5, 1, 0x12) = 0;
    d.event(3, 5, true);
    assert(domain.refresh() && d.dpReleased);
    domain.empty(true);
}

// A peer can disappear after the root accepts ALLOC and before it replies.
// Stage-3 teardown must resolve the old root mailbox before reading a new
// inventory, and must never write to the departed peer's route.
void displayUnplugDuringAlloc() {
    DisplayDomain domain;
    auto &d = domain.d;
    d.unplugOnAlloc = true;
    d.dropAllocReplies = 1;
    assert(!domain.refresh() && domain.live().unfinishedTunnel() && d.dpAllocated);
    assert(domain.refresh() && d.dpReleased && d.displayAllocations == 1);
    domain.empty(false);
}

// The first graphics source never completes negotiation. Release it and
// try the second adapter on the same DP OUT, retaining the IN failure
// across re-discovery until the hardware announces that source again.
void displayAlternateReceiver() {
    DisplayDomain domain;
    auto &d = domain.d;
    for (unsigned offset = 0; offset <= 0x18; ++offset)
        d.reg(0, 7, 1, offset) = d.reg(0, 6, 1, offset);
    d.reg(0, 7, 1, 3) = 7 << 20;
    d.reg(0, 6, 1, 0x17) = 0x2300;
    d.event(0, 7, false);
    assert(domain.refresh() && d.clockMs >= 12000 && d.displayAllocations == 2);
    assert(domain.live().tunnels[0].src == 7 && d.dpOwner == 7 && domain.live().port(6).dpUnavailable);
    d.event(3, 5, false);
    assert(domain.refresh() && d.displayAllocations == 2 && domain.live().port(6).dpUnavailable);
    d.event(0, 6, false);
    assert(domain.refresh() && !domain.live().port(6).dpUnavailable);
}

// A completed BUFFER_ALLOC error selects fixed credits just as an
// unsupported operation does. Transient config failures still abort.
void displayBufferTableError() {
    DisplayDomain domain;
    auto &d = domain.d;
    d.bufferTableError = true;
    assert(domain.refresh() && (d.reg(3, 1, 1, 4) & 1023) == 24);
}

void noFreeDisplaySource() {
    DisplayDomain domain;
    domain.d.dpBusy = true;
    assert(domain.refresh() && !domain.d.displayAllocations && !domain.d.dpReleased);
    domain.empty(true);
}

void cancelDisplayDuringDprx() {
    DisplayDomain domain;
    domain.d.reg(0, 6, 1, 0x17) = 0x2300;
    domain.d.unplugDuringDprx = true;
    assert(!domain.refresh() && domain.live().unfinishedTunnel());
    assert(domain.refresh() && domain.d.dpReleased);
    domain.empty(false);
}

// The same cable already carries a boot PCIe client. Its ID 8 is occupied
// on the link in both directions when the display asserts HPD.
void displaySharesBootPci() {
    HotplugDomain domain(true, false, true);
    auto &d = domain.d;
    d.display = true;
    d.reg(0, 6, 1, 0x14) = d.reg(3, 5, 1, 0x14) = 0x2300;
    std::map<Address, uint32_t> boot;
    for (auto &entry : d.config)
        if (std::get<2>(entry.first) == TB_CFG_HOPS && entry.second) boot.insert(entry);
    assert(boot.size() == 4 && domain.fabric[0].tunnelCount == 1 && domain.fabric[0].tunnels[0].boot);
    domain.protocols |= Dp;
    d.event(3, 5, false);
    assert(domain.refresh());
    auto &f = domain.fabric[domain.active];
    assert(f.tunnelCount == 2 && f.hopCount == 10 && f.tunnels[0].boot && f.tunnels[1].created);
    for (auto &entry : boot) assert(d.config.at(entry.first) == entry.second);
    d.reg(3, 5, 1, 0x12) = 0;
    d.event(3, 5, true);
    assert(domain.refresh());
    auto &after = domain.fabric[domain.active];
    assert(after.tunnelCount == 1 && after.tunnels[0].boot && after.hopCount == 4);
    for (auto &entry : boot) assert(d.config.at(entry.first) == entry.second);
}

// A live boot DP tunnel consumes link bandwidth and owns its endpoints.
// Its pending bandwidth request also blocks writes to the shared domain.
void displayPreservesBootDp() {
    HotplugDomain domain(true);
    auto &d = domain.d;
    d.display = true;
    std::map<Address, uint32_t> bootHops;
    for (const auto &entry : d.config)
        if (std::get<2>(entry.first) == TB_CFG_HOPS && entry.second) bootHops.insert(entry);
    for (unsigned offset = 0; offset <= 0x18; ++offset) {
        d.reg(0, 7, 1, offset) = d.reg(0, 6, 1, offset);
        d.reg(3, 7, 1, offset) = d.reg(3, 5, 1, offset);
    }
    d.reg(0, 7, 1, 3) = d.reg(3, 7, 1, 3) = 7 << 20;
    d.reg(0, 7, 1, 0x10) &= ~0xc0000000U;
    d.reg(3, 7, 1, 0x10) &= ~0xc0000000U;
    d.reg(0, 7, 1, 0x14) = d.reg(3, 7, 1, 0x14) = 0x2300;
    d.reg(0, 7, 1, 0x17) = 0x80002100;
    d.reg(0, 6, 1, 0x14) = DP_COMMON_CAP_BW_MODE;
    d.reg(0, 6, 1, 0x12) = ADP_DP_CS_2_CMMS;
    d.reg(0, 6, 1, 0x16) = 104U << 24; // 26,000 Mb/s at 250 Mb/s granularity.
    d.reg(0, 6, 1, 0x18) = ADP_DP_CS_8_DPME | ADP_DP_CS_8_DR;
    domain.protocols |= Dp;
    d.event(3, 7, false);
    assert(domain.refresh() && d.displayAllocations == 0 && d.displayHopWrites.empty());
    d.reg(0, 6, 1, 0x18) = ADP_DP_CS_8_DPME;
    d.event(3, 7, false);
    assert(domain.refresh() && d.displayAllocations == 1 && d.dpOwner == 7);
    auto &f = domain.fabric[domain.active];
    assert(f.tunnelCount == 3 && f.tunnels[0].boot && f.tunnels[0].bandwidthMode);
    assert(d.reg(0, 7, 1, 0x15) == 0x2100 && d.reg(0, 6, 1, 0x12) == ADP_DP_CS_2_CMMS);
    assert(!d.dpReleased && (d.reg(0, 6, 1, 0x10) & d.reg(3, 5, 1, 0x10) & 0xc0000000) == 0xc0000000);
    for (const auto &entry : bootHops) assert(d.config.at(entry.first) == entry.second);
}

// A configured router can be present before the first RX plug event.
// Positive HPD on its unused OUT is enough after inventory commits.
void displayBeforePlugEvent() {
    HotplugDomain domain(true, false, true);
    auto &d = domain.d;
    d.display = true;
    d.reg(0, 6, 1, 0x14) = d.reg(3, 5, 1, 0x14) = 0x2300;
    assert(!d.nhi.ctl.plugs.count);
    assert(domain.fabric[0].connectDisplay(d, Dp, 0) && d.displayAllocations == 1);
}

// HPD rises again after the old paths drain but before the router accepts
// DEALLOC. Retrying the original receipt must return its NFC credits once.
void displayReplugDuringRelease() {
    DisplayDomain domain;
    auto &d = domain.d;
    assert(domain.refresh());
    auto epoch = domain.live().tunnels[0].epoch;
    d.reg(3, 5, 1, 0x12) = 0;
    d.event(3, 5, true);
    d.refuseRelease = true;
    assert(!domain.refresh() && domain.live().unfinishedTunnel() && d.dpAllocated);
    d.reg(3, 5, 1, 0x12) = 0x40;
    d.event(3, 5, false);
    assert(domain.refresh() && d.displayAllocations == 2 && d.dpReleased);
    assert(domain.live().tunnelCount == 1 && domain.live().tunnels[0].epoch > epoch);
    assert((d.reg(3, 1, 1, 4) & 1023) == 24);
}

// A DP OUT can report both edges on an attached router before reconciliation.
// The old path has to release its resource even though HPD already reads high.
void displayCoalescedReplug() {
    DisplayDomain domain;
    auto &d = domain.d;
    assert(domain.refresh());
    unsigned epoch = domain.live().tunnels[0].epoch;
    d.event(3, 5, true);
    d.event(3, 5, false);
    assert(domain.refresh() && d.dpReleased && d.displayAllocations == 2);
    assert(domain.live().tunnels[0].epoch > epoch && (d.reg(3, 1, 1, 4) & 1023) == 24);
}

// An OUT unplug can precede the HPD register settling. Its old high
// value does not make the resource available before a fresh plug.
void displayStaleHpdOnUnplug() {
    DisplayDomain domain;
    auto &d = domain.d;
    assert(domain.refresh());
    d.event(3, 5, true);
    assert(domain.refresh() && d.dpReleased && d.displayAllocations == 1);
    domain.empty(true);
    d.event(3, 5, false);
    assert(domain.refresh() && d.displayAllocations == 2);
}

// When the source adapter resets, the path walk can find no enabled source
// while the peer, path table and shared DP reservation are still programmed.
void displaySourceReset() {
    DisplayDomain domain;
    auto &d = domain.d;
    assert(domain.refresh());
    d.reg(0, 6, 1, 0x10) &= ~0xc0000000U;
    d.event(3, 5, false);
    assert(!domain.refresh() && domain.live().unfinishedTunnel());
    assert(domain.refresh() && d.dpReleased && d.displayAllocations == 2);
    assert(domain.live().tunnels[0].created && (d.reg(3, 1, 1, 4) & 1023) == 24);
}

// On a single 20 Gb/s lane the 10% guard band leaves room for HBR2 x4.
void displayLimitedLink() {
    DisplayDomain domain;
    auto &d = domain.d;
    for (unsigned route : {0U, 3U}) {
        auto &phy = d.reg(route, route ? 1 : 3, 1, 0x11);
        phy = (phy & ~(63U << 20)) | (1U << 20);
    }
    d.reg(0, 6, 1, 0x17) = 0x80002200;
    assert(domain.refresh());
    assert(d.reg(0, 6, 1, 0x15) == 0x2200 && domain.live().tunnels[0].dpMbps == 17280);
}

// A receiver can report capabilities above the budget selected for a
// single-lane link. Refuse to publish the overcommitted software tunnel.
void displayReceiverExceedsBandwidth() {
    DisplayDomain domain;
    auto &d = domain.d;
    for (unsigned route : {0U, 3U}) {
        auto &phy = d.reg(route, route ? 1 : 3, 1, 0x11);
        phy = (phy & ~(63U << 20)) | (1U << 20);
    }
    assert(!domain.refresh() && d.dpReleased);
    domain.empty(true);
}

// A link can change width while its peer still reports the previous value.
// The spare downstream bandwidth is bounded by both observed lane adapters.
void displayPeerWidthLimitsBandwidth() {
    DisplayDomain domain;
    auto &d = domain.d;
    auto &phy = d.reg(3, 1, 1, 0x11);
    phy = (phy & ~(63U << 20)) | (1U << 20);
    d.reg(0, 6, 1, 0x17) = 0x80002200;
    assert(domain.refresh() && d.reg(0, 6, 1, 0x15) == 0x2200);
}

// The inherited USB3 reservation uses the partner lane in the same link.
// Keep the allocation and charge it when selecting the DP remote cap.
void displayChargesInheritedUsb() {
    HotplugDomain domain(true, false, true);
    auto &d = domain.d;
    d.display = true;
    for (unsigned r : {0U, 3U}) {
        d.reg(r, 7, 1, 1) = 0x10;
        d.reg(r, 7, 1, 2) = r ? TB_TYPE_USB3_UP : TB_TYPE_USB3_DOWN;
        d.reg(r, 7, 1, 0x10) = ADP_USB3_CS_0_PE | 0x400;
        auto &phy = d.reg(r, r ? 1 : 3, 1, 0x11);
        phy = (phy & ~(63U << 20)) | (1U << 20);
    }
    d.hop(0, 7, 8, 4, 21);
    d.hop(3, 2, 21, 7, 8);
    d.hop(3, 7, 8, 2, 22);
    d.hop(0, 4, 22, 7, 8);
    d.reg(0, 7, 1, 0x12) = 1000 << 12;
    d.reg(0, 6, 1, 0x14) = d.reg(3, 5, 1, 0x14) = 0x2300;
    d.reg(0, 6, 1, 0x17) = 0x80002100;
    domain.protocols |= Dp;
    d.event(3, 5, false);
    assert(domain.refresh() && d.reg(0, 6, 1, 0x15) == 0x2100);
    assert(d.reg(0, 7, 1, 0x12) == (1000 << 12) && d.reg(3, 2, 0, 42) >> 31);
}

void routerPlugAndRemoval() {
    HotplugDomain domain;
    auto &d = domain.d;
    assert(domain.fabric[0].routerCount == 1);
    domain.plug();
    assert(domain.refresh());
    const auto &f = domain.fabric[domain.active];
    assert(f.routerCount == 2 && !f.tunnelCount && !f.hopCount);
    const auto &sw = f.routers[1];
    assert(sw.uid == 0xabcdef0012345678ULL && sw.route == 3 && sw.parentLane == 3 && sw.up == 1);
    assert(sw.ready && sw.configured && sw.ports[1].width == 2 && sw.ports[1].speed == 4);
    assert(f.routers[0].ports[3].remote == 65 && f.routers[0].ports[4].remote == 66);
    assert(d.reg(3, 0, 2, 1) == ((1U << 20) | (8U << 14) | (1U << 8)));
    assert(d.reg(3, 0, 2, 2) == 3 && d.reg(3, 0, 2, 3) == 0x80000000);
    assert((d.reg(3, 0, 2, 4) & 0xffff) == 0x10ff);
    assert(d.reg(3, 0, 2, 5) == ((1U << 31) | (1U << 24) | (1U << 26)));
    domain.unplug();
    assert(domain.refresh());
    const auto &empty = domain.fabric[domain.active];
    assert(empty.routerCount == 1 && !empty.routers[0].ports[3].remote && !empty.routers[0].ports[4].remote);
    assert(!empty.tunnelCount && !empty.hopCount && !(d.reg(0, 3, 1, 0x2b) & 8));
    assert(d.nhi.ctl.plugs.completions == 2);
}

void plugDuringConfiguration() {
    HotplugDomain domain;
    domain.plug();
    domain.d.duringHeader = true;
    assert(!domain.refresh() && domain.fabric[domain.active].routerCount == 1);
    assert(domain.d.nhi.ctl.plugs.at(2).completed && !domain.cursor);
    assert(domain.refresh() && domain.cursor == 2);
    assert(domain.fabric[domain.active].routerCount == 2 && domain.fabric[domain.active].routers[1].configured);
}

// An otherwise healthy router can lose all replies to the config write
// after applying it. The same edge must still complete RR and CR on retry.
void lostEnumerationReplies() {
    HotplugDomain domain;
    auto &d = domain.d;
    d.dropHeaderReplies = 4;
    domain.plug();
    assert(!domain.refresh() && !domain.cursor && d.nhi.ctl.timeouts == 4 && d.enumerations == 4);
    assert(d.reg(3, 0, 2, 3) & 0x80000000U);
    assert(domain.refresh() && domain.cursor == 1 && d.nhi.ctl.plugs.completions == 1);
    assert(domain.fabric[domain.active].routers[1].configured);
}

// A bonded link can signal from the partner adapter. Enumeration and
// removal use the primary route and unlink both lane associations.
void eventsOnPartnerLane() {
    HotplugDomain domain;
    domain.plug(4);
    assert(domain.refresh());
    const auto &sw = domain.fabric[domain.active].routers[1];
    assert(sw.route == 3 && sw.configured);
    domain.unplug(4);
    assert(domain.refresh());
    const auto &root = domain.fabric[domain.active].routers[0];
    assert(domain.fabric[domain.active].routerCount == 1 && !root.ports[3].remote && !root.ports[4].remote);
}

// A secondary PHY can fall without disconnecting the child on its primary
// lane. Preserve its boot paths and publish the new negotiated width.
void secondaryLaneDrop() {
    HotplugDomain domain(true);
    auto &d = domain.d;
    const auto priorWrites = d.nhi.ctl.unclassifiedWrites;
    d.reg(0, 4, 1, 0x11) = 7U << 26;
    for (unsigned route : {0U, 3U}) {
        auto &phy = d.reg(route, route ? 1 : 3, 1, 0x11);
        phy = (phy & ~(63U << 20)) | (1U << 20);
    }
    d.event(0, 4, true);
    assert(domain.refresh());
    const auto &f = domain.fabric[domain.active];
    assert(f.routerCount == 2 && f.routers[1].ports[1].width == 1 &&
           f.tunnelCount == 2 && f.hopCount == 10);
    assert(d.nhi.ctl.unclassifiedWrites == priorWrites && !d.dpReleased);
}

// A duplicate edge can be buffered before stage 2 commits. The reader
// must adopt the already enabled boot router without a configuration write.
void duplicateBootPlugDuringAdoption() {
    HotplugDomain domain(true);
    auto &d = domain.d;
    const unsigned writes = d.nhi.ctl.unclassifiedWrites;
    d.event(0, 3, false);
    d.epoch = d.nhi.ctl.attachmentChanges;
    auto &f = domain.fabric[1];
    assert(f.refresh(d, d.nhi.ctl.root, 0, d.nhi.ctl.plugs, 0, nullptr, Pcie, domain.started));
    assert(f.routerCount == 2 && f.hopCount == 10 && f.tunnelCount == 2 &&
           d.nhi.ctl.unclassifiedWrites == writes && !d.enumerations);
}

// A router can link while hop zero is down and therefore emit no RX edge
// that survives the power transition. Its disabled header still allows setup.
void plugWithChannelStopped() {
    HotplugDomain domain;
    auto &d = domain.d;
    d.reg(0, 3, 1, 0x11) = (2U << 26) | (2U << 20) | (4U << 16);
    d.reg(3, 0, 2, 5) = 1U << 23;
    d.reg(3, 0, 2, 6) = 1U << 18;
    auto &f = domain.fabric[1];
    assert(!d.nhi.ctl.plugs.count &&
           f.refresh(d, d.nhi.ctl.root, 0, d.nhi.ctl.plugs, 0, nullptr, Pcie, domain.started));
    assert(f.routerCount == 2 && f.routers[1].ready && f.routers[1].configured);
}

void lateUnplug() {
    HotplugDomain domain;
    domain.plug();
    assert(domain.refresh());
    domain.unplug();
    assert(domain.refresh());
    unsigned writes = domain.d.nhi.ctl.unclassifiedWrites;
    domain.d.event(0, 3, true);
    domain.d.event(3, 5, true);
    assert(domain.refresh());
    assert(domain.d.nhi.ctl.plugs.completions == 4 && domain.d.nhi.ctl.unclassifiedWrites == writes);
    assert(domain.fabric[domain.active].routerCount == 1 && !domain.fabric[domain.active].hopCount);
}

// The old cable's final notice follows the replacement's completed CR.
void lateUnplugAfterRouteReuse() {
    HotplugDomain domain;
    domain.plug();
    assert(domain.refresh());
    domain.unplug();
    assert(domain.refresh());
    auto &d = domain.d;
    d.reg(3, 0, 2, 7) = 0x2468;
    domain.plug();
    assert(domain.refresh());
    const uint64_t uid = domain.fabric[domain.active].routers[1].uid;
    const unsigned writes = d.nhi.ctl.unclassifiedWrites;
    d.event(0, 3, true);
    assert(domain.refresh() && domain.fabric[domain.active].routerCount == 2);
    assert(domain.fabric[domain.active].routers[1].uid == uid && writes == d.nhi.ctl.unclassifiedWrites);
    domain.unplug();
    assert(domain.refresh() && domain.fabric[domain.active].routerCount == 1);
}

void removeBootTunnels() {
    HotplugDomain domain(true);
    auto &d = domain.d;
    assert(domain.fabric[0].hopCount == 10 && domain.fabric[0].tunnelCount == 2);
    assert(domain.fabric[0].tunnels[0].boot && domain.fabric[0].tunnels[1].boot);
    domain.unplug();
    assert(domain.refresh());
    const auto &f = domain.fabric[domain.active];
    assert(f.routerCount == 1 && !f.hopCount && !f.tunnelCount);
    for (unsigned i = 0; i < domain.fabric[0].hopCount; ++i) {
        const auto &h = domain.fabric[0].hops[i];
        assert(!f.reserved(h.in, h.inId, true) && !f.reserved(h.out, h.outId, false));
        if (h.in < 64) assert(!(d.reg(0, h.in, 0, h.inId * 2) >> 31));
    }
    assert(d.dpReleased);
    assert(!(d.reg(0, 6, 1, 0x10) & 0xc0000000) && !(d.reg(0, 8, 1, 0x10) >> 31));
}

// The sink can drop DP HPD with its USB4 link still up. Retire the three
// DP paths and the source resource, keeping the sibling PCIe tunnel live.
void removeDisplayOnAttachedRouter() {
    HotplugDomain domain(true);
    auto &d = domain.d;
    d.reg(3, 5, 1, 0x12) &= ~ADP_DP_CS_2_HPD;
    d.event(3, 5, true);
    assert(domain.refresh());
    const auto &f = domain.fabric[domain.active];
    assert(f.routerCount == 2 && f.tunnelCount == 1 && f.hopCount == 4);
    assert(f.tunnels[0].boot && !f.tunnels[0].dp && d.dpReleased);
    assert(!f.reserved(6, 9, true) && f.reserved(8, 8, true));
}

// The unplug packet can fail its CRC even though the parent PHY dropped.
// A physical disconnect still retires the old paths and the parent PC bit.
void corruptUnplugFrame() {
    HotplugDomain domain(true);
    auto &d = domain.d;
    d.childGone = true;
    d.reg(0, 3, 1, 0x11) = 7U << 26;
    d.reg(0, 3, 1, 0x2b) |= PORT_CS_19_PC;
    std::vector<uint8_t> frame(16);
    put(frame.data(), 0x80000000);
    put(frame.data()+8, 0x80000003);
    checksum(frame);
    frame.back() ^= 1;
    d.nhi.deliver(frame, TB_CFG_PKG_EVENT);
    d.nhi.irq();
    assert(d.nhi.ctl.badCrc == 1 && !d.nhi.ctl.plugs.count);
    assert(domain.refresh());
    const auto &f = domain.fabric[domain.active];
    assert(f.routerCount == 1 && !f.hopCount && !f.tunnelCount && d.dpReleased);
    assert(!(d.reg(0, 3, 1, 0x2b) & PORT_CS_19_PC));
}

// First-hop USB3 bandwidth belongs to the tunnel and is forgotten when
// the child departs. The surviving DOWN adapter must stop forwarding.
void removeUsb3Allocation() {
    HotplugDomain domain(true);
    auto &d = domain.d;
    for (unsigned r : {0U, 3U}) {
        d.reg(r, 7, 1, 1) = 0x10;
        d.reg(r, 7, 1, 2) = r ? TB_TYPE_USB3_UP : TB_TYPE_USB3_DOWN;
        d.reg(r, 7, 1, 0x10) = ADP_USB3_CS_0_PE | ADP_USB3_CS_0_V | 0x400;
    }
    d.reg(0, 7, 1, 0x12) = (7 << 12) | 5;
    d.forward(7, 8, 21, 7);
    d.reverse(7, 22, 7);
    auto &initial = domain.fabric[domain.active];
    assert(d.adopt(initial) && initial.tunnelCount == 3 && initial.tunnels[1].usbUp == 5);
    domain.unplug();
    assert(domain.refresh());
    const auto &f = domain.fabric[domain.active];
    assert(f.routerCount == 1 && !f.hopCount && !f.tunnelCount);
    assert(!(d.reg(0, 7, 1, 0x10) & ADP_USB3_CS_0_PE) && !f.reserved(3, 21, false));
}

// A second connector signals while the first router's enumeration write
// awaits its reply. Both cables must be admitted in the next generation.
void independentPlugDuringScan() {
    HotplugDomain domain(false, true);
    domain.plug();
    auto &d = domain.d;
    d.reg(0, 5, 1, 0x11) = (2U << 26) | (2U << 20) | (2U << 16);
    d.reg(5, 0, 2, 4) = 0x40000000;
    d.duringHeader = true;
    d.injectedPort = 5;
    assert(!domain.refresh());
    assert(domain.refresh());
    const auto &f = domain.fabric[domain.active];
    assert(f.routerCount == 3 && f.routers[1].route == 3 && f.routers[2].route == 5);
    assert(f.routers[2].uid == 0xabcdef0000000105ULL && f.routers[2].configured);
    assert((d.reg(5, 0, 2, 4) & 0xffff) == 0x20ff && d.nhi.ctl.plugs.completions == 2);
}

// A routed plug behind an adopted router leaves its five boot paths in
// place. Unplugging the ancestor retires both levels of the subtree.
void removeNestedBranch() {
    HotplugDomain domain(true);
    auto &d = domain.d;
    d.addDownstream(3, 3);
    // Make the new downstream adapter visible in the boot inventory first.
    d.reg(3, 3, 1, 0x11) = 7U << 26;
    assert(d.adopt(domain.fabric[0]));
    d.reg(3, 3, 1, 0x11) = (2U << 26) | (2U << 20) | (4U << 16);
    d.event(3, 3, false);
    assert(domain.refresh());
    const auto &connected = domain.fabric[domain.active];
    assert(connected.routerCount == 3 && connected.routers[2].route == 0x303);
    assert(connected.routers[2].parentLane == 67 && connected.tunnelCount == 2 && connected.hopCount == 10);
    domain.unplug();
    assert(domain.refresh());
    const auto &empty = domain.fabric[domain.active];
    assert(empty.routerCount == 1 && !empty.tunnelCount && !empty.hopCount);
}

// Both independent Gen 3 lanes support bonding. USB4 v2 routers with
// an idle TMU use the root time post and enhanced link mode before CR.
void bondedClockedLink(bool unplugDuringSetup = false) {
    HotplugDomain domain;
    auto &d = domain.d;
    for (unsigned r : {0U, 3U}) {
        d.reg(r, 0, 2, 4) = 0x40000000;
        d.reg(r, 0, 2, 1) |= 0x40;
        d.reg(r, 0, 2, 0x40) = 0x40000300;
        unsigned p = r ? 1 : 3;
        d.reg(r, p, 1, 0x18) |= 0x30;
        d.reg(r, p, 1, 0x30) = TB_PORT_CAP_TIME1 << 8;
        d.reg(r, p, 1, 0x10) |= 2U << 20;
        for (unsigned lane : {p, p+1}) d.reg(r, lane, 1, 0x11) = (2U << 26) | (1U << 20) | (4U << 16);
    }
    d.reg(0, 0, 2, 0x41) = 0x12340000;
    d.reg(0, 0, 2, 0x42) = 0x89ababcd;
    d.reg(0, 0, 2, 0x43) = 0x5678;
    d.reg(3, 1, 1, 0x2a) = 1U << 8;
    d.reg(0, 3, 1, 0x11) = 7U << 26;
    assert(d.adopt(domain.fabric[0]));
    domain.plug();
    d.reg(0, 3, 1, 0x11) = (2U << 26) | (1U << 20) | (4U << 16);
    if (unplugDuringSetup) {
        // The plug can fall after the host starts TMU on the parent lane
        // and before the child ever responds to CV with CR.
        d.unplugOnParentTime = true;
        assert(!domain.refresh() && d.childGone && !domain.cursor);
        assert(d.reg(0, 3, 1, 0x38) & TMU_ADP_CS_8_EUDM);
        assert(domain.refresh() && domain.cursor == 2 && d.nhi.ctl.plugs.completions == 2);
        assert(domain.fabric[domain.active].routerCount == 1);
        assert(!(d.reg(0, 3, 1, 0x2b) & PORT_CS_19_PC));
        assert(!(d.reg(0, 3, 1, 0x38) & TMU_ADP_CS_8_EUDM) && !(d.reg(0, 3, 1, 0x39) >> 16));
        return;
    }
    assert(domain.refresh());
    const auto &sw = domain.fabric[domain.active].routers[1];
    assert(d.timePosted && d.bonded && sw.ports[1].width == 2 && sw.tmuEnhanced && sw.configured);
    assert(!(d.reg(3, 0, 2, 0x40) & (1U << 27)));
    assert((d.reg(3, 1, 1, 0x38) & 0xffff) == (3125 | (1U << 15)));
    assert(d.reg(0, 3, 1, 0x39) == ((16U << 16) | (255U << 8) | 128));
    domain.unplug();
    assert(domain.refresh());
    assert(!(d.reg(0, 3, 1, 0x38) & (1U << 15)) && !(d.reg(0, 3, 1, 0x39) >> 16));
}

enum class ReturnCase {
    Cold, RetainedClock, MixedVersions, CableVeto, SharedClock, Quirk, HostQuirk, ParentError,
    ClockTimeout, OtherUid, ZeroUid, NewOutUnplug, InterruptedSetup, LostPlug
};

// Drive the production NHI, fabric refresh and DP allocator across a committed
// empty topology. The detached peer loses its hop tables and adapter state.
// A powered peer can keep its clock while the host has stopped its TMU.
void longDisplayReturn(ReturnCase scenario) {
    const bool created = scenario == ReturnCase::RetainedClock;
    HotplugDomain domain(true, false, created);
    auto &d = domain.d;
    domain.protocols |= Dp;
    d.display = true;
    constexpr unsigned supports = LANE_ADP_CS_0_CL0S_SUPPORT | LANE_ADP_CS_0_CL1_SUPPORT | LANE_ADP_CS_0_CL2_SUPPORT;
    constexpr unsigned basic = LANE_ADP_CS_1_CL0S_ENABLE | LANE_ADP_CS_1_CL1_ENABLE;
    constexpr unsigned all = basic | LANE_ADP_CS_1_CL2_ENABLE;
    const bool mixed = scenario == ReturnCase::MixedVersions || scenario == ReturnCase::SharedClock;
    for (unsigned r : {0U, 3U}) {
        unsigned p = r ? 1 : 3;
        d.reg(r, 0, 2, 4) = (!r && mixed) ? 0x20000000 : 0x40000000;
        d.reg(r, 0, 2, 1) |= 0x40;
        d.reg(r, 0, 2, 0x40) = TMU_RTR_CS_0_UCAP | 0x300;
        d.reg(r, p, 1, 0x18) |= 0x30;
        d.reg(r, p, 1, 0x30) = TB_PORT_CAP_TIME1 << 8;
        d.reg(r, p, 1, 0x10) |= supports;
        d.reg(r, p, 1, 0x2a) = PORT_CS_18_CPS;
        d.reg(r, p, 1, 0x38) = mixed ? 0 : TMU_ADP_CS_8_EUDM;
        d.reg(r, p, 1, 0x33) = mixed ? TMU_ADP_CS_3_UDM : 0;
        d.reg(r, r ? 5 : 6, 1, 0x14) = 0x2300;
    }
    d.reg(0, 0, 2, 0x41) = 0x12340000;
    d.reg(0, 0, 2, 0x42) = 0x89ababcd;
    d.reg(0, 0, 2, 0x43) = 0x5678;
    if (scenario == ReturnCase::HostQuirk) d.reg(0, 0, 2, 0) = 0x02080438;
    if (scenario == ReturnCase::ZeroUid) d.reg(3, 0, 2, 7) = d.reg(3, 0, 2, 8) = 0;
    if (scenario == ReturnCase::Quirk) {
        d.reg(3, 0, 2, 0) = 0x57868087;
        auto &bytes = d.rom[3];
        bytes.insert(bytes.end(), {15, 9, 0, 0, 0xea, 1, 0xb5, 0x83, 0, 0, 0, 0, 0, 0, 0});
        bytes[14] += 15;
        uint32_t crc = crc32c(bytes.data()+13, bytes.size()-13);
        memcpy(bytes.data()+9, &crc, 4);
    }
    assert(d.adopt(domain.fabric[0]));
    if (created) assert(domain.fabric[0].connectDisplay(d, Dp, d.epoch) && d.dpAllocated);
    else { d.dpAllocated = true; d.dpOwner = 6; }
    const unsigned oldGeneration = d.epoch;
    domain.unplug();
    assert(domain.refresh() && d.dpReleased && !d.dpAllocated);
    const auto &empty = domain.fabric[domain.active];
    assert(empty.routerCount == 1 && !empty.tunnelCount && !empty.hopCount);
    assert(!(d.reg(0, 3, 1, 0x2b) & PORT_CS_19_PC));
    assert(d.reg(0, 3, 1, 0x36) & TMU_ADP_CS_6_DTS);
    assert(!(d.reg(0, 6, 1, 0x10) & BootFabric::DpEnabled) && (d.reg(0, 6, 1, 0x13) & ADP_DP_CS_3_HPDC));
    assert(!(d.reg(0, 6, 0, 18) >> 31));

    d.clockMs += 16000;
    for (auto &entry : d.config)
        if (std::get<0>(entry.first) == 3 && std::get<2>(entry.first) == TB_CFG_HOPS) entry.second = 0;
    d.reg(3, 5, 1, 0x10) &= ~BootFabric::DpEnabled;
    d.reg(3, 8, 1, 0x10) &= ~ADP_PCIE_CS_0_PE;
    d.reg(3, 1, 1, 0x38) = (created || scenario == ReturnCase::OtherUid) ? TMU_ADP_CS_8_EUDM : 0;
    d.reg(3, 1, 1, 0x33) = 0;
    d.reg(3, 1, 1, 4) = (64U << 20) | 12;
    if (scenario == ReturnCase::OtherUid) ++d.reg(3, 0, 2, 7);
    if (scenario == ReturnCase::CableVeto) d.reg(3, 1, 1, 0x2a) = 0;
    // The empty graph can hold the host rate sampled before another link's
    // time-sync handshake updated the shared clock.
    if (scenario == ReturnCase::SharedClock) d.reg(0, 0, 2, 0x43) |= 1000U << 16;
    // A delayed notification for the old OUT shares the new route number.
    d.event(3, 5, true);
    domain.plug();
    if (scenario == ReturnCase::NewOutUnplug) {
        d.event(3, 5, true);
        d.event(0, 4, false); // The bonded partner can also report the same arrival.
    }
    if (scenario == ReturnCase::LostPlug) {
        // Lose the plug from the journal while the disabled route stays
        // reachable. There is no boot path on this newly observed peer.
        d.reg(3, 0, 2, 3) = 0;
        for (unsigned i = 0; i < PlugEvents::Capacity; ++i) d.event(0, 8, false);
    }
    d.timePosted = false;
    d.reg(0, 6, 1, 0x17) &= ~DP_COMMON_CAP_DPRX_DONE;
    d.awaitingDisplayReturn = true;
    d.parentPhyWrites = d.timePostReads = 0;
    if (scenario == ReturnCase::ParentError) {
        d.refuseParentClx = true;
        assert(!domain.refresh() && !d.dpAllocated && !(d.reg(3, 1, 1, 0x11) & all));
    }
    if (scenario == ReturnCase::ClockTimeout) {
        d.holdTimePost = true;
        assert(!domain.refresh() && !d.dpAllocated && d.timePostReads == 100);
        assert(!(d.reg(3, 0, 2, 0x40) & TMU_RTR_CS_0_TD));
        d.holdTimePost = false;
    }
    if (scenario == ReturnCase::InterruptedSetup) {
        d.unplugOnParentTime = true;
        assert(!domain.refresh() && d.childGone && !d.dpAllocated);
        assert((d.reg(0, 3, 1, 0x11) & all) == all);
        assert(domain.refresh() && domain.fabric[domain.active].routerCount == 1);
        assert(!(d.reg(0, 3, 1, 0x11) & all));
        assert(!(d.reg(0, 3, 1, 0x38) & TMU_ADP_CS_8_EUDM));
        assert(!(d.reg(0, 3, 1, 0x2b) & PORT_CS_19_PC));
        domain.plug();
    }
    assert(domain.refresh());
    if (scenario == ReturnCase::NewOutUnplug) {
        assert(!d.dpAllocated && !domain.fabric[domain.active].tunnelCount);
        d.event(3, 5, false);
        assert(domain.refresh());
    }
    const auto &f = domain.fabric[domain.active];
    assert(f.routerCount == 2 && f.routers[1].configured && f.tunnelCount == 1 && f.hopCount == 6);
    const auto &t = f.tunnels[0];
    assert(t.created && !t.boot && t.epoch == d.epoch && t.epoch > oldGeneration && t.paths == 3 && t.dprxDone);
    assert(!d.awaitingDisplayReturn);
    assert(t.dpMbps == 25920 && d.dpAllocated && d.dpOwner == 6 && d.displayAllocations == 1U + created);
    const bool clx = scenario != ReturnCase::CableVeto && scenario != ReturnCase::OtherUid &&
                     scenario != ReturnCase::SharedClock && scenario != ReturnCase::Quirk &&
                     scenario != ReturnCase::HostQuirk && scenario != ReturnCase::ZeroUid;
    const unsigned expected = clx ? (mixed ? basic : all) : 0;
    assert((d.reg(0, 3, 1, 0x11) & all) == expected && (d.reg(3, 1, 1, 0x11) & all) == expected);
    assert(!(d.reg(0, 3, 1, 0x11) & LANE_ADP_CS_1_PMS));
    assert(bool(d.reg(3, 1, 1, 0x11) & LANE_ADP_CS_1_PMS) == clx);
    const unsigned posts = scenario == ReturnCase::ClockTimeout ? 101U : scenario == ReturnCase::InterruptedSetup ? 2U : 1U;
    assert(d.timePosted && d.timePostReads == posts);
    const unsigned phyBudget = scenario == ReturnCase::ParentError ? 6 :
                               (scenario == ReturnCase::InterruptedSetup || scenario == ReturnCase::ClockTimeout) ? 5 : 2;
    assert(d.parentPhyWrites <= phyBudget);
    if (scenario == ReturnCase::SharedClock) {
        assert((d.reg(0, 0, 2, 0x43) >> 16) == 1000);
        assert((d.reg(3, 0, 2, 0x43) >> 16) == 16);
        assert(!(d.reg(3, 1, 1, 0x33) & TMU_ADP_CS_3_UDM));
    } else if (mixed) {
        assert((d.reg(0, 0, 2, 0x43) >> 16) == 16);
        for (unsigned r : {0U, 3U}) {
            assert(d.reg(r, r ? 1 : 3, 1, 0x33) & TMU_ADP_CS_3_UDM);
            assert(!(d.reg(r, r ? 1 : 3, 1, 0x36) & TMU_ADP_CS_6_DTS));
        }
    } else {
        assert(d.reg(0, 3, 1, 0x38) & d.reg(3, 1, 1, 0x38) & TMU_ADP_CS_8_EUDM);
        assert((d.reg(0, 3, 1, 0x39) >> 16) == 16);
        assert(!(d.reg(0, 3, 1, 0x36) & TMU_ADP_CS_6_DTS));
    }
}

// A first attachment can deliver its OUT edge in the same interrupt batch as
// the parent plug. HPD can still read high before the receiver settles.
void displayEdgesOnFirstAttachment() {
    DisplayDomain domain;
    domain.d.event(3, 5, true);
    assert(domain.refresh() && !domain.d.dpAllocated && !domain.live().tunnelCount);
    domain.d.event(3, 5, false);
    assert(domain.refresh() && domain.d.displayAllocations == 1);
}

// DPRX can time out on one attachment and succeed on the next without an IN
// event. Verify DP IN, root hops and the peer's NFC across repeated reuse,
// including one unplug and replug coalesced before the worker runs.
void displayReuseAcrossAttachments() {
    DisplayDomain domain;
    auto &d = domain.d;
    d.reg(0, 6, 1, 0x17) &= ~DP_COMMON_CAP_DPRX_DONE;
    assert(!domain.refresh() && d.dpReleased && domain.live().port(6).dpUnavailable);
    for (unsigned i = 0; i < 3; ++i) {
        const auto oldEpoch = d.epoch;
        domain.unplug();
        if (i != 1) {
            assert(domain.refresh() && !domain.live().port(6).dpUnavailable);
            domain.empty(false);
        }
        d.clockMs += 16000;
        for (auto &entry : d.config)
            if (std::get<0>(entry.first) == 3 && std::get<2>(entry.first) == TB_CFG_HOPS) entry.second = 0;
        d.reg(3, 1, 1, 4) = (64U << 20) | 12;
        d.reg(3, 5, 1, 0x10) &= ~BootFabric::DpEnabled;
        d.reg(0, 6, 1, 0x17) |= DP_COMMON_CAP_DPRX_DONE;
        d.event(3, 5, true);
        domain.plug();
        assert(domain.refresh() && domain.live().tunnelCount == 1 && domain.live().hopCount == 6);
        assert(domain.live().tunnels[0].epoch == d.epoch && d.epoch > oldEpoch);
        assert(d.dpAllocated && d.dpOwner == 6 && d.displayAllocations == i + 2);
        assert((d.reg(3, 1, 1, 4) & 1023) == 24);
    }
}

// An adopted DP tunnel can lose HPD while its router stays reachable. If
// DEALLOC fails after the hops drain, the receipt has to outlive the edge.
void bootDisplayRetirementOutlivesEdge() {
    HotplugDomain domain(true);
    auto &d = domain.d;
    d.display = d.dpAllocated = true;
    d.dpOwner = 6;
    d.reg(3, 5, 1, 0x12) &= ~ADP_DP_CS_2_HPD;
    d.event(3, 5, true);
    d.refuseRelease = true;
    assert(!domain.refresh() && d.dpAllocated && !d.dpReleased);
    d.reg(3, 5, 1, 0x12) |= ADP_DP_CS_2_HPD;
    for (unsigned i = 0; i < PlugEvents::Capacity; ++i) d.event(0, 8, false);
    assert(domain.refresh() && d.dpReleased && !d.dpAllocated);
    const auto &f = domain.fabric[domain.active];
    assert(f.tunnelCount == 1 && !f.tunnels[0].dp && f.hopCount == 4);
}

// Retiring another root connector must leave the original DP and PCIe
// endpoints, their ten hops and their boot provenance intact.
void keepBootSibling() {
    HotplugDomain domain(true, true);
    auto &d = domain.d;
    d.reg(0, 5, 1, 0x11) = (2U << 26) | (2U << 20) | (2U << 16);
    d.event(0, 5, false);
    assert(domain.refresh() && domain.fabric[domain.active].routerCount == 3);
    d.reg(0, 5, 1, 0x11) = 7U << 26;
    d.event(0, 5, true);
    assert(domain.refresh());
    const auto &f = domain.fabric[domain.active];
    assert(f.routerCount == 2 && f.routers[1].route == 3 && !d.dpReleased);
    assert(f.hopCount == 10 && f.tunnelCount == 2 && f.tunnels[0].boot && f.tunnels[1].boot);
    assert(f.reserved(3, 16, false) && f.reserved(65, 16, true));
}

void childMissesConfigurationDeadline() {
    HotplugDomain domain;
    domain.d.holdCR = true;
    domain.plug();
    assert(!domain.refresh());
    assert(!domain.cursor && domain.fabric[domain.active].routerCount == 1 && domain.d.clockMs >= 500);
    domain.unplug();
    assert(domain.refresh() && domain.fabric[domain.active].routerCount == 1);
    assert(!(domain.d.reg(0, 3, 1, 0x2b) & 8));
}
// A dock can arrive while RX0 has no descriptors. The wake walk must
// unlock and configure that lane, including its approved PCIe tunnel,
// without a plug frame or a second discovery pass. A pre-stop unplug
// for the same lane cannot override the PHY after the blind interval.
void dockArrivesWhileDark(bool queuedAdapterUnplug, bool staleLaneUnplug = false) {
    HotplugDomain domain;
    auto &d = domain.d;
    auto &c = d.nhi.ctl;
    const auto generation = c.generation;
    if (staleLaneUnplug) d.event(0, 3, true);
    assert(c.stop(d.nhi));
    d.display = true;  // model the USB4 buffer allocation operation used for PCIe credits
    for (auto &entry : d.config)
        if (std::get<2>(entry.first) == TB_CFG_HOPS) entry.second = 0;
    d.reg(0, 3, 1, 0x11) = (2U << 26) | (2U << 20) | (4U << 16);
    d.reg(0, 3, 1, ADP_CS_4) |= ADP_CS_4_LCK;
    d.reg(3, 0, 2, 5) = ROUTER_CS_5_CNS;
    d.reg(3, 0, 2, 6) = ROUTER_CS_6_HCI;
    assert(d.start() == Handover::Ready);
    d.reply(0, 0, TB_CFG_SWITCH, 0, 5);
    assert(c.rootReady() && c.generation == generation + 1 && c.plugs.count == unsigned(staleLaneUnplug));
    const auto rootPort = c.port;
    if (queuedAdapterUnplug) {
        d.event(0, 6, true);
    }
    d.epoch = c.attachmentChanges;
    auto &f = domain.fabric[1];
    assert(f.refresh(d, c.root, rootPort, c.plugs, 0, &domain.fabric[0], Pcie, domain.started,
                     false, false, true));
    assert(f.routers[0].ports[6].dpUnavailable == queuedAdapterUnplug);
    assert(f.routerCount == 2 && f.routers[1].fresh && !(d.reg(0, 3, 1, ADP_CS_4) & ADP_CS_4_LCK));
    assert(f.connectPci(d, Pcie, d.epoch, [](uint64_t uid) { return uid == 0xabcdef0012345678ULL; }));
    assert(f.tunnelCount == 1 && f.tunnels[0].paths == 2 && f.tunnels[0].created);
}
#include "PciCases.inc"
#include "UsbCases.inc"
} // namespace
int main() {
    dockArrivesWhileDark(false);
    dockArrivesWhileDark(true);
    dockArrivesWhileDark(false, true);
    bootPaths();
    disconnectedDuringAdoption();
    sinkLostHpd();
    deferredModeChange();
    transientUnplug();
    conflictingHop();
    attachmentChangedDuringRead();
    armAndSettle();
    inheritedDma();
    bandwidthAndCredits();
    legacySibling();
    bootAncestry();
    delayedReply();
    routerPlugAndRemoval();
    plugDuringConfiguration();
    lostEnumerationReplies();
    eventsOnPartnerLane();
    secondaryLaneDrop();
    duplicateBootPlugDuringAdoption();
    plugWithChannelStopped();
    lateUnplug();
    lateUnplugAfterRouteReuse();
    removeBootTunnels();
    removeDisplayOnAttachedRouter();
    corruptUnplugFrame();
    removeUsb3Allocation();
    childMissesConfigurationDeadline();
    independentPlugDuringScan();
    removeNestedBranch();
    bondedClockedLink();
    bondedClockedLink(true);
    keepBootSibling();
    createDisplay(false, false);
    createDisplay(true, false);
    createDisplay(false, true);
    displayActivationFault(true);
    displayActivationFault(false);
    noFreeDisplaySource();
    cancelDisplayDuringDprx();
    displayLostAuxWriteReply();
    displayLostAllocReply();
    displayUnplugDuringAlloc();
    displayAlternateReceiver();
    displayBufferTableError();
    displaySharesBootPci();
    displayPreservesBootDp();
    displayBeforePlugEvent();
    displayReplugDuringRelease();
    displayCoalescedReplug();
    displayStaleHpdOnUnplug();
    displaySourceReset();
    displayLimitedLink();
    displayReceiverExceedsBandwidth();
    displayPeerWidthLimitsBandwidth();
    displayChargesInheritedUsb();
    for (auto scenario : {ReturnCase::Cold, ReturnCase::RetainedClock, ReturnCase::MixedVersions, ReturnCase::CableVeto,
                          ReturnCase::SharedClock, ReturnCase::Quirk, ReturnCase::HostQuirk, ReturnCase::ParentError,
                          ReturnCase::ClockTimeout, ReturnCase::OtherUid, ReturnCase::ZeroUid, ReturnCase::NewOutUnplug,
                          ReturnCase::InterruptedSetup, ReturnCase::LostPlug})
        longDisplayReturn(scenario);
    displayEdgesOnFirstAttachment();
    displayReuseAcrossAttachments();
    bootDisplayRetirementOutlivesEdge();
    unsigned pciCases = runPciCases();
    unsigned usbCases = runUsbCases();
    std::printf("13 boot, 19 hotplug, 23 DP, 17 return, %u PCIe, 3 standby, %u USB3 passed\n",
                pciCases, usbCases);
}
