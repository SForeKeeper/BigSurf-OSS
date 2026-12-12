// USB4 extends a dock's USB bus with one adapter pair per cable. Only the
// first pair negotiates bandwidth with TXHC. All operations run inside the
// topology worker's attachment epoch, including rollback after a lost reply.
unsigned usbPort(unsigned r, tb_port_type type, unsigned index = 0) const {
    const auto &sw = routers[r];
    for (unsigned p = 1; p <= sw.maxPort; ++p) {
        if (sw.ports[p].type != type) continue;
        if (!index) return (r << 6) | p;
        --index;
    }
    return 0;
}

unsigned usbDown(unsigned lane) const {
    return usbPort(lane >> 6, TB_TYPE_USB3_DOWN, pciConnector(lane));
}

static constexpr uint32_t UsbFields = ADP_USB3_CS_2_AUBW_MASK | ADP_USB3_CS_2_ADBW_MASK;
static unsigned smaller(unsigned a, unsigned b) { return a < b ? a : b; }

// Keep allocation arithmetic in kb/s. Each count represents 512 bits per
// 125 us microframe, shifted by CS3. The hardware fields are 12 bits wide.
struct UsbQuota {
    unsigned up, down, scale;
};
static uint64_t usbKbps(unsigned count, unsigned scale) {
    if (!count) return 0;
    // One count at scale 15 already exceeds the 120 Gb/s fabric maximum.
    return scale < 15 ? uint64_t(count) * (4096ULL << scale) : 121000000;
}

unsigned usbChargeMbps(const Tunnel &t, unsigned rootLane, unsigned protocols, bool upstream) const {
    const uint64_t kbps = usbKbps(upstream ? t.usbUp : t.usbDown, t.usbScale);
    unsigned mbps = unsigned((kbps * ((protocols & Pcie) ? 3 : 2) + 1999) / 2000);
    if (port(rootLane).speed == LANE_ADP_CS_1_CURRENT_SPEED_GEN4 && mbps < 3000) mbps = 3000;
    return mbps;
}

static UsbQuota encodeUsbQuota(unsigned up, unsigned down, unsigned ceilingUp, unsigned ceilingDown) {
    unsigned unit = 4096, scale = 0;
    while ((up > 4095 * unit || down > 4095 * unit)) { unit *= 2; ++scale; }
    return {smaller((up + unit - 1) / unit, ceilingUp / unit),
            smaller((down + unit - 1) / unit, ceilingDown / unit), scale};
}

unsigned rootUsbLane(unsigned router) const {
    while (routers[router].parentLane >> 6) router = routers[router].parentLane >> 6;
    return routers[router].parentLane;
}

// The first-hop allocation competes with DP at the 2:1 USB3/PCIe arbitration
// weight. Bound it by slower live USB3 links and the shared display paths
// so admitting the trunk's quota also leaves room for their reservations.
unsigned usbCeiling(const Tunnel &t, unsigned protocols, bool upstream, unsigned addingLane) const {
    const unsigned lane = rootUsbLane(t.dst >> 6);
    unsigned free = linkFreeMbps(lane, protocols, upstream, t);
    if (addingLane) free = smaller(free, linkFreeMbps(addingLane, protocols, upstream, t));
    for (unsigned i = 0; i < tunnelCount; ++i) {
        const auto &usb = tunnels[i];
        if (usb.usb3 && (usb.src >> 6) && !usb.incomplete && !usb.retiring && rootUsbLane(usb.dst >> 6) == lane) {
            const auto &path = usb.path[0];
            for (unsigned k = 0; k + 1 < path.count; ++k)
                free = smaller(free, linkFreeMbps(hops[path.first+k].out, protocols, upstream, t));
        }
        const auto &dp = tunnels[i];
        if (!dp.dp || !dp.dpMbps) continue;
        const auto &video = dp.path[0];
        if (!onDownstreamLink(hops[video.first].out, lane)) continue;
        for (unsigned k = 1; k + 1 < video.count; ++k)
            free = smaller(free, linkFreeMbps(hops[video.first+k].out, protocols, upstream, t));
    }
    // tb_usb3_consumed_bandwidth charges at least 3 Gb/s on Gen4.
    if (port(lane).speed == LANE_ADP_CS_1_CURRENT_SPEED_GEN4 && free < 3000) return 0;
    return (protocols & Pcie) ? free * 2000 / 3 : free * 1000;
}

template<class Reader, class Action> bool withUsbCm(Reader &io, Tunnel &t, Action action) {
    t.usbCmPending = true;
    const bool ok = usbCm(io, t.src, true) && action();
    t.usbCmPending = !io.cleanup(0, [&] { return usbCm(io, t.src, false); });
    return ok && !t.usbCmPending;
}

// usb4_usb3_port_write_allocated_bandwidth writes the scale before the two
// allocations. The old fields remain in the receipt until PE and both paths
// are down. A write timeout can mean that either value reached the router.
template<class Reader> bool writeUsbQuota(Reader &io, Tunnel &t, UsbQuota q, uint32_t cs2) {
    uint32_t words[] = {(cs2 & ~UsbFields) | q.up | (q.down << ADP_USB3_CS_2_ADBW_SHIFT), q.scale};
    unsigned off = port(t.src).cap + ADP_USB3_CS_2;
    t.usbQuotaUncertain = true;
    if (!io.program(0, t.src, TB_CFG_PORT, off + 1, 1, words + 1) ||
        !io.program(0, t.src, TB_CFG_PORT, off, 1, words)) return false;
    uint32_t actual[2];
    if (read(io, 0, t.src, TB_CFG_PORT, off, 2, actual) != ConfigRead::Ok ||
        ((actual[0] ^ words[0]) & UsbFields) || (actual[1] & ADP_USB3_CS_3_SCALE_MASK) != q.scale)
        return false;
    t.usbUp = q.up;
    t.usbDown = q.down;
    t.usbScale = q.scale;
    t.usbQuotaUncertain = false;
    return true;
}

template<class Reader> bool sizeUsb(Reader &io, Tunnel &t, unsigned protocols, bool release, unsigned addingLane = 0) {
    const unsigned limitUp = usbCeiling(t, protocols, true, addingLane);
    const unsigned limitDown = usbCeiling(t, protocols, false, addingLane);
    const unsigned target = (release ? smaller(900, t.usbMaxMbps) : t.usbMaxMbps) * 1000;
    const UsbQuota prior {t.usbUp, t.usbDown, t.usbScale};
    const uint64_t priorUp = usbKbps(prior.up, prior.scale), priorDown = usbKbps(prior.down, prior.scale);
    // Reclaim only grows an active quota. Release normally only shrinks it,
    // but may need a higher quota if xHCI reports larger live consumption.
    if (!release && (priorUp > limitUp || priorDown > limitDown)) return false;
    unsigned up = smaller(target, limitUp), down = smaller(target, limitDown);
    if (release) {
        if (priorUp < up) up = unsigned(priorUp);
        if (priorDown < down) down = unsigned(priorDown);
    }
    const auto q = encodeUsbQuota(up, down, limitUp, limitDown);
    if (!t.incomplete && !release && usbKbps(q.up, q.scale) <= priorUp && usbKbps(q.down, q.scale) <= priorDown)
        return true;
    return withUsbCm(io, t, [&] {
        uint32_t words[3];
        if (read(io, 0, t.src, TB_CFG_PORT, port(t.src).cap + ADP_USB3_CS_1, 3, words) != ConfigRead::Ok)
            return false;
        const unsigned scale = words[2] & ADP_USB3_CS_3_SCALE_MASK;
        const unsigned usedUp = words[0] & ADP_USB3_CS_1_CUBW_MASK;
        const unsigned usedDown = (words[0] & ADP_USB3_CS_1_CDBW_MASK) >> ADP_USB3_CS_1_CDBW_SHIFT;
        const UsbQuota observed {words[1] & ADP_USB3_CS_2_AUBW_MASK,
                                 (words[1] & ADP_USB3_CS_2_ADBW_MASK) >> ADP_USB3_CS_2_ADBW_SHIFT, scale};
        uint64_t minUp = usbKbps(usedUp, scale), minDown = usbKbps(usedDown, scale);
        if (!release && !t.incomplete) {
            const auto currentUp = usbKbps(observed.up, scale), currentDown = usbKbps(observed.down, scale);
            if (currentUp > minUp) minUp = currentUp;
            if (currentDown > minDown) minDown = currentDown;
        }
        if (minUp > limitUp || minDown > limitDown) return false;
        const auto actual = encodeUsbQuota(up < minUp ? unsigned(minUp) : up,
                                           down < minDown ? unsigned(minDown) : down, limitUp, limitDown);
        const unsigned quantum = 4096U << actual.scale;
        if (!actual.up || !actual.down || actual.up * quantum < minUp || actual.down * quantum < minDown)
            return false;
        if (!t.incomplete && actual.up == observed.up && actual.down == observed.down && actual.scale == scale)
            return true;
        if (!t.usbRestore) {
            t.usbOriginalFields = words[1] & UsbFields;
            t.usbOriginalScale = scale;
            t.usbRestore = true;
        }
        if (writeUsbQuota(io, t, actual, words[1])) return true;
        // A lost CS2 reply can leave the new scale paired with either set
        // of counts. Restore the live image under HCA while it is reachable.
        if (!t.incomplete && io.current()) writeUsbQuota(io, t, observed, words[1]);
        return false;
    });
}

// Preserve firmware-owned allocations at the boot boundary. For a tunnel
// created here tb_usb3_release_unused_bandwidth leaves 900 Mb/s or the live
// isochronous consumption, whichever is larger, during display admission.
template<class Reader> bool releaseUsbForDisplay(Reader &io, const Tunnel &dp, unsigned protocols) {
    unsigned lane = hops[dp.path[0].first].out;
    for (unsigned i = 0; i < tunnelCount; ++i) {
        auto &t = tunnels[i];
        if (!t.usb3 || !t.created || (t.src >> 6) || !onDownstreamLink(routers[t.dst >> 6].parentLane, lane))
            continue;
        if (!sizeUsb(io, t, protocols, true)) {
            t.retiring = t.usbQuotaUncertain || t.usbCmPending;
            return false;
        }
    }
    return true;
}

template<class Reader> bool undoUsb(Reader &io, Tunnel &t, unsigned gone) {
    if (!undoEndpoints(io, t, gone) || !undoHops(io, t, gone)) return false;
    if (t.usbRestore) {
        const unsigned old = t.usbOriginalFields;
        UsbQuota original {old & ADP_USB3_CS_2_AUBW_MASK, old >> ADP_USB3_CS_2_ADBW_SHIFT, t.usbOriginalScale};
        if (!withUsbCm(io, t, [&] {
            uint32_t cs2;
            return read(io, 0, t.src, TB_CFG_PORT, port(t.src).cap + ADP_USB3_CS_2, 1, &cs2) == ConfigRead::Ok &&
                   writeUsbQuota(io, t, original, cs2);
        })) return false;
        t.usbRestore = false;
    } else if (t.usbCmPending) {
        if (!usbCm(io, t.src, false)) return false;
        t.usbCmPending = false;
    }
    return true;
}

// usbRoundTrip bounds config transactions for two routers, including hop,
// PE and quota readback. A duplicate reconciliation has a zero I/O budget.
template<class Reader> bool activateUsb(Reader &io, Tunnel &t, unsigned protocols) {
    usbState = "USB3 path reservation";
    if (!planPath(t, false, TB_USB3_HOPID) || !planPath(t, true, TB_USB3_HOPID)) return false;
    usbState = "USB3 credits";
    for (unsigned n = 0; n < t.paths; ++n) {
        const auto &path = t.path[n];
        for (unsigned k = 0; k < path.count; ++k) {
            auto &h = hops[path.first+k];
            const auto &a = port(h.in);
            if (a.type != TB_TYPE_PORT) { h.credits = 7; continue; }
            unsigned r = h.in >> 6;
            if (!routerCreditPolicy(io, r)) return false;
            const auto &policy = routers[r].credits;
            unsigned credits = policy.allocated ? policy.usb : (a.width >= 2 ? 32 : 16);
            if (credits > 127) return false;
            h.credits = uint8_t(credits);
        }
    }
    const unsigned keys[] = {t.src, t.dst};
    if (!(t.src >> 6)) {
        usbState = "USB3 first-hop allocation";
        t.usbMaxMbps = 18000;
        for (auto key : keys) {
            uint32_t cs4;
            if (read(io, key >> 6, key & 63, TB_CFG_PORT, port(key).cap + ADP_USB3_CS_4, 1, &cs4) != ConfigRead::Ok)
                return false;
            if (((cs4 & ADP_USB3_CS_4_MSLR_MASK) >> ADP_USB3_CS_4_MSLR_SHIFT) != ADP_USB3_CS_4_MSLR_20G)
                t.usbMaxMbps = 9000;
        }
        if (!sizeUsb(io, t, protocols, false)) return false;
    }
    usbState = "USB3 path activation";
    for (unsigned n = 0; n < t.paths; ++n)
        if (!programPath(io, t.path[n], Traffic::Usb3)) return false;
    // A router may acknowledge a config write but leave the entry disabled.
    // Sample the forwarding entries before either PE can expose the dock.
    for (unsigned n = 0; n < t.paths; ++n) {
        const auto &path = t.path[n];
        for (unsigned k = 0; k < path.count; ++k) {
            const auto &h = hops[path.first+k];
            uint32_t words[2];
            if (read(io, h.in >> 6, h.in & 63, TB_CFG_HOPS, 2 * h.inId, 2, words) != ConfigRead::Ok)
                return false;
            tb_regs_hop reg;
            __builtin_memcpy(&reg, words, sizeof(reg));
            if (!reg.enable || reg.out_port != (h.out & 63) || reg.next_hop != h.outId) return false;
        }
    }
    usbState = "USB3 adapter enable";
    for (unsigned end = 0; end < 2; ++end) {
        const unsigned key = keys[end];
        auto &a = port(key);
        uint32_t word = ADP_USB3_CS_0_PE | ADP_USB3_CS_0_V;
        t.endpointWrites |= 1U << end;
        if (!io.program(routers[key >> 6].route, key & 63, TB_CFG_PORT, a.cap, 1, &word) ||
            read(io, key >> 6, key & 63, TB_CFG_PORT, a.cap, 1, &a.cs0) != ConfigRead::Ok ||
            !(a.cs0 & ADP_USB3_CS_0_PE)) return false;
    }
    return true;
}

// The gated worker visits parents first, after DP admission. usbEligible is
// set when the CM configures UTO on a USB4 link below a mapped TXHC connector.
// A chain can extend only through a parent with a complete upstream tunnel.
template<class Reader> bool connectUsb(Reader &io, unsigned protocols, unsigned epoch) {
    if (!(protocols & Usb3)) return true;
    Tunnel *incoming[MaxRouters] {}, *firstHop[MaxRouters] {};
    const char *failure = nullptr;
    for (unsigned i = 0; i < tunnelCount; ++i) {
        auto &t = tunnels[i];
        if (t.usb3 && !t.incomplete && !t.retiring) incoming[t.dst >> 6] = &t;
    }
    for (unsigned r = 1; r < routerCount; ++r) {
        const auto &sw = routers[r];
        unsigned lane = sw.parentLane, parent = lane >> 6;
        if (auto *t = incoming[r]) {
            const unsigned source = t->src >> 6;
            firstHop[r] = source ? firstHop[source] : t;
            continue;
        }
        if (!sw.usbEligible || (parent && !firstHop[parent])) continue;
        const unsigned down = usbDown(lane);
        const unsigned up = usbPort(r, TB_TYPE_USB3_UP);
        if (!down || !up || ((port(up).cs0 | port(down).cs0) & ADP_USB3_CS_0_PE)) continue;
        if (tunnelCount == MaxTunnels) return fail("USB3 tunnel inventory full");
        if (parent) {
            auto &root = *firstHop[parent];
            const unsigned rootLane = rootUsbLane(parent);
            // Linux releases idle first-hop bandwidth before extending the
            // chain. If the current charge fits the new cable, TXHC can keep
            // its quota. Firmware-owned quotas can only take this fast path.
            if (usbChargeMbps(root, rootLane, protocols, true) > linkFreeMbps(lane, protocols, true, root) ||
                usbChargeMbps(root, rootLane, protocols, false) > linkFreeMbps(lane, protocols, false, root)) {
                if (!root.created || !sizeUsb(io, root, protocols, true, lane)) {
                    root.retiring = root.usbQuotaUncertain || root.usbCmPending;
                    if (!io.current() || root.retiring) return false;
                    failure = "USB3 extension bandwidth unavailable";
                    continue;
                }
            }
        }
        auto &t = tunnels[tunnelCount++];
        t = {};
        t.usb3 = t.created = t.incomplete = true;
        t.src = uint16_t(down);
        t.dst = uint16_t(up);
        t.epoch = epoch;
        unsigned first = hopCount;
        if (!activateUsb(io, t, protocols)) {
            if (!io.current() || !undoUsb(io, t, 0)) return false;
            port(up).cs0 &= ~ADP_USB3_CS_0_PE;
            port(down).cs0 &= ~ADP_USB3_CS_0_PE;
            hopCount = first;
            --tunnelCount;
            failure = usbState;
            continue;
        }
        t.incomplete = false;
        firstHop[r] = parent ? firstHop[parent] : &t;
        usbState = "active";
    }
    // Reclaim after DP admission, after a new extension or its clean
    // rollback, and after either consumer disappears from the inventory.
    for (unsigned i = 0; i < tunnelCount; ++i) {
        auto &t = tunnels[i];
        if (!t.usb3 || !t.created || (t.src >> 6) || t.incomplete || t.retiring) continue;
        if (sizeUsb(io, t, protocols, false)) continue;
        t.retiring = t.usbQuotaUncertain || t.usbCmPending;
        failure = usbState = "USB3 bandwidth reclaim failed";
        if (!io.current() || t.retiring) return false;
    }
    if (failure) usbState = failure;
    return !failure;
}
