// The gated topology worker extends the PCI hierarchy one parent/child
// pair at a time. IOPCIFamily owns the bridges and endpoint DMA mappings.
struct PciApprovals {
    uint64_t inherited[MaxRouters] {};
    unsigned count {};

    // Capture firmware authorization at the first boot inventory. A local
    // tunnel below an isolated router did not expose that router to the host.
    // Discovery visits parent sources first, so only extend a live boot chain.
    void capture(const BootFabric &f) {
        bool reachable[MaxRouters] {true};
        for (unsigned i = 0; i < f.tunnelCount; ++i) {
            const auto &t = f.tunnels[i];
            const unsigned src = t.src >> 6, dst = t.dst >> 6;
            if (!t.boot || t.dp || t.usb3 || !reachable[src]) continue;
            bool intact = true;
            for (unsigned r = dst; r != src; r = f.routers[r].parentLane >> 6) {
                const auto &sw = f.routers[r];
                intact &= r && !sw.fresh && !sw.reattached && sw.uid && sw.uid != UINT64_MAX;
                if (!r) break;
            }
            if (!intact) continue;
            reachable[dst] = true;
            for (unsigned r = dst; r != src; r = f.routers[r].parentLane >> 6) {
                const auto &sw = f.routers[r];
                if (!contains(sw.uid) && count < MaxRouters) inherited[count++] = sw.uid;
            }
        }
    }

    bool contains(uint64_t uid) const {
        for (unsigned i = 0; i < count; ++i) if (inherited[i] == uid) return true;
        return false;
    }
};

// usb4_port_index counts primary downstream lane adapters in port order.
// On the host the same ordinal selects the SSDT14 TDM0 TRP at 00:07.n.
unsigned pciConnector(unsigned key) const {
    const auto &sw = routers[key >> 6];
    unsigned index = 0;
    for (unsigned p = 1; p < (key & 63); ++p)
        if (sw.ports[p].type == TB_TYPE_PORT && !sw.ports[p].secondary && p != sw.up) ++index;
    return index;
}

// A firmware path can terminate beyond the first USB4 router. The root
// port still belongs to the first physical lane in that path.
unsigned pciTrp(const Tunnel &t) const {
    unsigned r = t.dst >> 6;
    while (routers[r].parentLane >> 6) r = routers[r].parentLane >> 6;
    return pciConnector(routers[r].parentLane);
}

unsigned pciDown(unsigned lane) const {
    const unsigned parent = lane >> 6;
    const auto &sw = routers[parent];
    unsigned index = pciConnector(lane);
    for (unsigned p = 1; p <= sw.maxPort; ++p) {
        const auto &a = sw.ports[p];
        if (a.type != TB_TYPE_PCIE_DOWN) continue;
        // tb_find_pcie_down can fall back to an unrelated adapter. A USB4
        // host's other adapter exposes a different macOS PCI hierarchy.
        if (sw.usb4 && index) { --index; continue; }
        if (!(a.cs0 & ADP_PCIE_CS_0_PE)) return (parent << 6) | p;
        if (sw.usb4) break;
    }
    return 0;
}

// tb_available_credits reserves the control path, possible USB3 and whole
// DP streams. An adopted DP tunnel keeps its actual NFC and AUX allocations
// even when _OSC grants PCIe without granting new DP tunnels.
template<class Reader> bool pciCredits(Reader &io, Hop &h, unsigned protocols) {
    const auto &a = port(h.in);
    if (a.type != TB_TYPE_PORT) { h.credits = 7; return true; }
    const unsigned r = h.in >> 6, p = h.in & 63;
    const auto &c = routers[r].credits;
    if (!routerCreditPolicy(io, r)) return false;
    if (!c.allocated) { h.credits = a.width >= 2 ? 32 : 16; return true; }

    uint32_t cs4;
    if (read(io, r, p, TB_CFG_PORT, ADP_CS_4, 1, &cs4) != ConfigRead::Ok) return false;
    unsigned total = (cs4 & ADP_CS_4_TOTAL_BUFFERS_MASK) >> ADP_CS_4_TOTAL_BUFFERS_SHIFT;
    unsigned control = 2;
    if (a.usb4Cap) {
        uint32_t words[2];
        if (read(io, r, p, TB_CFG_HOPS, 0, 2, words) != ConfigRead::Ok) return false;
        tb_regs_hop hop;
        __builtin_memcpy(&hop, words, sizeof(hop));
        if (hop.initial_credits) control = hop.initial_credits;
    }
    unsigned usb = ((protocols & Usb3) || hasInheritedUsb()) ? c.usb : 0;
    if (total < control + usb) return false;
    unsigned available = total - control - usb;
    unsigned stream = c.main + c.aux;
    unsigned dp = 0;
    if ((protocols & Dp) && stream && available > c.pci)
        dp = (available - c.pci) / stream * stream;
    unsigned nfc = cs4 & ADP_CS_4_NFC_BUFFERS_MASK;
    unsigned usedDp = nfc;
    for (unsigned i = 0; i < tunnelCount; ++i) {
        const auto &t = tunnels[i];
        if (!t.dp) continue;
        for (unsigned n = 1; n < t.paths; ++n) {
            const auto &path = t.path[n];
            for (unsigned k = 0; k < path.count; ++k) {
                const auto &aux = hops[path.first+k];
                if (aux.in == h.in) usedDp += aux.credits;
            }
        }
    }
    if (usedDp > dp) dp = usedDp;
    if (dp > available) return false;
    available -= dp;
    unsigned credits = available < c.pci ? available : c.pci;
    if (credits < 6 || credits > 127) return false;
    h.credits = uint8_t(credits);
    return true;
}

// tb_pci_pre_activate waits up to 500 ms for USB4 LTSSM Detect. Only
// the adapter status register participates in this poll.
template<class Reader> bool pciDetect(Reader &io, unsigned key) {
    if (!routers[key >> 6].usb4) return true;
    return poll(io, 500, [&](bool &done) {
        uint32_t value;
        if (read(io, key >> 6, key & 63, TB_CFG_PORT, port(key).cap, 1, &value) != ConfigRead::Ok ||
            (value & ADP_PCIE_CS_0_PE)) return false;
        done = !(value & ADP_PCIE_CS_0_LTSSM_MASK);
        return true;
    });
}

template<class Reader> bool activatePci(Reader &io, Tunnel &t, unsigned protocols) {
    pciState = "PCIe path reservation";
    if (!planPath(t, false, TB_PCI_HOPID) || !planPath(t, true, TB_PCI_HOPID)) return false;
    pciState = "PCIe credits";
    for (const auto &path : t.path)
        for (unsigned k = 0; k < path.count; ++k)
            if (!pciCredits(io, hops[path.first+k], protocols)) return false;

    pciState = "PCIe LTSSM Detect";
    if (!pciDetect(io, t.src) || !pciDetect(io, t.dst)) return false;
    pciState = "PCIe path activation";
    if (!programPath(io, t.path[0], Traffic::Pci) || !programPath(io, t.path[1], Traffic::Pci)) return false;

    const auto &child = routers[t.dst >> 6];
    const unsigned keys[] = {t.src, t.dst};
    if (routers[t.src >> 6].version >= 2 && child.version >= 2 &&
        child.ports[child.up].speed == LANE_ADP_CS_1_CURRENT_SPEED_GEN4) {
        pciState = "PCIe extended encapsulation";
        for (unsigned end = 0; end < 2; ++end) {
            t.encapsulationWrites |= 1U << end;
            if (!update(io, keys[end], TB_CFG_PORT, port(keys[end]).cap + ADP_PCIE_CS_1, 0, ADP_PCIE_CS_1_EE))
                return false;
        }
    }

    // tb_pci_activate enables child UP before parent DOWN; DOWN can make
    // the PCI hierarchy visible to the host immediately.
    pciState = "PCIe adapter enable";
    for (unsigned i = 2; i; --i) {
        unsigned end = i - 1, key = keys[end];
        t.endpointWrites |= 1U << end;
        uint32_t word = ADP_PCIE_CS_0_PE;
        if (!io.program(routers[key >> 6].route, key & 63, TB_CFG_PORT, port(key).cap, 1, &word)) return false;
    }
    for (auto key : keys) {
        auto &a = port(key);
        if (read(io, key >> 6, key & 63, TB_CFG_PORT, a.cap, 1, &a.cs0) != ConfigRead::Ok ||
            !(a.cs0 & ADP_PCIE_CS_0_PE)) return false;
    }
    return true;
}

// tb_pci_activate clears encapsulation after both PE writes. Keep the mask
// until each surviving end confirms its write, including adopted v2 paths.
template<class Reader> bool undoPciEncapsulation(Reader &io, Tunnel &t, unsigned gone) {
    for (unsigned end = 0; end < 2; ++end) {
        unsigned key = end ? t.dst : t.src;
        if ((t.encapsulationWrites & (1U << end)) && !(gone & (1U << (key >> 6))) &&
            !update(io, key, TB_CFG_PORT, port(key).cap + ADP_PCIE_CS_1, ADP_PCIE_CS_1_EE, 0)) return false;
        t.encapsulationWrites &= ~(1U << end);
    }
    return true;
}

template<class Reader> bool undoPci(Reader &io, Tunnel &t, unsigned gone) {
    return undoEndpoints(io, t, gone) && undoPciEncapsulation(io, t, gone) && undoHops(io, t, gone);
}

// tb_switch_pcie_l1_enable programs the first-hop Titan Ridge Dn4 and Up0
// bridges after activation. Their L1 permission allows CL0s on this link.
template<class Reader> bool pciL1(Reader &io, unsigned r) {
    const auto &sw = routers[r];
    if (!sw.titanRidge() || sw.depth != 1) return true;
    auto bridgeWrite = [&](unsigned bridge, uint32_t data) {
        uint32_t cmd = 0x143 | (1U << (bridge + TB_PLUG_EVENTS_PCIE_CMD_BR_SHIFT)) |
            TB_PLUG_EVENTS_PCIE_CMD_WRITE | TB_PLUG_EVENTS_PCIE_CMD_COMMAND | TB_PLUG_EVENTS_PCIE_CMD_REQ_ACK;
        const unsigned off = sw.plugCap + TB_PLUG_EVENTS_PCIE_CMD;
        if (!io.program(sw.route, 0, TB_CFG_SWITCH, sw.plugCap + TB_PLUG_EVENTS_PCIE_WR_DATA, 1, &data) ||
            !io.program(sw.route, 0, TB_CFG_SWITCH, off, 1, &cmd, false)) return false;
        return poll(io, 100, [&](bool &done) {
            if (read(io, r, 0, TB_CFG_SWITCH, off, 1, &cmd) != ConfigRead::Ok) return false;
            done = !(cmd & TB_PLUG_EVENTS_PCIE_CMD_REQ_ACK);
            return !done || !(cmd & TB_PLUG_EVENTS_PCIE_CMD_TIMEOUT);
        });
    };
    return sw.plugCap && bridgeWrite(5, 0x0c7806b1) && bridgeWrite(0, 0x0c5806b1);
}

// Called after adoption and boot-boundary sampling. Breadth-first router
// order enforces tb_domain_approve_switch's parent-first authorization.
template<class Reader, class Allowed> bool connectPci(Reader &io, unsigned protocols, unsigned epoch, Allowed allowed) {
    if (!(protocols & Pcie)) return true;
    bool approved[MaxRouters] {true};
    const char *failure = nullptr;
    for (unsigned r = 1; r < routerCount; ++r) {
        const auto &sw = routers[r];
        if (!approved[sw.parentLane >> 6] || !sw.uid || sw.uid == UINT64_MAX || !allowed(sw.uid)) continue;
        unsigned up = 0;
        for (unsigned p = 1; p <= sw.maxPort; ++p)
            if (sw.ports[p].type == TB_TYPE_PCIE_UP) { up = (r << 6) | p; break; }
        // Boot discovery can trace a firmware path through an intermediate
        // router with no local UP. Its authorized UID retains that ancestry.
        if (!up) { approved[r] = sw.bootPcie; continue; }
        if (port(up).cs0 & ADP_PCIE_CS_0_PE) {
            // Only a complete, inventoried upstream tunnel carries this
            // router's hierarchy. An orphan enabled UP stays untouched.
            for (unsigned i = 0; i < tunnelCount; ++i)
                if (!tunnels[i].dp && !tunnels[i].usb3 && !tunnels[i].incomplete &&
                    !tunnels[i].retiring && tunnels[i].dst == up) approved[r] = true;
            continue;
        }
        unsigned down = pciDown(sw.parentLane);
        if (!down || tunnelCount == MaxTunnels) continue;
        auto &t = tunnels[tunnelCount++];
        t = {};
        t.src = uint16_t(down);
        t.dst = uint16_t(up);
        t.created = t.incomplete = true;
        t.epoch = epoch;
        const unsigned first = hopCount;
        if (!activatePci(io, t, protocols)) {
            if (!io.current() || !undoPci(io, t, 0)) return false;
            port(up).cs0 &= ~ADP_PCIE_CS_0_PE;
            port(down).cs0 &= ~ADP_PCIE_CS_0_PE;
            hopCount = first;
            t = {};
            --tunnelCount;
            // A dock that cannot reach Detect cannot extend its own hierarchy, but
            // its released IDs leave an independently attached sibling usable.
            failure = pciState;
            continue;
        }
        approved[r] = true;
        t.incomplete = false;
        t.l1Failed = !pciL1(io, r);
        pciState = "active";
        if (!io.current()) return false;
    }
    if (failure) pciState = failure;
    return !failure;
}
