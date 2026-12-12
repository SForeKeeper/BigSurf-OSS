// BootFabric's gated DP consumer. The host's xe DP IN feeds a downstream
// sink. Router indices and HopIDs belong to the current inventory generation.
static constexpr unsigned DpEnabled = ADP_DP_CS_0_AE | ADP_DP_CS_0_VE;

bool unfinishedTunnel() const {
    for (unsigned i = 0; i < tunnelCount; ++i)
        if (tunnels[i].incomplete || tunnels[i].retiring) return true;
    return false;
}

// A read-only rediscovery can renumber routers. Transfer the creation receipt
// only across the same surviving path, including its per-lane NFC charge.
bool recoverCreated(BootFabric &old) {
    for (unsigned i = 0; i < old.tunnelCount; ++i) {
        auto &prior = old.tunnels[i];
        if (!prior.created || prior.incomplete || prior.retiring) continue;
        bool recovered = false;
        for (unsigned j = 0; j < tunnelCount; ++j) {
            auto &t = tunnels[j];
            if (t.dp != prior.dp || t.usb3 != prior.usb3 || t.paths != prior.paths ||
                (t.src & 63) != (prior.src & 63) || (t.dst & 63) != (prior.dst & 63) ||
                routers[t.src >> 6].route != old.routers[prior.src >> 6].route ||
                routers[t.dst >> 6].route != old.routers[prior.dst >> 6].route) continue;
            bool same = true;
            for (unsigned n = 0; n < t.paths && same; ++n) {
                const auto &p = t.path[n], &q = prior.path[n];
                same = p.count == q.count;
                for (unsigned k = 0; same && k < p.count; ++k) {
                    const auto &h = hops[p.first+k], &b = old.hops[q.first+k];
                    same = routers[h.in >> 6].route == old.routers[b.in >> 6].route &&
                        (h.in & 63) == (b.in & 63) && (h.out & 63) == (b.out & 63) &&
                        h.inId == b.inId && h.outId == b.outId;
                }
            }
            if (!same) continue;
            if (t.dp) displayState = "active";
            else if (t.usb3) usbState = "active";
            else pciState = "active";
            t.created = true;
            t.resource = prior.resource;
            t.epoch = prior.epoch;
            t.endpointWrites = prior.endpointWrites;
            t.encapsulationWrites = prior.encapsulationWrites;
            t.l1Failed = prior.l1Failed;
            t.usbRestore = prior.usbRestore;
            t.usbOriginalFields = prior.usbOriginalFields;
            t.usbOriginalScale = prior.usbOriginalScale;
            t.usbMaxMbps = prior.usbMaxMbps;
            for (unsigned n = 0; n < t.paths; ++n)
                for (unsigned k = 0; k < t.path[n].count; ++k) {
                    auto &h = hops[t.path[n].first+k];
                    h.programmed = true;
                    h.nfcAdded = old.hops[prior.path[n].first+k].nfcAdded;
                }
            recovered = true;
            break;
        }
        // If the adapter reset while its router stayed connected, keep the
        // old receipt until its surviving hops and DP IN have been released.
        if (!recovered) {
            prior.retiring = true;
            return fail(prior.dp ? "created DP tunnel changed during discovery" : prior.usb3 ? "created USB3 tunnel changed during discovery" : "created PCIe tunnel changed during discovery");
        }
    }
    return true;
}

// tb_path_alloc fixes the endpoint HopIDs; the ID crossing each link must
// be free in both the transmitting egress and the peer ingress namespace.
bool planPath(Tunnel &t, bool reverse, unsigned endpointId) {
    auto &path = t.path[t.paths++];
    path.first = uint16_t(hopCount);
    unsigned key = reverse ? t.dst : t.src, end = reverse ? t.src : t.dst;
    unsigned id = endpointId;
    while (path.count < TB_PATH_MAX_HOPS && hopCount < MaxHops) {
        unsigned r = key >> 6, out = end;
        if (r != (end >> 6)) {
            if (reverse) out = (r << 6) | routers[r].up;
            else {
                unsigned child = end >> 6;
                while ((routers[child].parentLane >> 6) != r) child = routers[child].parentLane >> 6;
                out = routers[child].parentLane;
            }
        }
        unsigned peer = port(out).remote, next = endpointId;
        if (out != end) {
            if (!peer) return false;
            next = TB_PATH_MIN_HOPID;
            while (next <= port(out).maxOut && next <= port(peer).maxIn &&
                   (reserved(out, next, false) || reserved(peer, next, true))) ++next;
            if (next > port(peer).maxIn) return false;
        }
        if (id > port(key).maxIn || next > port(out).maxOut ||
            reserved(key, id, true) || reserved(out, next, false)) return false;
        hops[hopCount++] = {uint16_t(key), uint16_t(id), uint16_t(out), uint16_t(next), 0};
        ++path.count;
        if (out == end) return true;
        key = peer;
        id = next;
    }
    return false;
}

bool hasPort(unsigned r, tb_port_type type) const {
    for (unsigned p = 1; p <= routers[r].maxPort; ++p)
        if (routers[r].ports[p].type == type) return true;
    return false;
}

// Follow the physical downstream link when inherited paths use its partner.
// A hop in the opposite direction consumes upstream bandwidth.
bool onDownstreamLink(unsigned out, unsigned lane) const {
    return out == lane || ((out >> 6) == (lane >> 6) && (out & 63) == port(lane).partner);
}

// tb_switch_asym_enable programs complementary widths. Downstream traffic
// uses the parent adapter's transmit lanes and the peer's receive lanes.
static unsigned downstreamLanes(unsigned width, bool upstream) {
    switch (width) {
        case 1: case 2: return width;
        case 4: return upstream ? 1 : 3;
        case 8: return upstream ? 3 : 1;
        default: return 0;
    }
}
static unsigned laneMbps(unsigned speed) {
    if (speed == LANE_ADP_CS_1_CURRENT_SPEED_GEN4) return 40000;
    return speed == LANE_ADP_CS_1_CURRENT_SPEED_GEN3 ? 20000 : 10000;
}

// tb_maximum_bandwidth uses both ends of an asymmetric link and leaves
// 10% for management. Charge DP video only in its direction of travel.
unsigned linkFreeMbps(unsigned lane, unsigned protocols, bool upstream, const Tunnel &request) const {
    const auto &a = port(lane);
    const auto &peer = port(a.remote);
    unsigned cap = laneMbps(a.speed) * downstreamLanes(a.width, upstream);
    unsigned peerCap = laneMbps(peer.speed) * downstreamLanes(peer.width, !upstream);
    if (peerCap < cap) cap = peerCap;
    cap = cap * 9 / 10;
    unsigned used = 0;
    if (a.speed == LANE_ADP_CS_1_CURRENT_SPEED_GEN4 && (protocols & Pcie) &&
        hasPort(lane >> 6, TB_TYPE_PCIE_DOWN) && hasPort(a.remote >> 6, TB_TYPE_PCIE_UP)) used += 1500;
    for (unsigned i = 0; i < tunnelCount; ++i) {
        const auto &other = tunnels[i];
        if (!other.dp || &other == &request) continue;
        const auto &video = other.path[0];
        for (unsigned h = 0; h < video.count; ++h)
            if (onDownstreamLink(hops[video.first+h].out, upstream ? a.remote : lane)) used += other.dpMbps;
    }
    return cap > used ? cap - used : 0;
}

// tb_available_bandwidth takes the minimum free downstream bandwidth over
// the path. Preserve the full first-hop USB3 reservation on inherited links.
unsigned displayBandwidth(const Tunnel &t, unsigned protocols) const {
    const auto &path = t.path[0];
    const auto firstLane = hops[path.first].out;
    unsigned usb = 0, available = 120000;
    for (unsigned i = 0; i < tunnelCount; ++i) {
        const auto &other = tunnels[i];
        if (!other.usb3 || (other.src >> 6) || !onDownstreamLink(hops[other.path[0].first].out, firstLane))
            continue;
        unsigned mbps = usbChargeMbps(other, firstLane, protocols, false);
        if (mbps > available) return 0;
        usb += mbps;
    }
    for (unsigned k = 0; k + 1 < path.count; ++k) {
        unsigned lane = hops[path.first+k].out;
        unsigned cap = linkFreeMbps(lane, protocols, false, t);
        unsigned used = usb;
        if (cap <= used) return 0;
        if (cap - used < available) available = cap - used;
    }
    return available;
}

template<class Reader> bool routerOp(Reader &io, unsigned r, unsigned opcode,
                                     uint32_t metadata, uint32_t &status, bool *issued = nullptr) const {
    const auto route = routers[r].route;
    auto idle = [&] {
        return poll(io, 500, [&](bool &done) {
            if (io(route, 0, TB_CFG_SWITCH, ROUTER_CS_26, 1, &status) != ConfigRead::Ok) return false;
            done = !(status & ROUTER_CS_26_OV);
            return true;
        });
    };
    if (!idle() || !io.program(route, 0, TB_CFG_SWITCH, ROUTER_CS_25, 1, &metadata)) return false;
    uint32_t op = ROUTER_CS_26_OV | opcode;
    if (issued) *issued = true;
    // An ALLOC reply can be lost after execution. The preceding QUERY left
    // a different opcode in CS26, so its new ALLOC result is authoritative.
    const bool acknowledged = io.program(route, 0, TB_CFG_SWITCH, ROUTER_CS_26, 1, &op, false);
    return (acknowledged || issued) && idle() &&
           (acknowledged || (status & ROUTER_CS_26_OPCODE_MASK) == opcode);
}

// usb4_switch_credits_init validates the router's buffer allocation table.
// Unsupported or incomplete preferences select Linux's fixed-credit policy.
template<class Reader> bool routerCreditPolicy(Reader &io, unsigned r) {
    auto &sw = routers[r];
    auto &c = sw.credits;
    if (c.read || !sw.usb4) return true;
    uint32_t status, length, words[16];
    if (!routerOp(io, r, USB4_SWITCH_OP_BUFFER_ALLOC, 0, status)) return false;
    if (status & (ROUTER_CS_26_ONS | ROUTER_CS_26_STATUS_MASK)) { c.read = true; return true; }
    if (read(io, r, 0, TB_CFG_SWITCH, ROUTER_CS_25, 1, &length) != ConfigRead::Ok) return false;
    length &= 255;
    if (length > 16) { c.read = true; return true; }
    if (length && read(io, r, 0, TB_CFG_SWITCH, ROUTER_CS_9, length, words) != ConfigRead::Ok) return false;
    unsigned seen = 0;
    for (unsigned i = 0; i < length; ++i) {
        unsigned index = words[i] & 0xffff, value = words[i] >> 16;
        if (index > 5) continue;
        seen |= 1U << index;
        if (index == 1) c.usb = uint16_t(value);
        if (index == 2) c.aux = uint16_t(value);
        if (index == 3) c.main = uint16_t(value);
        if (index == 4) c.pci = uint16_t(value);
    }
    unsigned lanes = 0;
    for (unsigned p = 1; p <= sw.maxPort; ++p) lanes += sw.ports[p].type == TB_TYPE_PORT;
    unsigned required = r ? 0 : 1U << 5;
    if (lanes > 2 || hasPort(r, TB_TYPE_DP_HDMI_OUT)) required |= 12;
    if (hasPort(r, TB_TYPE_DP_HDMI_IN)) required |= 4;
    if (hasPort(r, TB_TYPE_PCIE_UP) || hasPort(r, TB_TYPE_PCIE_DOWN)) required |= 16;
    if (hasPort(r, TB_TYPE_USB3_UP) || hasPort(r, TB_TYPE_USB3_DOWN)) required |= 2;
    c.read = true;
    c.allocated = (seen & required) == required;
    if (sw.vendor == 0x8087 && sw.device == 0x0b26 && c.main == 56) c.main = 18;
    return true;
}

// Refresh CS4 after bonding, which can change the buffer pool. Keep the
// original NFC value until the attempted write has a confirmed teardown.
template<class Reader> bool chargeVideo(Reader &io, Hop &h, unsigned protocols) {
    unsigned r = h.in >> 6, p = h.in & 63;
    const auto &sw = routers[r];
    auto &a = port(h.in);
    if (sw.usb4 && a.type != TB_TYPE_PORT) return true;
    uint32_t cs4;
    if (read(io, r, p, TB_CFG_PORT, ADP_CS_4, 1, &cs4) != ConfigRead::Ok) return false;
    unsigned total = (cs4 & ADP_CS_4_TOTAL_BUFFERS_MASK) >> ADP_CS_4_TOTAL_BUFFERS_SHIFT;
    unsigned old = cs4 & ADP_CS_4_NFC_BUFFERS_MASK, control = 2;
    if (sw.credits.allocated && a.usb4Cap) {
        uint32_t words[2];
        if (read(io, r, p, TB_CFG_HOPS, 0, 2, words) != ConfigRead::Ok) return false;
        tb_regs_hop ctl;
        __builtin_memcpy(&ctl, words, sizeof(ctl));
        if (ctl.initial_credits) control = ctl.initial_credits;
    }
    unsigned add = sw.credits.allocated ? sw.credits.main : total <= 2 ? 0 : total < 14 ? total - 2 : 12;
    unsigned reservedCredits = control;
    if (sw.credits.allocated) {
        if (protocols & Pcie) reservedCredits += sw.credits.pci;
        if ((protocols & Usb3) || hasInheritedUsb()) reservedCredits += sw.credits.usb;
        if (add) reservedCredits += (old / add + 1) * sw.credits.aux;
    }
    if (old + add + reservedCredits > total) return false;
    a.buffers = uint16_t(total);
    a.nfc = uint16_t(old);
    if (!add) return true;
    h.nfcBefore = uint16_t(old);
    h.nfcAdded = uint16_t(add);
    cs4 = (cs4 & ~ADP_CS_4_NFC_BUFFERS_MASK) | (old + add);
    if (!io.program(sw.route, p, TB_CFG_PORT, ADP_CS_4, 1, &cs4)) return false;
    a.nfc += uint16_t(add);
    return true;
}

bool hasInheritedUsb() const {
    for (unsigned i = 0; i < tunnelCount; ++i) if (tunnels[i].usb3) return true;
    return false;
}

template<class Reader> bool startDisplayPath(Reader &io, Tunnel &t, unsigned n, unsigned protocols) {
    const auto &path = t.path[n];
    const bool aux = n != 0;
    if (!aux) for (unsigned k = path.count; k; --k)
        if (!chargeVideo(io, hops[path.first+k-1], protocols)) return false;
    return programPath(io, path, aux ? Traffic::Aux : Traffic::Video);
}

enum class Traffic { Video = 1, Aux = 2, Pci = 3, Usb3 };

template<class Reader> bool programPath(Reader &io, const Path &path, Traffic traffic) {
    const bool flowControlled = traffic != Traffic::Video;
    for (unsigned k = 0; k < path.count; ++k) {
        auto &h = hops[path.first+k];
        unsigned r = h.in >> 6, p = h.in & 63, offset = 2 * h.inId;
        const auto &sw = routers[r];
        const bool lane = port(h.in).type == TB_TYPE_PORT;
        uint32_t words[2];
        if (read(io, r, p, TB_CFG_HOPS, offset, 2, words) != ConfigRead::Ok) return false;
        tb_regs_hop reg;
        __builtin_memcpy(&reg, words, sizeof(reg));
        // tb_path_activate writes hops in traffic order. Linux can clear
        // leftover entries it owns. An enabled entry outside our adopted
        // graph has an unknown owner and must keep forwarding.
        if (reg.enable || reg.pending) return false;
        reg.next_hop = h.outId;
        reg.out_port = h.out & 63;
        reg.pmps = routers[0].version >= 2 && sw.version >= 2 && lane && port(h.out).type == TB_TYPE_PORT;
        reg.unknown1 = reg.unknown2 = reg.unknown3 = 0;
        reg.enable = true;
        reg.weight = traffic == Traffic::Usb3 ? 2 : 1;
        reg.priority = traffic == Traffic::Usb3 ? 3 : static_cast<unsigned>(traffic);
        reg.drop_packages = reg.counter_enable = reg.egress_shared_buffer = false;
        reg.counter = 0x7ff;
        reg.egress_fc = flowControlled && k + 1 < path.count;
        if (lane || !sw.usb4) {
            unsigned credits = h.credits;
            if (traffic == Traffic::Aux) credits = lane && sw.credits.allocated ? sw.credits.aux : 1;
            if (credits > 127) return false;
            reg.initial_credits = credits;
            reg.ingress_fc = flowControlled;
            reg.ingress_shared_buffer = false;
        }
        h.credits = uint8_t(reg.initial_credits);
        __builtin_memcpy(words, &reg, sizeof(reg));
        h.programmed = true;
        if (!io.program(sw.route, p, TB_CFG_HOPS, offset, 2, words)) return false;
    }
    return true;
}

static unsigned dpRate(unsigned cap) { return (cap & DP_COMMON_CAP_RATE_MASK) >> DP_COMMON_CAP_RATE_SHIFT; }
static unsigned dpWidth(unsigned cap) { return (cap & DP_COMMON_CAP_LANES_MASK) >> DP_COMMON_CAP_LANES_SHIFT; }
static unsigned dpPayload(unsigned rate, unsigned width) {
    constexpr unsigned rates[] = {1620, 2700, 5400, 8100};
    return rate <= 3 && width <= 2 ? (rates[rate] << width) * 8 / 10 : 0;
}

// tb_dp_xchg_caps. Wait for the OUT's CM handshake before exchanging caps.
// The sink-facing Titan Ridge adapter requires LTTPR_NS for reliable AUX.
template<class Reader> bool exchangeDisplayCaps(Reader &io, const Tunnel &t, unsigned limit) {
    unsigned out = t.dst, r = out >> 6, p = out & 63;
    unsigned inCap = port(t.src).cap, outCap = port(out).cap;
    if (!update(io, out, TB_CFG_PORT, outCap + DP_STATUS_CTRL, 0, DP_STATUS_CTRL_UF | DP_STATUS_CTRL_CMHS) ||
        !poll(io, 3000, [&](bool &done) {
            uint32_t value;
            if (read(io, r, p, TB_CFG_PORT, outCap + DP_STATUS_CTRL, 1, &value) != ConfigRead::Ok) return false;
            done = !(value & DP_STATUS_CTRL_CMHS);
            return true;
        })) return false;
    uint32_t source, sink;
    if (read(io, 0, t.src, TB_CFG_PORT, inCap + DP_LOCAL_CAP, 1, &source) != ConfigRead::Ok ||
        read(io, r, p, TB_CFG_PORT, outCap + DP_LOCAL_CAP, 1, &sink) != ConfigRead::Ok) return false;
    unsigned bandwidth = dpPayload(dpRate(sink), dpWidth(sink));
    if (!bandwidth || !dpPayload(dpRate(source), dpWidth(source))) return false;
    if (bandwidth > limit) {
        // tb_dp_reduce_bandwidth prefers four lanes at an equal payload.
        const unsigned modes[][2] = {{3,2},{2,2},{3,1},{1,2},{2,1},{3,0},
                                      {0,2},{2,0},{1,1},{0,1},{1,0},{0,0}};
        bool fits = false;
        for (auto &mode : modes) {
            unsigned rate = mode[0], width = mode[1];
            if (rate > dpRate(source) || rate > dpRate(sink) || width > dpWidth(source) ||
                width > dpWidth(sink) || dpPayload(rate, width) > limit) continue;
            sink = (sink & ~(DP_COMMON_CAP_RATE_MASK | DP_COMMON_CAP_LANES_MASK)) |
                   (rate << DP_COMMON_CAP_RATE_SHIFT) | (width << DP_COMMON_CAP_LANES_SHIFT);
            fits = true;
            break;
        }
        if (!fits) return false;
    }
    if (routers[r].titanRidge()) sink |= DP_COMMON_CAP_LTTPR_NS;
    if (!io.program(routers[r].route, p, TB_CFG_PORT, outCap + DP_REMOTE_CAP, 1, &source) ||
        !io.program(0, t.src, TB_CFG_PORT, inCap + DP_REMOTE_CAP, 1, &sink)) return false;
    // TDM0 is domain zero. Xe uses fixed bandwidth, so leave CMMS clear.
    if (source & DP_COMMON_CAP_BW_MODE)
        return update(io, t.src, TB_CFG_PORT, inCap + ADP_DP_CS_2,
                      ADP_DP_CS_2_CM_ID_MASK | ADP_DP_CS_2_CMMS, 0);
    return true;
}

template<class Reader> bool setDisplayEndpoint(Reader &io, Tunnel &t, bool destination, bool enable) {
    unsigned key = destination ? t.dst : t.src, r = key >> 6, p = key & 63;
    const auto &sw = routers[r];
    if (!enable && sw.usb4) return true; // Fixed DP HopIDs on USB4 adapters.
    uint32_t words[2];
    if (read(io, r, p, TB_CFG_PORT, port(key).cap, 2, words) != ConfigRead::Ok) return false;
    if (enable) words[0] |= DpEnabled;
    else {
        words[0] = (words[0] & ~ADP_DP_CS_0_VIDEO_HOPID_MASK) |
                   (TB_DP_VIDEO_HOPID << ADP_DP_CS_0_VIDEO_HOPID_SHIFT);
        words[1] = (words[1] & ~(ADP_DP_CS_1_AUX_TX_HOPID_MASK | ADP_DP_CS_1_AUX_RX_HOPID_MASK)) |
                    TB_DP_AUX_TX_HOPID | (TB_DP_AUX_RX_HOPID << ADP_DP_CS_1_AUX_RX_HOPID_SHIFT);
    }
    t.endpointWrites |= 1U << unsigned(destination);
    return io.program(sw.route, p, TB_CFG_PORT, port(key).cap, 2, words);
}

enum class DisplayResult { Active, Busy, ReceiverTimeout, Failed };

// The deadline matches tb_dp_dprx_work. Both config completion and the
// delay release the NHI gate, so an unplug can cancel the old generation.
template<class Reader> DisplayResult finishDisplay(Reader &io, Tunnel &t, unsigned available) {
    uint32_t common;
    uint64_t deadline = io.milliseconds() + 12000;
    for (;;) {
        if (read(io, 0, t.src, TB_CFG_PORT, port(t.src).cap + DP_COMMON_CAP, 1, &common) != ConfigRead::Ok)
            return DisplayResult::Failed;
        if (common & DP_COMMON_CAP_DPRX_DONE) break;
        if (io.milliseconds() >= deadline) return DisplayResult::ReceiverTimeout;
        if (!io.pause(50)) return DisplayResult::Failed;
    }
    uint32_t out[3];
    if (read(io, 0, t.src, TB_CFG_PORT, port(t.src).cap, 1, &port(t.src).cs0) != ConfigRead::Ok ||
        read(io, t.dst >> 6, t.dst & 63, TB_CFG_PORT, port(t.dst).cap, 3, out) != ConfigRead::Ok)
        return DisplayResult::Failed;
    port(t.dst).cs0 = out[0];
    port(t.dst).cs2 = out[2];
    t.commonCap = common;
    t.dprxDone = true;
    t.dpMbps = dpPayload(dpRate(common), dpWidth(common));
    if ((port(t.src).cs0 & out[0] & DpEnabled) != DpEnabled || !(out[2] & ADP_DP_CS_2_HPD) ||
        !t.dpMbps || t.dpMbps > available) return DisplayResult::Failed;
    return DisplayResult::Active;
}

// Retries use absolute NFC targets. If an unplug canceled a write, the next
// reconciliation first identifies the departed subtree and skips those hops.
template<class Reader> bool undoDisplay(Reader &io, Tunnel &t, unsigned gone) {
    if (!undoEndpoints(io, t, gone) || !undoHops(io, t, gone)) return false;
    const auto &video = t.path[0];
    for (unsigned k = 0; k < video.count; ++k) {
        auto &h = hops[video.first+k];
        if (!h.nfcAdded || (gone & (1U << (h.in >> 6)))) continue;
        if (!t.incomplete && port(h.in).nfc < h.nfcAdded) return false;
        unsigned target = t.incomplete ? h.nfcBefore : port(h.in).nfc - h.nfcAdded;
        if (!update(io, h.in, TB_CFG_PORT, ADP_CS_4, ADP_CS_4_NFC_BUFFERS_MASK, target)) return false;
        port(h.in).nfc = uint16_t(target);
        h.nfcAdded = 0;
    }
    if (t.allocationUnconfirmed) {
        // An interrupted ALLOC can still complete busy. Only its matching
        // success authorizes DEALLOC of this shared display resource.
        uint32_t status;
        if (!poll(io, 500, [&](bool &done) {
            if (io(0, 0, TB_CFG_SWITCH, ROUTER_CS_26, 1, &status) != ConfigRead::Ok) return false;
            done = !(status & ROUTER_CS_26_OV);
            return true;
        })) return false;
        t.resource = (status & ROUTER_CS_26_OPCODE_MASK) == USB4_SWITCH_OP_ALLOC_DP_RESOURCE &&
                     !(status & (ROUTER_CS_26_ONS | ROUTER_CS_26_STATUS_MASK));
        t.allocationUnconfirmed = false;
    }
    if (t.resource && !releaseDisplay(io, t)) return false;
    t.resource = false;
    return true;
}

template<class Reader> DisplayResult activateDisplay(Reader &io, Tunnel &t, unsigned protocols) {
    uint32_t status;
    displayState = "DP path reservation";
    if (!planPath(t, false, TB_DP_VIDEO_HOPID) || !planPath(t, false, TB_DP_AUX_TX_HOPID) ||
        !planPath(t, true, TB_DP_AUX_RX_HOPID)) return DisplayResult::Failed;
    displayState = "DP bandwidth admission";
    if (!releaseUsbForDisplay(io, t, protocols)) return DisplayResult::Failed;
    unsigned available = displayBandwidth(t, protocols);
    t.group = displayGroup(t);
    if (!available || !t.group) return DisplayResult::Failed;
    displayState = "DP IN allocation";
    if (!routerOp(io, 0, USB4_SWITCH_OP_ALLOC_DP_RESOURCE, t.src, status, &t.allocationUnconfirmed))
        return DisplayResult::Failed;
    t.allocationUnconfirmed = false;
    if (!(status & ROUTER_CS_26_ONS)) {
        if (status & ROUTER_CS_26_STATUS_MASK) return DisplayResult::Busy;
        t.resource = true;
    }
    displayState = "DP buffer allocation preferences";
    const auto &video = t.path[0];
    for (unsigned k = 0; k < video.count; ++k)
        if (!routerCreditPolicy(io, hops[video.first+k].in >> 6)) return DisplayResult::Failed;
    displayState = "DP capability exchange";
    if (!exchangeDisplayCaps(io, t, available)) return DisplayResult::Failed;
    // tb_tunnel_activate programs video, AUX TX and AUX RX in array order.
    // The adapter enables below expose traffic only after every hop exists.
    const char *const paths[] = {"DP video setup", "DP AUX TX setup", "DP AUX RX setup"};
    for (unsigned n = 0; n < t.paths; ++n) {
        displayState = paths[n];
        if (!startDisplayPath(io, t, n, protocols)) return DisplayResult::Failed;
    }
    displayState = "DP adapter enable";
    if (!setDisplayEndpoint(io, t, false, false) || !setDisplayEndpoint(io, t, true, false) ||
        !setDisplayEndpoint(io, t, false, true) || !setDisplayEndpoint(io, t, true, true)) return DisplayResult::Failed;
    displayState = "DP receiver handshake";
    return finishDisplay(io, t, available);
}

// Called on the topology worker after the new graph commits. The provisional
// receipt stays with that graph across interrupted writes and failed cleanup.
// This Surface has one xe display consumer; inherited clients retain their
// reservations and the bandwidth-mode owner's pending request takes priority.
template<class Reader> bool connectDisplay(Reader &io, unsigned protocols, unsigned epoch) {
    if (!(protocols & Dp) || !routers[0].usb4) return true;
    for (unsigned i = 0; i < tunnelCount; ++i)
        if ((tunnels[i].dp && tunnels[i].created) || tunnels[i].dpRequest) return !unfinishedTunnel();
    if (tunnelCount == MaxTunnels) return true;
    bool receiverTimedOut = false;
    for (unsigned r = 1; r < routerCount; ++r) {
        const auto &sw = routers[r];
        if (!sw.usb4 && !sw.titanRidge()) continue;
        for (unsigned p = 1; p <= sw.maxPort; ++p) {
            const unsigned dst = (r << 6) | p;
            auto &out = port(dst);
            if (out.type != TB_TYPE_DP_HDMI_OUT || out.dpUnavailable || (out.cs0 & DpEnabled)) continue;
            if (read(io, r, p, TB_CFG_PORT, out.cap + ADP_DP_CS_2, 1, &out.cs2) != ConfigRead::Ok)
                return false;
            if (!(out.cs2 & ADP_DP_CS_2_HPD)) continue;
            for (unsigned src = 1; src <= routers[0].maxPort; ++src) {
                auto &in = port(src);
                if (in.type != TB_TYPE_DP_HDMI_IN || in.dpUnavailable || (in.cs0 & DpEnabled)) continue;
                uint32_t status;
                if (!routerOp(io, 0, USB4_SWITCH_OP_QUERY_DP_RESOURCE, src, status)) return false;
                if (!(status & ROUTER_CS_26_ONS) && (status & ROUTER_CS_26_STATUS_MASK)) continue;
                auto &t = tunnels[tunnelCount++];
                t = {};
                t.dp = t.created = t.incomplete = true;
                t.src = uint16_t(src);
                t.dst = uint16_t(dst);
                t.epoch = epoch;
                unsigned first = hopCount;
                auto result = activateDisplay(io, t, protocols);
                if (result == DisplayResult::Active) {
                    t.incomplete = false;
                    displayPeers.remember(sw);
                    ++routers[0].dpEndpoints;
                    ++routers[r].dpEndpoints;
                    displayState = "active";
                    return true;
                }
                if (result == DisplayResult::ReceiverTimeout) {
                    // tb_dp_resource_unavailable waits for a fresh IN plug.
                    // A different sink attachment can also retry this IN.
                    in.dpTimeoutOut = uint16_t(dst);
                    in.dpUnavailable = receiverTimedOut = true;
                    displayState = "DPRX timeout";
                }
                if (!io.current() || !undoDisplay(io, t, 0)) return false;
                port(t.src).cs0 &= ~DpEnabled;
                port(t.dst).cs0 &= ~DpEnabled;
                hopCount = first;
                --tunnelCount;
                if (result == DisplayResult::Failed) return false;
            }
            if (!receiverTimedOut) displayState = "no available DP IN";
        }
    }
    return !receiverTimedOut;
}

// A lost config reply can follow an applied write. Keep its receipt until
// the reachable endpoint or hop confirms disable, including across rescans.
template<class Reader> bool undoEndpoints(Reader &io, Tunnel &t, unsigned gone) {
    for (unsigned end = 0; end < 2; ++end) {
        unsigned key = end ? t.dst : t.src;
        if ((t.endpointWrites & (1U << end)) && !(gone & (1U << (key >> 6)))) {
            if (!disableEndpoint(io, key, t)) return false;
            // Returning TXHC bandwidth while a surviving PE still forwards
            // traffic would let a new display claim the same bandwidth.
            auto &a = port(key);
            if (t.usb3 && (read(io, key >> 6, key & 63, TB_CFG_PORT, a.cap, 1, &a.cs0) != ConfigRead::Ok ||
                           (a.cs0 & ADP_USB3_CS_0_PE))) return false;
        }
        t.endpointWrites &= ~(1U << end);
    }
    return true;
}

template<class Reader> bool undoHops(Reader &io, Tunnel &t, unsigned gone) {
    for (unsigned n = 0; n < t.paths; ++n) {
        const auto &path = t.path[n];
        for (unsigned k = 0; k < path.count; ++k) {
            auto &h = hops[path.first+k];
            if (h.programmed && !(gone & (1U << (h.in >> 6))) && !disableHop(io, h, t.usb3)) return false;
            h.programmed = false;
        }
    }
    return true;
}
