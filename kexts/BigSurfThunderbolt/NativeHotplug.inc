// Router attachment work for the native CM. The discovery worker owns the
// provisional fabric under the NHI gate. A config wait releases that gate;
// BootChannel checks the attachment epoch before using the returned words.

struct Changes {
    BootFabric *previous {};
    bool afterIdleStandby {};
    const PlugEvents *events {};
    uint64_t first {}, last {};
    unsigned protocols {}, usbPorts {}, gone {}, retained {};
    // First scan can be interrupted after CS1..4 reached a new child.
    // Remember precisely which route we enumerated across that retry.
    struct Started {
        uint64_t routes[MaxRouters] {};
        unsigned count {};
        // Parent TMU may already be programmed when the peer disappears
        // before CR. Keep that ownership until the candidate commits.
        enum class ParentTime : uint8_t { None, Standard, Unidirectional, Enhanced };
        ParentTime parentTime[MaxRouters] {};
        bool clxPending[MaxRouters] {};
        ParentTime timeMode(uint64_t route) const {
            for (unsigned i = 0; i < count; ++i) if (routes[i] == route) return parentTime[i];
            return ParentTime::None;
        }
        void startTime(uint64_t route, ParentTime mode) {
            for (unsigned i = 0; i < count; ++i) if (routes[i] == route) parentTime[i] = mode;
        }
        bool *pendingClx(uint64_t route) {
            for (unsigned i = 0; i < count; ++i) if (routes[i] == route) return clxPending + i;
            return nullptr;
        }
        bool contains(uint64_t route) const {
            for (unsigned i = 0; i < count; ++i) if (routes[i] == route) return true;
            return false;
        }
        void add(uint64_t route) {
            if (!contains(route) && count < MaxRouters) routes[count++] = route;
        }
    } *started {};

    bool lost(unsigned r) const { return gone & (1U << r); }
    uint64_t latestSequence(uint64_t route, unsigned port, unsigned partner = 0) const {
        if (!events) return 0;
        for (auto i = last; i >= first && i; --i) {
            const auto &e = events->at(i);
            if (e.route == route && (e.port == port || (partner && e.port == partner))) return i;
        }
        return 0;
    }
    const PlugEvents::Edge *latest(uint64_t route, unsigned port, unsigned partner = 0) const {
        auto seq = latestSequence(route, port, partner);
        return seq ? &events->at(seq) : nullptr;
    }
    uint64_t attachSequence(uint64_t route, unsigned lane, unsigned partner) const {
        uint64_t attached = 0;
        for (auto i = first; i <= last; ++i) {
            const auto &e = events->at(i);
            if (e.route == route && (e.port == lane || (partner && e.port == partner))) {
                if (e.unplug) attached = 0;
                else if (!attached) attached = i;
            }
        }
        return attached;
    }
    bool unplugged(uint64_t route, unsigned port) const {
        if (events) for (auto i = first; i <= last; ++i) {
            const auto &e = events->at(i);
            if (e.unplug && e.route == route && e.port == port) return true;
        }
        return false;
    }
    bool onlyLanes() const {
        for (auto i = first; i <= last; ++i) {
            const auto &e = events->at(i);
            bool known = false;
            for (unsigned r = 0; r < previous->routerCount; ++r) {
                const auto &sw = previous->routers[r];
                if (sw.route != e.route) continue;
                known = true;
                if (e.port && e.port <= sw.maxPort && sw.ports[e.port].type != TB_TYPE_PORT) return false;
                break;
            }
            // A routed event can name an OUT on a peer absent from the old
            // graph. Resolve it after scanning instead of dropping it here.
            if (!known) return false;
        }
        return true;
    }
    const Router *priorRouter(uint64_t route) const {
        if (previous) for (unsigned r = 1; r < previous->routerCount; ++r)
            if (previous->routers[r].route == route) return &previous->routers[r];
        return nullptr;
    }
    bool newRouter(uint64_t parent, unsigned lane, unsigned partner, uint64_t route, bool newParent) const {
        // The last standby snapshot had only the root. A peer on any
        // previously empty lane is new even if RX0 was dark at attachment.
        if (newParent || afterIdleStandby) return true;
        if (auto *prior = priorRouter(route)) return lost(unsigned(prior - previous->routers));
        auto *edge = latest(parent, lane, partner);
        return edge && !edge->unplug;
    }

    bool stillPresent(uint64_t route) const {
        if (retained) for (unsigned r = 1; r < previous->routerCount; ++r)
            if ((retained & (1U << r)) && previous->routers[r].route == route) return true;
        return false;
    }
    bool reattached(uint64_t parent, unsigned lane, unsigned partner, uint64_t route) const {
        if (previous) for (unsigned r = 1; r < previous->routerCount; ++r)
            if (previous->routers[r].route == route) return lost(r) || previous->routers[r].reattached;
        if (events) for (auto i = events->oldest(); i <= last; ++i) {
            const auto &e = events->at(i);
            if (e.route == parent && (e.port == lane || (partner && e.port == partner)) && e.unplug) return true;
        }
        return false;
    }

    // Resolve falling edges against the committed tree before reusing any
    // route. Breadth-first indices put every parent before its descendants.
    template<class Reader> bool markDepartures(Reader &io) {
        if (!previous) return true;
        for (unsigned r = 1; r < previous->routerCount; ++r) {
            const auto &sw = previous->routers[r];
            const unsigned key = sw.parentLane;
            const auto &parent = previous->routers[key >> 6];
            unsigned partner = previous->port(key).partner;
            if (lost(key >> 6)) { gone |= 1U << r; continue; }
            if (!events) {
                // A lost event cannot authorize teardown on its own. Walk
                // surviving parent lanes and verify router identities before
                // trusting a downstream route from the old graph.
                uint32_t phy, uid[2];
                if (io(parent.route, key & 63, TB_CFG_PORT, previous->port(key).cap + LANE_ADP_CS_1,
                       1, &phy) != ConfigRead::Ok) return false;
                const unsigned state = (phy >> 26) & 15;
                if (state == TB_PORT_UNPLUGGED || state == TB_PORT_DISABLED) {
                    gone |= 1U << r;
                } else {
                    if (state < TB_PORT_UP || state > TB_PORT_CL2) return false;
                    bool same;
                    if (sw.usb4) {
                        if (io(sw.route, 0, TB_CFG_SWITCH, ROUTER_CS_7, 2, uid) != ConfigRead::Ok) return false;
                        same = (uint64_t(uid[1]) << 32 | uid[0]) == sw.uid;
                    } else if (!previous->legacyRouterMatches(io, r, same)) return false;
                    if (!same) gone |= 1U << r;
                }
                continue;
            }
            for (auto i = first; i <= last; ++i) {
                const auto &e = events->at(i);
                if (e.unplug && e.route == parent.route &&
                    (e.port == (key & 63) || (partner && e.port == partner))) {
                    // Linux tb_handle_hotplug uses tb_port_has_remote,
                    // which recognizes only the primary lane for departure.
                    if (!sw.usb4 && e.port == partner) continue;
                    // A USB4 event has no peer identifier. A late edge after
                    // route reuse or a secondary lane losing bonding can
                    // leave the primary route to the same peer intact.
                    if (sw.usb4 && (sw.reattached || e.port == partner) &&
                        latest(parent.route, key & 63, partner) == &e) {
                        uint32_t phy, uid[2];
                        if (io(parent.route, key & 63, TB_CFG_PORT, previous->port(key).cap + LANE_ADP_CS_1,
                               1, &phy) != ConfigRead::Ok) return false;
                        unsigned state = (phy >> 26) & 15;
                        if (state >= TB_PORT_UP && state <= TB_PORT_CL2 &&
                            io(sw.route, 0, TB_CFG_SWITCH, ROUTER_CS_7, 2, uid) == ConfigRead::Ok &&
                            (uint64_t(uid[1]) << 32 | uid[0]) == sw.uid) {
                            retained |= 1U << r;
                            break;
                        }
                        if (!io.current()) return false;
                    }
                    gone |= 1U << r;
                    break;
                }
            }
        }
        return true;
    }

    // tb_free_invalid_tunnels drops all paths in a tunnel even when only
    // one direction crosses the lost switch. Release IDs only after the
    // reachable hops drain. A failed write leaves the old inventory for retry.
    template<class Reader> bool retire(Reader &io, BootFabric &candidate) const {
        if (!previous) return true;
        auto &f = *previous;
        // tb_pci_activate disables the surviving parent's DOWN first. This
        // also withdraws an enclosure behind a live dock if DP cleanup stalls.
        for (unsigned i = 0; i < f.tunnelCount; ++i) {
            auto &t = f.tunnels[i];
            if (t.dp || t.usb3 || lost(t.src >> 6) || !lost(t.dst >> 6)) continue;
            t.retiring = true;
            if (!f.undoEndpoints(io, t, gone)) return candidate.fail("departed PCIe endpoint disable failed");
        }
        const auto departedPath = [&](const Tunnel &t) {
            for (unsigned n = 0; n < t.paths; ++n) {
                const auto &p = t.path[n];
                for (unsigned h = 0; h < p.count; ++h)
                    if (lost(f.hops[p.first+h].in >> 6)) return true;
            }
            return false;
        };
        // USB3 is chained. A failed first-hop tunnel also invalidates the
        // extensions behind it while their routers are still reachable.
        // Drain those extensions before restoring the host's original quota.
        unsigned usbLost = 0;
        for (unsigned r = 1; r < f.routerCount; ++r) {
            for (unsigned i = 0; i < f.tunnelCount; ++i) {
                auto &t = f.tunnels[i];
                if (!t.usb3 || (t.dst >> 6) != r) continue;
                if (t.incomplete || t.retiring || departedPath(t) || (usbLost & (1U << (t.src >> 6)))) {
                    usbLost |= 1U << r;
                    t.retiring = true;
                }
            }
        }
        for (unsigned r = f.routerCount; r > 1; --r) {
            if (!(usbLost & (1U << (r - 1)))) continue;
            for (unsigned i = 0; i < f.tunnelCount; ++i) {
                auto &t = f.tunnels[i];
                if (t.usb3 && t.retiring && (t.dst >> 6) == r - 1 && !f.undoUsb(io, t, gone))
                    return candidate.fail("USB3 tunnel teardown failed");
            }
        }
        // An interrupted ALLOC result still lives in router CS26. Resolve
        // that newest receipt before any other DP release reuses the mailbox.
        const bool newestFirst = f.tunnelCount && f.tunnels[f.tunnelCount - 1].incomplete;
        for (unsigned i = 0; i < f.tunnelCount; ++i) {
            auto &t = f.tunnels[newestFirst ? (i ? i - 1 : f.tunnelCount - 1) : i];
            if (t.usb3) continue;
            bool invalid = t.incomplete || t.retiring || departedPath(t);
            // A DP adapter can lose its sink while the router and lane stay
            // up. A late OUT event must still agree with the live HPD bit.
            if (!invalid && t.dp) {
                const auto srcRoute = f.routers[t.src >> 6].route, dstRoute = f.routers[t.dst >> 6].route;
                const auto *src = latest(srcRoute, t.src & 63);
                const auto *dst = latest(dstRoute, t.dst & 63);
                // Linux retires a software tunnel on the falling adapter
                // edge even if HPD is high again when the worker wakes.
                invalid = t.created ? unplugged(srcRoute, t.src & 63) || unplugged(dstRoute, t.dst & 63)
                                    : src && src->unplug;
                if (!invalid && ((dst && dst->unplug) || (!events && t.created))) {
                    uint32_t hpd;
                    if (io(f.routers[t.dst >> 6].route, t.dst & 63, TB_CFG_PORT, f.port(t.dst).cap + ADP_DP_CS_2, 1, &hpd)
                        != ConfigRead::Ok) return candidate.fail("DP unplug HPD unavailable");
                    invalid = !(hpd & ADP_DP_CS_2_HPD);
                }
            }
            if (!invalid) continue;
            t.retiring = true;
            if (!t.dp) {
                if (!f.undoPci(io, t, gone)) return candidate.fail("PCIe tunnel teardown failed");
                continue;
            }
            if (t.created) {
                // A replug while teardown sleeps must finish draining the old
                // receipt before adoption or a new activation touches these IDs.
                if (!f.undoDisplay(io, t, gone)) return candidate.fail("created DP tunnel teardown failed");
                continue;
            }
            const unsigned endpoints[] = {t.src, t.dst};
            for (auto key : endpoints) {
                if (!lost(key >> 6) && !f.disableEndpoint(io, key, t))
                    return candidate.fail("departed tunnel endpoint disable failed");
            }
            for (unsigned j = 0; j < t.paths; ++j) {
                const auto &p = t.path[j];
                for (unsigned h = 0; h < p.count; ++h) {
                    const auto &hop = f.hops[p.first+h];
                    if (!lost(hop.in >> 6) && !f.disableHop(io, hop))
                        return candidate.fail("departed tunnel hop did not drain");
                }
            }
            if (t.dp && !lost(t.src >> 6) && !f.releaseDisplay(io, t))
                return candidate.fail("DP resource release failed");
        }
        for (unsigned r = 1; r < f.routerCount; ++r) {
            unsigned down = f.routers[r].parentLane;
            if (lost(r) && !lost(down >> 6) &&
                (!f.stopParentTime(io, r) || !f.setConfigured(io, down, false) ||
                 (f.port(down).clx && !f.setClx(io, down, ClxStates, 0))))
                return candidate.fail("parent link unconfigure failed");
        }
        return true;
    }
};

// tb_switch_wait_for_bit polls only the completion register. The deadline
// includes config transaction time. The sleep releases the domain gate.
template<class Reader, class Sample> bool poll(Reader &io, unsigned ms, Sample sample) const {
    uint64_t deadline = io.milliseconds() + ms;
    for (;;) {
        bool done = false;
        if (!sample(done)) return false;
        if (done) return true;
        if (io.milliseconds() >= deadline || !io.pause(1)) return false;
    }
}

template<class Reader> bool update(Reader &io, unsigned key, tb_cfg_space space, unsigned offset,
                                   uint32_t clear, uint32_t set) const {
    const auto route = routers[key >> 6].route;
    uint32_t word;
    if (io(route, key & 63, space, offset, 1, &word) != ConfigRead::Ok) return false;
    word = (word & ~clear) | set;
    return io.program(route, key & 63, space, offset, 1, &word);
}

// Linux find_port_lc_cap numbers physical connectors from zero. Both lanes
// share the same LC bank, but have independent configured bits there.
template<class Reader> bool portLc(Reader &io, unsigned key, unsigned &base) const {
    const auto &sw = routers[key >> 6];
    uint32_t desc;
    if (!sw.lcCap || io(sw.route, 0, TB_CFG_SWITCH, sw.lcCap + TB_LC_DESC, 1, &desc) != ConfigRead::Ok)
        return false;
    unsigned connector = ((key & 63) - 1) / 2;
    base = sw.lcCap + ((desc & TB_LC_DESC_SIZE_MASK) >> TB_LC_DESC_SIZE_SHIFT) +
           connector * ((desc & TB_LC_DESC_PORT_SIZE_MASK) >> TB_LC_DESC_PORT_SIZE_SHIFT);
    return true;
}

template<class Reader> bool setConfigured(Reader &io, unsigned key, bool configured) const {
    const auto &sw = routers[key >> 6];
    if (sw.usesLegacyLc()) {
        unsigned base;
        unsigned mask = (key & 1) ? TB_LC_SX_CTRL_L1C : TB_LC_SX_CTRL_L2C;
        if ((key & 63) == sw.up) mask |= TB_LC_SX_CTRL_UPSTREAM;
        return portLc(io, key, base) &&
               update(io, key & ~63U, TB_CFG_SWITCH, base + TB_LC_SX_CTRL, mask, configured ? mask : 0);
    }
    const unsigned cap = port(key).usb4Cap;
    return !cap || update(io, key, TB_CFG_PORT, cap + PORT_CS_19, PORT_CS_19_PC,
                          configured ? PORT_CS_19_PC : 0);
}

template<class Reader> bool disableEndpoint(Reader &io, unsigned key, const Tunnel &t) const {
    unsigned p = key & 63, cap = port(key).cap;
    const auto &sw = routers[key >> 6];
    uint32_t words[2] {};
    if (!t.dp) {
        words[0] = t.usb3 ? ADP_USB3_CS_0_V : 0;
        return io.program(sw.route, p, TB_CFG_PORT, cap, 1, words);
    }
    if (key == t.src && !update(io, key, TB_CFG_PORT, cap + ADP_DP_CS_3, 0, ADP_DP_CS_3_HPDC)) return false;
    if (io(sw.route, p, TB_CFG_PORT, cap, 2, words) != ConfigRead::Ok) return false;
    words[0] &= ~(ADP_DP_CS_0_VE | ADP_DP_CS_0_AE);
    if (!sw.usb4) {
        words[0] &= ~ADP_DP_CS_0_VIDEO_HOPID_MASK;
        words[1] &= ~(ADP_DP_CS_1_AUX_RX_HOPID_MASK | ADP_DP_CS_1_AUX_TX_HOPID_MASK);
    }
    return io.program(sw.route, p, TB_CFG_PORT, cap, 2, words);
}

// tb_deactivate_and_free_tunnel releases the shared DP IN resource after
// stopping traffic. An unsupported USB4 allocation operation means that
// this adapter has no resource arbiter.
template<class Reader> bool releaseDisplay(Reader &io, const Tunnel &t) const {
    const auto &sw = routers[t.src >> 6];
    if (!sw.usb4) return true;
    if (t.bandwidthMode && !update(io, t.src, TB_CFG_PORT, port(t.src).cap + ADP_DP_CS_2, ADP_DP_CS_2_CMMS, 0))
        return false;
    uint32_t status;
    auto run = [&](unsigned opcode) { return routerOp(io, t.src >> 6, opcode, t.src & 63, status); };
    if (!run(USB4_SWITCH_OP_DEALLOC_DP_RESOURCE)) return false;
    if ((status & ROUTER_CS_26_ONS) || !(status & ROUTER_CS_26_STATUS_MASK)) return true;
    // The interrupted attempt may already have freed the resource.
    return run(USB4_SWITCH_OP_QUERY_DP_RESOURCE) &&
           ((status & ROUTER_CS_26_ONS) || !(status & ROUTER_CS_26_STATUS_MASK));
}

template<class Reader> bool stopAdapterTime(Reader &io, unsigned key, bool enhanced, bool uni) const {
    const unsigned cap = port(key).tmuCap;
    if (!cap) return true;
    if (!update(io, key, TB_CFG_PORT, cap + TMU_ADP_CS_6, 0, TMU_ADP_CS_6_DTS)) return false;
    if (enhanced && routers[key >> 6].version > 1)
        return update(io, key, TB_CFG_PORT, cap + TMU_ADP_CS_9, TMU_ADP_CS_9_ADP_TS_INTERVAL_MASK, 0) &&
               update(io, key, TB_CFG_PORT, cap + TMU_ADP_CS_8, TMU_ADP_CS_8_EUDM, 0);
    return !uni || !routers[key >> 6].tmuUcap ||
           update(io, key, TB_CFG_PORT, cap + TMU_ADP_CS_3, TMU_ADP_CS_3_UDM, 0);
}

template<class Reader> bool stopParentTime(Reader &io, unsigned r) const {
    const auto &sw = routers[r];
    return !(sw.tmuInterval || sw.tmuEnhanced || sw.tmuUni) ||
           stopAdapterTime(io, sw.parentLane, sw.tmuEnhanced, sw.tmuUni);
}

template<class Reader> bool abandonRouter(Reader &io, unsigned key, uint64_t route, Changes::Started &started) const {
    using Mode = Changes::Started::ParentTime;
    const auto mode = started.timeMode(route);
    auto *clx = started.pendingClx(route);
    if ((mode != Mode::None && !stopAdapterTime(io, key, mode == Mode::Enhanced, mode == Mode::Unidirectional)) ||
        !setConfigured(io, key, false) || (clx && *clx && !setClx(io, key, ClxStates, 0))) return false;
    if (clx) *clx = false;
    started.startTime(route, Mode::None);
    return true;
}

template<class Reader> bool disableHop(Reader &io, const Hop &h, bool confirmDisabled = false) const {
    const auto route = routers[h.in >> 6].route;
    const unsigned p = h.in & 63, offset = 2 * h.inId;
    uint32_t words[2];
    tb_regs_hop reg;
    auto sample = [&] {
        if (io(route, p, TB_CFG_HOPS, offset, 2, words) != ConfigRead::Ok) return false;
        __builtin_memcpy(&reg, words, sizeof(reg));
        return true;
    };
    if (!sample()) return false;
    if (reg.enable) {
        reg.enable = false;
        __builtin_memcpy(words, &reg, sizeof(reg));
        if (!io.program(route, p, TB_CFG_HOPS, offset, 2, words)) return false;
    } else if (!reg.pending) return true;
    return poll(io, 500, [&](bool &done) {
        if (!sample()) return false;
        done = !reg.pending;
        return !done || !confirmDisabled || !reg.enable;
    });
}

template<class Reader> bool routerReady(Reader &io, unsigned r, uint32_t bit) {
    auto &sw = routers[r];
    return poll(io, 500, [&](bool &done) {
        uint32_t word;
        if (read(io, r, 0, TB_CFG_SWITCH, ROUTER_CS_6, 1, &word) != ConfigRead::Ok) return false;
        sw.ready = word & ROUTER_CS_6_RR;
        sw.configured = word & ROUTER_CS_6_CR;
        done = word & bit;
        return true;
    });
}

// tb_switch_configure enumerates with a single CS1..4 write. Protocol
// permissions in CS5 are independent of subsequent tunnel authorization.
template<class Reader> bool configureRouter(Reader &io, unsigned r, tb_regs_switch_header &hdr, unsigned grants, unsigned usbPorts) {
    auto &sw = routers[r];
    hdr.upstream_port_number = sw.up;
    hdr.depth = sw.depth;
    hdr.route_lo = uint32_t(sw.route);
    hdr.route_hi = uint32_t(sw.route >> 32);
    hdr.enabled = true;
    hdr.plug_events_delay = 0xff;
    if (sw.usb4) hdr.cmuv = sw.version < 2 ? ROUTER_CS_4_CMUV_V1 : ROUTER_CS_4_CMUV_V2;
    uint32_t header[5];
    __builtin_memcpy(header, &hdr, sizeof(header));
    if (!io.program(sw.route, 0, TB_CFG_SWITCH, ROUTER_CS_1, 4, header + 1)) return false;
    if (!sw.usb4) {
        // tb_plug_events_active unmasks lane and DP notifications after
        // enumeration. Alpine Ridge also needs vendor USB events for xHCI.
        constexpr unsigned usbDisable = TB_PLUG_EVENTS_USB_DISABLE;
        const unsigned usb = sw.usesLegacyLc() && !sw.alpineRidge() ? usbDisable : 0;
        const unsigned mask = sw.usesLegacyLc() ? 0x7c : 0x78;
        return update(io, r << 6, TB_CFG_SWITCH, sw.plugCap + 1, mask, usb);
    }
    const unsigned parentIndex = sw.parentLane >> 6;
    const auto &parent = routers[parentIndex];
    const auto &down = port(sw.parentLane);
    uint32_t caps, linkMode = PORT_CS_18_TCM;
    if (read(io, r, 0, TB_CFG_SWITCH, ROUTER_CS_6, 1, &caps) != ConfigRead::Ok) return false;
    if (down.usb4Cap && read(io, sw.parentLane >> 6, sw.parentLane & 63, TB_CFG_PORT,
                             down.usb4Cap + PORT_CS_18, 1, &linkMode) != ConfigRead::Ok) return false;
    uint32_t ops = 0;
    if ((grants & Usb3) && !(linkMode & PORT_CS_18_TCM) && usbDown(sw.parentLane)) {
        unsigned first = r;
        while (routers[first].parentLane >> 6) first = routers[first].parentLane >> 6;
        const unsigned connector = pciConnector(routers[first].parentLane);
        const unsigned parentUp = usbPort(parentIndex, TB_TYPE_USB3_UP);
        // Suppressing HCO without a usable USB chain would hide the dock's
        // PCIe xHCI fallback. A new parent can establish its UP later in this
        // pass, and an inherited UP can already be forwarding.
        sw.usbEligible = connector < 2 && (usbPorts & (1U << connector)) &&
                         (!parentIndex || (parentUp && (parent.usbEligible || (port(parentUp).cs0 & ADP_USB3_CS_0_PE))));
        if (sw.usbEligible) ops |= ROUTER_CS_5_UTO;
    }
    if ((grants & Pcie) && hasPort(parentIndex, TB_TYPE_PCIE_DOWN)) {
        ops |= ROUTER_CS_5_PTO;
        if (!(ops & ROUTER_CS_5_UTO) && (caps & ROUTER_CS_6_HCI)) ops |= ROUTER_CS_5_HCO;
    }
    return update(io, r << 6, TB_CFG_SWITCH, ROUTER_CS_5,
                  ROUTER_CS_5_CNS | ROUTER_CS_5_UTO | ROUTER_CS_5_PTO | ROUTER_CS_5_HCO, ops) &&
           (routerReady(io, r, ROUTER_CS_6_RR) || fail("router ready timeout or read failure"));
}

// tb_configure_link tries bonding on a single-lane connection. The result
// reported to consumers is the upstream adapter's negotiated width and speed.
template<class Reader> bool finishRouter(Reader &io, unsigned r, Changes::Started *started) {
    auto &sw = routers[r];
    if (!sw.fresh) {
        if (!sw.usb4) return true;
        uint32_t status;
        if (read(io, r, 0, TB_CFG_SWITCH, ROUTER_CS_6, 1, &status) != ConfigRead::Ok) return false;
        sw.ready = status & ROUTER_CS_6_RR;
        sw.configured = status & ROUTER_CS_6_CR;
        return true;
    }
    const unsigned up = (r << 6) | sw.up;
    const bool returning = displayPeers.returning(sw);
    auto *clxPending = started ? started->pendingClx(sw.route) : nullptr;
    // An interrupted setup can have reached the surviving parent. Clear
    // those writes before configuring whichever UID now owns this route.
    if (started && (started->timeMode(sw.route) != Changes::Started::ParentTime::None ||
                    (clxPending && *clxPending)) &&
        !abandonRouter(io, sw.parentLane, sw.route, *started)) return false;
    if (!bond(io, up, sw.parentLane) || !setConfigured(io, up, true) ||
        !setConfigured(io, sw.parentLane, true)) return false;
    // Keep the existing Titan Ridge CL1 choice if both ends agree. Only
    // the returning USB4 display path programs CL states during discovery.
    unsigned clx = !sw.usb4 && sw.titanRidge() ? port(up).clx & port(sw.parentLane).clx : 0;
    if ((sw.usb4 && returning && !restoreDisplayClx(io, r, started, clx)) ||
        !setupTime(io, r, started, clx)) return false;
    return !sw.usb4 || (update(io, r << 6, TB_CFG_SWITCH, ROUTER_CS_5, 0, ROUTER_CS_5_CV) &&
           (routerReady(io, r, ROUTER_CS_6_CR) || fail("configuration ready timeout or read failure")));
}

template<class Reader> bool bond(Reader &io, unsigned up, unsigned down) {
    const auto &a = port(up), &b = port(down);
    const auto &sw = routers[up >> 6];
    if (a.width != 1 || !a.partner || !b.partner || (!sw.usb4 && !sw.usesLegacyLc()) ||
        (sw.usb4 && !a.usb4Cap)) return true;
    const unsigned upSecondary = (up & ~63U) | a.partner;
    const unsigned secondary = (down & ~63U) | b.partner;
    if (!port(upSecondary).cap || !port(secondary).cap) return true;
    constexpr unsigned dual = LANE_ADP_CS_0_SUPPORTED_WIDTH_DUAL << LANE_ADP_CS_0_SUPPORTED_WIDTH_SHIFT;
    uint32_t be;
    if (!sw.usb4) {
        unsigned base;
        if (!portLc(io, up, base)) return false;
        const auto result = read(io, up >> 6, 0, TB_CFG_SWITCH, base + TB_LC_PORT_ATTR, 1, &be);
        if (result == ConfigRead::Unimplemented) return true;
        if (result != ConfigRead::Ok) return false;
        if (!(be & TB_LC_PORT_ATTR_BE)) return true;
    } else {
        if (read(io, up >> 6, up & 63, TB_CFG_PORT, a.usb4Cap + PORT_CS_18, 1, &be) != ConfigRead::Ok)
            return false;
        if (!(be & PORT_CS_18_BE)) return true;
    }
    if (!(a.cs0 & b.cs0 & dual)) return true;
    // tb_configure_link still configures a TBT3 primary when its secondary
    // never finishes training. Keep the USB4 wait contract unchanged.
    if (!link(io, down >> 6, b.partner, true, sw.usb4)) return false;
    if (port(secondary).phyState < TB_PORT_UP || port(secondary).phyState > TB_PORT_CL2) return true;

    // tb_switch_lane_bonding_enable programs both upstream lanes before
    // the downstream lanes, where LB starts the transition. Undo a partial
    // target on failure while this attachment still owns the link.
    unsigned lanes[] = {up, upSecondary, down, secondary};
    unsigned changed[4], count = 0;
    bool ok = true, start = false;
    auto target = [&](unsigned key, unsigned width) {
        return update(io, key, TB_CFG_PORT, port(key).cap + LANE_ADP_CS_1,
                      LANE_ADP_CS_1_TARGET_WIDTH_MASK, width << LANE_ADP_CS_1_TARGET_WIDTH_SHIFT);
    };
    for (unsigned key : lanes) {
        if (!(ok = link(io, key >> 6, key & 63, false))) break;
        if (port(key).width != 1) continue;
        if (!(ok = target(key, LANE_ADP_CS_1_TARGET_WIDTH_DUAL))) break;
        changed[count++] = key;
        if (key == secondary) start = true;
    }
    if (ok && start) ok = update(io, down, TB_CFG_PORT, b.cap + LANE_ADP_CS_1, 0, LANE_ADP_CS_1_LB);
    if (!ok) {
        while (count) {
            unsigned key = changed[--count];
            io.cleanup(routers[key >> 6].route, [&] { return target(key, LANE_ADP_CS_1_TARGET_WIDTH_SINGLE); });
        }
        return false;
    }
    // Linux continues on a bonding timeout. Report the width actually read.
    uint64_t end = io.milliseconds() + 100;
    do {
        if (!link(io, down >> 6, down & 63, false)) return false;
        if (b.width >= 2 || io.milliseconds() >= end) break;
        if (!io.pause(1)) return false;
    } while (true);
    return link(io, up >> 6, up & 63, false);
}

// tb_switch_tmu_post_time latches the root clock before enabling timestamps
// on the new link. The 96-bit clock carries 16 fractional bits.
template<class Reader> bool postTime(Reader &io, unsigned r) {
    const auto &sw = routers[r];
    if (!routers[0].tmuCap) return true;
    uint32_t time[3];
    if (read(io, 0, 0, TB_CFG_SWITCH, routers[0].tmuCap + TMU_RTR_CS_1, 3, time) != ConfigRead::Ok) return false;
    uint32_t local[] = {(time[1] << 16) | (time[0] >> 16), (time[2] << 16) | (time[1] >> 16)};
    uint32_t post[] = {1, ~0U}, zero = 0;
    if (!io.program(sw.route, 0, TB_CFG_SWITCH, sw.tmuCap + TMU_RTR_CS_22, 2, local) ||
        !io.program(sw.route, 0, TB_CFG_SWITCH, sw.tmuCap + TMU_RTR_CS_24, 2, post) ||
        !io.program(sw.route, 0, TB_CFG_SWITCH, sw.tmuCap + TMU_RTR_CS_25, 1, &zero)) return false;
    for (unsigned i = 0; i < 100; ++i) {
        if (read(io, r, 0, TB_CFG_SWITCH, sw.tmuCap + TMU_RTR_CS_24, 2, post) != ConfigRead::Ok) return false;
        if (!post[0] && !post[1]) return true;
        if (!io.pause(1)) return false;
    }
    return fail("TMU time post timed out");
}

template<class Reader> bool setClx(Reader &io, unsigned key, unsigned clear, unsigned set) const {
    return update(io, key, TB_CFG_PORT, port(key).cap + LANE_ADP_CS_1, clear, set);
}

// tb_enable_clx and tb_switch_clx_enable configure the first link before
// TMU and CV. The returning peer can use a different cable. CPS at both
// ends includes active cable support, while the PHY advertises each state.
// BootDiscoveryTests::longDisplayReturn bounds PHY writes and time-post polls.
template<class Reader> bool restoreDisplayClx(Reader &io, unsigned r, Changes::Started *started, unsigned &clx) {
    const auto &sw = routers[r];
    const unsigned up = (r << 6) | sw.up, down = sw.parentLane;
    const auto &a = port(up), &b = port(down);
    if (sw.noClx || routers[0].noClx || !a.usb4Cap || !b.usb4Cap || !a.tmuCap || !b.tmuCap ||
        !sw.tmuCap || !routers[0].tmuCap) return true;
    const bool enhanced = sw.version > 1 && routers[0].version > 1;
    constexpr unsigned basic = LANE_ADP_CS_0_CL0S_SUPPORT | LANE_ADP_CS_0_CL1_SUPPORT;
    const unsigned common = a.cs0 & b.cs0;
    // HiFi UNI uses the host router's shared interval. A live non-HiFi
    // clock may serve a boot sibling. HiFi BI uses only the child's rate.
    bool hifiUni = false;
    if (!enhanced && sw.tmuUcap) {
        uint32_t word;
        if (read(io, 0, 0, TB_CFG_SWITCH, routers[0].tmuCap + TMU_RTR_CS_3, 1, &word) != ConfigRead::Ok)
            return false;
        routers[0].tmuInterval = word >> TMU_RTR_CS_3_TS_PACKET_INTERVAL_SHIFT;
        hifiUni = !routers[0].tmuInterval || routers[0].tmuInterval == 16;
    }
    if ((enhanced || hifiUni) && (common & basic) == basic &&
        !(a.partner && a.width == 1) && !(b.partner && b.width == 1)) {
        clx = LANE_ADP_CS_1_CL0S_ENABLE | LANE_ADP_CS_1_CL1_ENABLE;
        if (enhanced && (common & LANE_ADP_CS_0_CL2_SUPPORT)) clx |= LANE_ADP_CS_1_CL2_ENABLE;
        const unsigned ends[] = {up, down};
        for (unsigned key : ends) {
            uint32_t caps;
            if (read(io, key >> 6, key & 63, TB_CFG_PORT, port(key).usb4Cap + PORT_CS_18, 1, &caps)
                != ConfigRead::Ok) return false;
            if (!(caps & PORT_CS_18_CPS)) {
                clx = 0;
                break;
            }
        }
    }
    // A surviving parent can still have the previous cable's enables.
    // Record ownership before any write can complete without a reply.
    auto *pending = started ? started->pendingClx(sw.route) : nullptr;
    if (!clx && !a.clx && !b.clx && !(pending && *pending)) return true;
    if (pending) *pending = true;
    if ((!clx || (setClx(io, up, 0, LANE_ADP_CS_1_PMS) && setClx(io, down, LANE_ADP_CS_1_PMS, 0))) &&
        setClx(io, up, ClxStates, clx) && setClx(io, down, ClxStates, clx)) {
        port(up).clx = port(down).clx = uint16_t(clx);
        return true;
    }
    if (io.current()) setClx(io, up, ClxStates, 0);
    io.cleanup(routers[down >> 6].route, [&] { return setClx(io, down, ClxStates, 0); });
    return false;
}

template<class Reader> bool setupTime(Reader &io, unsigned r, Changes::Started *started, unsigned clx) {
    auto &sw = routers[r];
    const unsigned up = (r << 6) | sw.up, down = sw.parentLane;
    if (!sw.tmuCap || !port(up).tmuCap || !port(down).tmuCap || (!sw.usb4 && !sw.timeVsec)) return true;
    const bool enhanced = sw.version > 1 && routers[down >> 6].version > 1;
    auto &clock = routers[sw.usb4 ? 0 : down >> 6];
    const bool uni = !enhanced && (sw.usb4 || (sw.tmuUcap && clock.tmuCap)) &&
                     (clx & LANE_ADP_CS_1_CL1_ENABLE);
    // tb_switch_tmu_enable_unidirectional uses the parent's packet interval.
    // An active parent can also supply sibling links. Preserve its rate.
    const uint16_t uniInterval = sw.usb4 ? 16 : (clock.tmuInterval ? clock.tmuInterval : 1000);
    using Mode = Changes::Started::ParentTime;
    if (started) started->startTime(sw.route, enhanced ? Mode::Enhanced : uni ? Mode::Unidirectional : Mode::Standard);
    auto router = [&](unsigned off, uint32_t mask, uint32_t bits) {
        return update(io, r << 6, TB_CFG_SWITCH, sw.tmuCap + off, mask, bits);
    };
    auto adapter = [&](unsigned key, unsigned off, uint32_t mask, uint32_t bits) {
        return update(io, key, TB_CFG_PORT, port(key).tmuCap + off, mask, bits);
    };
    // tb_switch_tmu_disable stops the previous mode before posting time.
    // An unplugged peer may retain its old rate, even while the host has
    // already cleared the downstream adapter's time-sync configuration.
    if (sw.tmuInterval || sw.tmuEnhanced || sw.tmuUni) {
        if (!router(TMU_RTR_CS_3, TMU_RTR_CS_3_TS_PACKET_INTERVAL_MASK, 0) ||
            !stopAdapterTime(io, up, sw.tmuEnhanced, sw.tmuUni) ||
            !stopParentTime(io, r)) return false;
        sw.tmuInterval = 0;
    }
    // tb_switch_tmu_enable uses TIME2 for legacy time disruption. Only
    // USB4 implements the grandmaster post registers and CV/CR handshake.
    const unsigned tdReg = sw.usb4 ? sw.tmuCap + TMU_RTR_CS_0 : sw.timeVsec + TB_TIME_VSEC_3_CS_26;
    const uint32_t td = sw.usb4 ? TMU_RTR_CS_0_TD : TB_TIME_VSEC_3_CS_26_TD;
    if (!sw.usb4 && sw.titanRidge() && uni &&
        (!update(io, r << 6, TB_CFG_SWITCH, sw.timeVsec + TB_TIME_VSEC_3_CS_9, TB_TIME_VSEC_3_CS_9_TMU_OBJ_MASK, 0) ||
         !adapter(up, TMU_ADP_CS_6, 0, TMU_ADP_CS_6_DISABLE_TMU_OBJ_CL1 | TMU_ADP_CS_6_DISABLE_TMU_OBJ_CL2)))
        return false;
    bool ok = update(io, r << 6, TB_CFG_SWITCH, tdReg, 0, td) && (!sw.usb4 || postTime(io, r));
    const unsigned lanes[] = {up, down};
    if (ok && enhanced) {
        // tb_switch_tmu_enable_enhanced, MEDRES_ENHANCED_UNI parameters.
        ok = router(TMU_RTR_CS_0, TMU_RTR_CS_0_FREQ_WIND_MASK, 800U << 16) &&
             router(TMU_RTR_CS_15, 0xffffff, 4 | (4 << 6) | (4 << 12) | (4 << 18)) &&
             router(TMU_RTR_CS_18, TMU_RTR_CS_18_DELTA_AVG_CONST_MASK, 0);
        for (unsigned key : lanes) {
            ok = ok && adapter(key, TMU_ADP_CS_8, TMU_ADP_CS_8_REPL_TIMEOUT_MASK |
                               TMU_ADP_CS_8_REPL_THRESHOLD_MASK, 3125 | (25 << 16)) &&
                 adapter(key, TMU_ADP_CS_9, TMU_ADP_CS_9_REPL_N_MASK | TMU_ADP_CS_9_DIRSWITCH_N_MASK |
                         TMU_ADP_CS_9_ADP_TS_INTERVAL_MASK, 128 | (255 << 8) | (16 << 16)) &&
                 adapter(key, TMU_ADP_CS_8, 0, TMU_ADP_CS_8_EUDM) &&
                 // Teardown sets DTS on the surviving adapter.
                 adapter(key, TMU_ADP_CS_6, TMU_ADP_CS_6_DTS, 0);
        }
    } else if (ok && uni) {
        // Linux tmu_params: LowRes uses a window of 30 and average of 4,
        // HiFi uses 800 and 8. A returning USB4 display requests HiFi.
        const bool low = uniInterval == 1000;
        const unsigned avg = low ? 4 : 8;
        ok = (clock.tmuInterval ||
             update(io, sw.usb4 ? 0 : down & ~63U, TB_CFG_SWITCH, clock.tmuCap + TMU_RTR_CS_3,
                    TMU_RTR_CS_3_TS_PACKET_INTERVAL_MASK, uint32_t(uniInterval) << 16)) &&
             router(TMU_RTR_CS_0, TMU_RTR_CS_0_FREQ_WIND_MASK, (low ? 30U : 800U) << 16) &&
             router(TMU_RTR_CS_15, 0xffffff, avg | (avg << 6) | (avg << 12) | (avg << 18));
        if (ok && sw.version > 1) ok = router(TMU_RTR_CS_18, TMU_RTR_CS_18_DELTA_AVG_CONST_MASK, 0);
        for (unsigned key : lanes) {
            if (routers[key >> 6].tmuUcap) ok = ok && adapter(key, TMU_ADP_CS_3, 0, TMU_ADP_CS_3_UDM);
            ok = ok && adapter(key, TMU_ADP_CS_6, TMU_ADP_CS_6_DTS, 0);
        }
    } else if (ok) {
        // With CL1 disabled the Linux policy selects bidirectional HiFi.
        for (unsigned key : lanes)
            if (routers[key >> 6].tmuUcap) ok = ok && adapter(key, TMU_ADP_CS_3, TMU_ADP_CS_3_UDM, 0);
        ok = ok && router(TMU_RTR_CS_3, TMU_RTR_CS_3_TS_PACKET_INTERVAL_MASK, 16U << 16);
        for (unsigned key : lanes) ok = ok && adapter(key, TMU_ADP_CS_6, TMU_ADP_CS_6_DTS, 0);
    }
    // Both lanes can signal departure. After invalidation the next scan
    // owns the route; even clearing TD could otherwise hit a replacement.
    if (!io.current() || !update(io, r << 6, TB_CFG_SWITCH, tdReg, td, 0) || !ok) return false;
    sw.tmuEnhanced = enhanced;
    sw.tmuUni = uni;
    if (uni) clock.tmuInterval = uniInterval;
    else if (!enhanced) sw.tmuInterval = 16;
    return true;
}
