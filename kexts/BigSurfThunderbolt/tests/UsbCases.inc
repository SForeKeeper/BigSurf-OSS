// A newly plugged USB4 dock presents USB3 UP on 7. The surviving TXHC
// adapter has a prior scale/allocation that must survive a failed activation.
struct UsbDomain : HotplugDomain {
    static constexpr unsigned Original = (23U << 12) | 17;
    explicit UsbDomain(bool notify = true, bool second = false) : HotplugDomain(false, second) {
        protocols = Usb3 | Pcie;
        usbPorts = 1;
        d.display = true;
        for (unsigned r : {0U, 3U}) {
            d.reg(r, 7, 1, 1) = 0x10;
            d.reg(r, 7, 1, 2) = r ? TB_TYPE_USB3_UP : TB_TYPE_USB3_DOWN;
            d.reg(r, 7, 1, 0x10) = 0x400;
            d.reg(r, 7, 1, 0x14) = ADP_USB3_CS_4_MSLR_20G << ADP_USB3_CS_4_MSLR_SHIFT;
        }
        d.reg(0, 7, 1, 0x12) = Original;
        d.reg(0, 7, 1, 0x13) = 3;
        for (auto &entry : d.config)
            if (std::get<2>(entry.first) == TB_CFG_HOPS) entry.second = 0;
        assert(d.adopt(fabric[0]));
        if (notify) plug();
    }
    BootFabric &live() { return fabric[active]; }
    bool connect() { return live().connectUsb(d, protocols, d.epoch); }
    void extend(unsigned speed = 4) {
        d.addDownstream(3, 3);
        for (unsigned off : {1U, 2U, 3U, 4U, 5U, 0x10U})
            d.reg(3, 8, 1, off) = d.reg(0, 7, 1, off);
        d.reg(3, 8, 1, 3) = 8U << 20;
        d.reg(3, 8, 1, 0x10) &= ~ADP_USB3_CS_0_PE;
        d.reg(0x303, 7, 1, 0x10) &= ~ADP_USB3_CS_0_PE;
        for (unsigned r : {3U, 0x303U}) {
            auto &phy = d.reg(r, r == 3 ? 3 : 1, 1, 0x11);
            phy = (phy & ~(15U << 16)) | (speed << 16);
        }
    }
    void restored() {
        assert(!live().tunnelCount && !live().hopCount);
        assert(!(d.reg(0, 7, 1, 0x10) & ADP_USB3_CS_0_PE));
        assert(d.reg(0, 7, 1, 0x12) == Original && d.reg(0, 7, 1, 0x13) == 3);
        for (const auto &entry : d.config) {
            const auto &key = entry.first;
            if (std::get<2>(key) == TB_CFG_HOPS && !(std::get<3>(key) & 1) &&
                (!d.childGone || !std::get<0>(key))) assert(!(entry.second >> 31));
        }
    }
};

// Each independent gate leaves the dock's xHCI fallback available.
void usbAdmission(unsigned grants, unsigned mask, bool tbt) {
    UsbDomain domain;
    domain.protocols = grants;
    domain.usbPorts = mask;
    if (tbt) domain.d.reg(0, 3, 1, 0x18 + PORT_CS_18) |= PORT_CS_18_TCM;
    assert(domain.refresh() && domain.connect());
    assert(!(domain.d.reg(3, 0, 2, 5) & ROUTER_CS_5_UTO));
    assert(domain.d.usbEnables.empty());
    domain.restored();
}

// Inspect the actual downstream and return hop registers, their arbitration
// weight and the allocated first-hop units. Force full rediscovery before
// unplug so that teardown uses the transferred creation receipt.
void usbRoundTrip(bool policy) {
    UsbDomain domain;
    auto &d = domain.d;
    d.bufferTable = policy;
    assert(domain.refresh());
    const auto &ctl = d.nhi.ctl;
    unsigned reads = ctl.reads, writes = ctl.writes;
    assert(domain.connect());
    assert(ctl.reads - reads <= 26 && ctl.writes - writes <= 14);
    reads = ctl.reads;
    writes = ctl.writes;
    assert(domain.connect() && ctl.reads == reads && ctl.writes == writes);
    auto &f = domain.live();
    assert(f.tunnelCount == 1 && f.hopCount == 4 && (d.reg(3, 0, 2, 5) & ROUTER_CS_5_UTO));
    const auto &t = f.tunnels[0];
    assert(t.created && t.usb3 && t.paths == 2 && t.usbScale == 1 && t.usbUp == 2198 && t.usbDown == 2198);
    assert(d.reg(0, 7, 1, 0x12) == ((2198U << 12) | 2198) && d.reg(0, 7, 1, 0x13) == 1);
    const std::vector<std::pair<unsigned, bool>> enabled = {{0, true}, {3, true}};
    assert(d.usbEnables == enabled && (f.port(t.src).cs0 & f.port(t.dst).cs0 & ADP_USB3_CS_0_PE));
    for (unsigned n = 0; n < 2; ++n) {
        const auto &path = t.path[n];
        assert(path.count == 2 && f.hops[path.first].inId == 8 && f.hops[path.first+1].outId == 8);
        for (unsigned k = 0; k < 2; ++k) {
            const auto &h = f.hops[path.first+k];
            const unsigned route = f.routers[h.in >> 6].route;
            uint32_t words[] = {d.reg(route, h.in & 63, 0, h.inId*2), d.reg(route, h.in & 63, 0, h.inId*2+1)};
            tb_regs_hop reg;
            memcpy(&reg, words, sizeof(reg));
            assert(reg.enable && reg.out_port == (h.out & 63) && reg.next_hop == h.outId);
            assert(reg.priority == 3 && reg.weight == 2 && reg.egress_fc == (k == 0));
            if (k) assert(reg.ingress_fc && reg.initial_credits == (policy ? 8 : 32));
        }
    }
    d.event(3, 5, false);
    assert(domain.refresh() && domain.connect() && domain.live().tunnels[0].created && d.usbEnables == enabled);
    domain.unplug();
    assert(domain.refresh());
    domain.restored();
    assert(d.usbEnables.size() == 3 && d.usbEnables.back() == std::make_pair(0U, false));
}

// With 36 Gb/s usable on a bonded Gen3 link, HBR3 x4 claims 25.92 Gb/s.
// USB releases idle bandwidth for admission, preserves 2.048 Gb/s of live
// downstream isochronous traffic, and reclaims the 2:1 share after DPRX.
void usbCompetesWithDisplay(bool pcie) {
    UsbDomain domain;
    auto &d = domain.d;
    if (!pcie) domain.protocols &= ~Pcie;
    d.reg(0, 6, 1, 0x14) = d.reg(3, 5, 1, 0x14) = 0x2300;
    assert(domain.refresh() && domain.connect());
    d.reg(0, 7, 1, 0x11) = 250U << 12; // 250 counts at scale 1
    domain.protocols |= Dp;
    d.event(3, 5, false);
    assert(domain.refresh());
    auto &f = domain.live();
    assert(f.tunnelCount == 2 && f.tunnels[1].dpMbps == 25920);
    assert(f.tunnels[0].usbDown == 500 && f.tunnels[0].usbUp == 220 && !f.tunnels[0].usbScale);
    // xHCI reports consumption in the allocation's current scale.
    d.reg(0, 7, 1, 0x11) = 500U << 12;
    assert(domain.connect());
    const auto &t = f.tunnels[0];
    assert(t.usbScale == 1 && t.usbUp == 2198 && t.usbDown == (pcie ? 820U : 1230U));
    d.reg(3, 5, 1, 0x12) &= ~ADP_DP_CS_2_HPD;
    d.event(3, 5, true);
    assert(domain.refresh() && domain.connect());
    assert(domain.live().tunnelCount == 1 && domain.live().tunnels[0].usbDown == 2198);
}

// A Gen4 link can transmit on three lanes and receive on one. A display
// already using the single downstream lane leaves 36 - 1.5 - 25.92 Gb/s
// before USB's 2:1 share. Also exercise the lower MSLR on the dock UP.
void usbAfterDisplay() {
    UsbDomain domain;
    auto &d = domain.d;
    domain.protocols |= Dp;
    d.reg(0, 6, 1, 0x14) = d.reg(3, 5, 1, 0x14) = 0x2300;
    d.reg(3, 7, 1, 0x14) = 0;
    for (unsigned r : {0U, 3U}) {
        auto &phy = d.reg(r, r ? 1 : 3, 1, 0x11);
        phy = (phy & ~((63U << 20) | (15U << 16))) |
              ((r ? 4U : 8U) << 20) | (LANE_ADP_CS_1_CURRENT_SPEED_GEN4 << 16);
    }
    assert(domain.refresh() && domain.connect());
    const auto &f = domain.live();
    assert(f.tunnelCount == 2 && f.tunnels[0].dpMbps == 25920);
    const auto &t = f.tunnels[1];
    assert(t.usb3 && !t.usbScale && t.usbUp == 2198 && t.usbDown == 1396);
}

// xHCI can withhold the handshake on an active tunnel while a new display
// is admitted. Keep its forwarding state and quota when CMR clears cleanly.
void usbBusyDuringDisplay() {
    UsbDomain domain;
    auto &d = domain.d;
    assert(domain.refresh() && domain.connect());
    d.holdUsbHca = true;
    auto &f = domain.live();
    assert(!f.connectDisplay(d, domain.protocols | Dp, d.epoch));
    assert(f.tunnelCount == 1 && !f.unfinishedTunnel() && f.tunnels[0].usbDown == 2198);
    assert(!(d.reg(0, 7, 1, 0x12) & ADP_USB3_CS_2_CMR) && d.usbEnables.size() == 2);
}

enum class UsbFault { NoAck, AppliedQuota, IgnoredPe, Unplug };
// HCA can stay low, a CS2 write can lose every reply after reaching hardware,
// a peer can ignore PE, or unplug can interrupt the final PE transaction.
void usbRollback(UsbFault fault) {
    UsbDomain domain;
    auto &d = domain.d;
    assert(domain.refresh());
    d.holdUsbHca = fault == UsbFault::NoAck;
    d.loseUsbQuotaReplies = fault == UsbFault::AppliedQuota ? 4 : 0;
    d.ignoreUsbPe = fault == UsbFault::IgnoredPe;
    d.unplugOnUsbPe = fault == UsbFault::Unplug;
    unsigned before = d.delays;
    assert(!domain.connect());
    if (fault == UsbFault::Unplug) {
        assert(domain.live().unfinishedTunnel());
        assert(domain.refresh());
    }
    if (fault == UsbFault::NoAck) assert(d.delays - before == 150);
    domain.restored();
}

// A surviving host adapter can acknowledge disable while PE or the hop
// still reads enabled. Keep its quota and IDs until retirement succeeds.
void usbRetryRemoval(bool holdPe) {
    UsbDomain domain;
    auto &d = domain.d;
    assert(domain.refresh() && domain.connect());
    d.holdUsbDownPe = holdPe;
    d.holdUsbDownHop = !holdPe;
    domain.unplug();
    assert(!domain.refresh() && domain.live().unfinishedTunnel());
    assert(d.reg(0, 7, 1, 0x12) == ((2198U << 12) | 2198));
    d.holdUsbDownPe = d.holdUsbDownHop = false;
    assert(domain.refresh());
    domain.restored();
}

// A second USB4 router extends the same bus. The nested DOWN/UP pair has
// no TXHC bandwidth registers. Removing it keeps the first-hop allocation.
void usbDaisyChain() {
    UsbDomain domain;
    auto &d = domain.d;
    domain.extend();
    assert(domain.refresh() && domain.connect());
    auto &f = domain.live();
    assert(f.tunnelCount == 2 && f.hopCount == 8);
    assert(f.tunnels[1].src == 72 && f.tunnels[1].dst == 135 && !f.tunnels[1].usbRestore);
    assert(!d.reg(3, 8, 1, 0x12));
    d.reg(3, 3, 1, 0x11) = 7U << 26;
    d.event(3, 3, true);
    assert(domain.refresh() && domain.connect() && domain.live().tunnelCount == 1);
    assert(domain.live().tunnels[0].usbDown == 2198);
}

// A second physical connector can lack its mapped DOWN even when the
// parent has another USB3 DOWN. Keep the dock's PCIe xHCI enabled there.
void usbMissingMappedDown() {
    UsbDomain domain(false, true);
    auto &d = domain.d;
    domain.usbPorts = 2;
    d.addDownstream(0, 5);
    d.reg(5, 0, 2, 6) |= ROUTER_CS_6_HCI;
    d.event(0, 5, false);
    assert(domain.refresh() && domain.connect());
    const unsigned ops = d.reg(5, 0, 2, 5);
    assert(!(ops & ROUTER_CS_5_UTO) && (ops & ROUTER_CS_5_HCO));
    assert(!domain.live().tunnelCount && d.usbEnables.empty());
}

// The first cable can be in TBT compatibility mode while the second is
// USB4. The chain still lacks a host USB3 UP, so keep the fallback on.
void usbParentWithoutChain() {
    UsbDomain domain;
    auto &d = domain.d;
    domain.extend();
    d.reg(0, 3, 1, 0x18 + PORT_CS_18) |= PORT_CS_18_TCM;
    d.reg(0x303, 0, 2, 6) |= ROUTER_CS_6_HCI;
    d.reg(3, 6, 1, 1) = 0x10;
    d.reg(3, 6, 1, 2) = TB_TYPE_PCIE_DOWN;
    d.reg(3, 6, 1, 0x10) = 0x400;
    assert(domain.refresh() && domain.connect());
    const unsigned ops = d.reg(0x303, 0, 2, 5);
    assert(!(ops & ROUTER_CS_5_UTO) && (ops & ROUTER_CS_5_HCO));
    assert(!domain.live().tunnelCount && d.usbEnables.empty());
}

// A new cable can be slower than its first hop. Any live USB3 extension
// shares TXHC's quota, and removal of that link makes the quota reusable.
void usbSlowerExtension() {
    UsbDomain domain;
    auto &d = domain.d;
    domain.extend(LANE_ADP_CS_1_CURRENT_SPEED_GEN2);
    assert(domain.refresh() && domain.connect());
    auto &f = domain.live();
    assert(f.tunnelCount == 2 && f.tunnels[0].usbScale == 0);
    assert(f.tunnels[0].usbUp == 2929 && f.tunnels[0].usbDown == 2929);
    assert(!d.reg(3, 8, 1, 0x12));
    d.reg(3, 3, 1, 0x11) = 7U << 26;
    d.event(3, 3, true);
    assert(domain.refresh() && domain.connect());
    assert(domain.live().tunnels[0].usbScale == 1 && domain.live().tunnels[0].usbDown == 2198);
}

// Firmware can leave a valid first hop. An opt-in can extend it, while DP
// and USB reconciliation keep the inherited host allocation untouched.
void usbExtendsAdopted() {
    UsbDomain domain;
    auto &d = domain.d;
    domain.extend();
    for (unsigned r : {0U, 3U}) d.reg(r, 7, 1, 0x10) |= ADP_USB3_CS_0_PE;
    d.reg(3, 0, 2, 2) = 3;
    d.reg(3, 0, 2, 3) = 1U << 31;
    d.forward(7, 8, 21, 7);
    d.reverse(7, 22, 7);
    auto &lane = d.reg(3, 3, 1, 0x11);
    const auto connected = lane;
    lane = 7U << 26;
    assert(d.adopt(domain.live()) && domain.live().tunnelCount == 1);
    domain.cursor = d.nhi.ctl.plugs.count;
    lane = connected;
    d.event(3, 3, false);
    assert(domain.refresh());
    assert(domain.live().connectUsb(d, Pcie, d.epoch) && domain.live().tunnelCount == 1);
    assert(domain.connect() && domain.live().tunnelCount == 2);
    assert(!domain.live().tunnels[0].created && domain.live().tunnels[1].created);
    assert(d.reg(0, 7, 1, 0x12) == UsbDomain::Original && d.reg(0, 7, 1, 0x13) == 3);
    domain.unplug();
    d.holdUsbDownPe = true;
    assert(!domain.refresh() && domain.live().unfinishedTunnel());
    d.holdUsbDownPe = false;
    assert(domain.refresh());
    domain.restored();
}

// If the dock loses only its UP adapter or return hop while still attached,
// retire its old receipts and stop the live extension before the first hop.
void usbPartialReset(bool lostHop) {
    UsbDomain domain;
    auto &d = domain.d;
    domain.extend();
    assert(domain.refresh() && domain.connect() && domain.live().tunnelCount == 2);
    if (lostHop) d.reg(3, 7, 0, 16) &= ~(1U << 31);
    else d.reg(3, 7, 1, 0x10) &= ~ADP_USB3_CS_0_PE;
    d.event(3, 5, false);
    assert(!domain.refresh() && domain.live().unfinishedTunnel());
    const auto before = d.usbEnables.size();
    assert(domain.refresh() && !domain.live().tunnelCount);
    assert(d.usbEnables.size() == before + 4);
    assert(d.usbEnables[before] == std::make_pair(3U, false) &&
           d.usbEnables[before+1] == std::make_pair(0x303U, false) &&
           d.usbEnables[before+2] == std::make_pair(0U, false));
    domain.restored();
    assert(domain.connect() && domain.live().tunnelCount == 2);
}

// Live quota writes can reach CS2 and lose all replies during DP admission.
// Reapply the known active quota under HCA without toggling either adapter.
void usbLiveQuotaRollback() {
    UsbDomain domain;
    auto &d = domain.d;
    assert(domain.refresh() && domain.connect());
    d.loseUsbQuotaReplies = 4;
    auto &f = domain.live();
    assert(!f.connectDisplay(d, domain.protocols | Dp, d.epoch));
    assert(f.tunnelCount == 1 && !f.unfinishedTunnel() && d.usbEnables.size() == 2);
    assert(d.reg(0, 7, 1, 0x12) == ((2198U << 12) | 2198) && d.reg(0, 7, 1, 0x13) == 1);
}

// A published allocation can be asymmetric. Release leaves the smaller
// direction intact, and reclaim preserves a direction above its target.
// DP admission rounds the weighted charge up to the next whole Mb/s.
void usbDirectionalQuota() {
    UsbDomain domain;
    auto &d = domain.d;
    d.reg(3, 7, 1, 0x14) = 0;
    assert(domain.refresh() && domain.connect());
    const auto observe = [&] {
        d.reg(0, 7, 1, 0x12) = (2300U << 12) | 100;
        d.reg(0, 7, 1, 0x13) = 0;
        d.event(3, 5, false);
        assert(domain.refresh());
    };
    observe();
    auto &f = domain.live();
    assert(f.usbChargeMbps(f.tunnels[0], 3, domain.protocols, true) == 615);
    assert(f.sizeUsb(d, f.tunnels[0], domain.protocols, true));
    assert(f.tunnels[0].usbUp == 100 && f.tunnels[0].usbDown == 220 && !f.tunnels[0].usbScale);
    observe();
    assert(domain.connect());
    const auto &t = domain.live().tunnels[0];
    assert(t.usbUp == 2198 && t.usbDown == 2300 && !t.usbScale);
}

// A slow completed HCA read consumes the same deadline as the poll delay.
void usbSlowHandshake() {
    UsbDomain domain;
    auto &d = domain.d;
    assert(domain.refresh());
    d.usbHcaReadMs = 100;
    d.holdUsbHca = true;
    unsigned start = d.clockMs;
    assert(!domain.connect() && d.clockMs - start <= 1700);
    domain.restored();
}

// Unrelated RX corruption can discard the plug journal after CS1..4 reached
// the dock. The outstanding setup receipt must still reach UTO and CR.
void usbRetryAfterLostEvent() {
    UsbDomain domain;
    auto &d = domain.d;
    d.dropHeaderReplies = 4;
    assert(!domain.refresh() && (d.reg(3, 0, 2, 3) & (1U << 31)));
    ++d.nhi.ctl.badCrc;
    assert(domain.refresh() && (d.reg(3, 0, 2, 5) & ROUTER_CS_5_UTO));
    assert(domain.live().routers[1].configured && domain.connect() && domain.live().tunnelCount == 1);
}

// A dock that arrived with RX0 stopped is configured from the restored
// route-zero walk and inherits the same negotiated connector selection.
void usbArrivesInStandby() {
    UsbDomain domain(false);
    auto &d = domain.d;
    auto &c = d.nhi.ctl;
    assert(c.stop(d.nhi));
    d.reg(0, 3, 1, 0x11) = (2U << 26) | (2U << 20) | (4U << 16);
    assert(d.start() == Handover::Ready);
    d.reply(0, 0, TB_CFG_SWITCH, 0, 5);
    assert(c.rootReady() && !c.plugs.count);
    d.epoch = c.attachmentChanges;
    auto &f = domain.fabric[1];
    assert(f.refresh(d, c.root, c.port, c.plugs, 0, &domain.fabric[0], domain.protocols, domain.started,
                     false, false, true, domain.usbPorts));
    assert((d.reg(3, 0, 2, 5) & ROUTER_CS_5_UTO) && f.connectUsb(d, domain.protocols, d.epoch));
    assert(f.tunnelCount == 1 && f.tunnels[0].created);
}

unsigned runUsbCases() {
    usbAdmission(Pcie, 1, false);
    usbAdmission(Usb3 | Pcie, 0, false);
    usbAdmission(Usb3 | Pcie, 2, false);
    usbAdmission(Usb3 | Pcie, 1, true);
    usbRoundTrip(false);
    usbRoundTrip(true);
    usbCompetesWithDisplay(false);
    usbCompetesWithDisplay(true);
    usbRollback(UsbFault::NoAck);
    usbRollback(UsbFault::AppliedQuota);
    usbRollback(UsbFault::IgnoredPe);
    usbRollback(UsbFault::Unplug);
    usbDaisyChain();
    usbAfterDisplay();
    usbBusyDuringDisplay();
    usbRetryRemoval(true);
    usbRetryRemoval(false);
    usbMissingMappedDown();
    usbParentWithoutChain();
    usbSlowerExtension();
    usbExtendsAdopted();
    usbPartialReset(false);
    usbPartialReset(true);
    usbLiveQuotaRollback();
    usbDirectionalQuota();
    usbSlowHandshake();
    usbRetryAfterLostEvent();
    usbArrivesInStandby();
    return 28;
}
