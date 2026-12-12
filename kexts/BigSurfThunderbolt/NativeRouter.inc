// BootFabric's router discovery helpers. The worker owns the DROM scratch
// buffer until routerInfo applies the entries to the provisional topology.

// usb4_switch_drom_read_block addresses at most 16 DWORDs through the
// router operation window. OV belongs to the router until it clears.
template<class Reader> bool usbDrom(Reader &io, unsigned r, unsigned start, unsigned count) {
    auto route = routers[r].route;
    for (unsigned at = start; at < start + count;) {
        unsigned n = start + count - at;
        if (n > 16) n = 16;
        if (!io.write(route, 0, TB_CFG_SWITCH, ROUTER_CS_25, (n << 15) | (at << 2)) ||
            !io.write(route, 0, TB_CFG_SWITCH, ROUTER_CS_26, ROUTER_CS_26_OV | USB4_SWITCH_OP_DROM_READ))
            return false;
        uint32_t status;
        for (unsigned i = 0;; ++i) {
            if (read(io, r, 0, TB_CFG_SWITCH, ROUTER_CS_26, 1, &status) != ConfigRead::Ok) return false;
            if (!(status & ROUTER_CS_26_OV)) break;
            if (i == 50 || !io.pause(10)) return fail("DROM operation timed out");
        }
        if (status & ROUTER_CS_26_ONS) {
            // tb_drom_host_read permits a USB4 host without a DROM.
            return !r && at == 3 && count == 1;
        }
        if ((status & ROUTER_CS_26_STATUS_MASK) ||
            read(io, r, 0, TB_CFG_SWITCH, ROUTER_CS_9, n, drom + at) != ConfigRead::Ok)
            return fail("DROM read failed");
        at += n;
    }
    return true;
}

// tb_eeprom_read_n bit-bangs the serial EEPROM on a Thunderbolt peer.
// Deassert chip select and release software access even after a read error.
// BootChannel refuses writes if an event has replaced the attachment.
template<class Reader> bool legacyDrom(Reader &io, unsigned r, unsigned base, unsigned offset,
                                      unsigned size, uint32_t ctl) {
    const auto &sw = routers[r];
    const auto reg = sw.plugCap + ROUTER_CS_4;
    auto drive = [&] { return io.write(sw.route, 0, TB_CFG_SWITCH, reg, ctl); };
    auto sample = [&] { return read(io, r, 0, TB_CFG_SWITCH, reg, 1, &ctl) == ConfigRead::Ok; };
    if (base + offset + size > 0x10000) return fail("EEPROM address out of range");
    unsigned command = (3U << 16) | (base + offset);
    ctl |= 1U << 4;
    bool ok = drive();
    ctl &= ~2U;
    ok = ok && drive();
    for (unsigned i = 0; ok && i < 24; ++i) {
        ctl = (ctl & ~4U) | (((command >> (23-i)) & 1) << 2);
        ok = drive();
        ctl |= 1;
        ok = ok && drive();
        ctl &= ~1U;
        ok = ok && drive();
    }
    auto *bytes = reinterpret_cast<uint8_t *>(drom);
    for (unsigned i = 0; ok && i < size; ++i) {
        uint8_t byte = 0;
        for (unsigned bit = 0; ok && bit < 8; ++bit) {
            ctl |= 1;
            ok = drive() && sample();
            byte = uint8_t((unsigned(byte) << 1) | ((ctl >> 3) & 1));
            ctl &= ~1U;
            ok = ok && drive();
        }
        bytes[offset+i] = byte;
    }
    return io.cleanup(sw.route, [&] {
        ctl |= 2;
        const bool deselected = drive();
        ctl &= ~(1U << 4);
        return drive() && deselected;
    }) && ok;
}

bool legacyDromUid(uint64_t &uid) const {
    const auto *bytes = reinterpret_cast<const uint8_t *>(drom);
    unsigned crc = 255;
    for (unsigned i = 1; i <= 8; ++i) {
        crc ^= bytes[i];
        for (unsigned bit = 0; bit < 8; ++bit)
            crc = ((crc << 1) ^ ((crc & 128) ? 7U : 0U)) & 255;
    }
    if (crc != bytes[0]) return false;
    __builtin_memcpy(&uid, bytes + 1, 8);
    return true;
}

// A live PHY can lead to a different legacy router after RX loss. Verify
// the vendor capability before bit-banging its EEPROM using the old offset.
template<class Reader> bool legacyRouterMatches(Reader &io, unsigned r, bool &same) {
    const auto &sw = routers[r];
    uint32_t id, cap, base, ctl;
    if (read(io, r, 0, TB_CFG_SWITCH, 0, 1, &id) != ConfigRead::Ok) return false;
    same = false;
    if (id != (uint32_t(sw.device) << 16 | sw.vendor)) return true;
    if (!sw.plugCap || read(io, r, 0, TB_CFG_SWITCH, sw.plugCap, 1, &cap) != ConfigRead::Ok) return false;
    if (((cap >> 8) & 0xffff) != (TB_VSE_CAP_PLUG_EVENTS << 8 | TB_SWITCH_CAP_VSE)) return true;
    if (read(io, r, 0, TB_CFG_SWITCH, sw.plugCap + 12, 1, &base) != ConfigRead::Ok ||
        read(io, r, 0, TB_CFG_SWITCH, sw.plugCap + 4, 1, &ctl) != ConfigRead::Ok ||
        base > 0xffff || (ctl & 0xa0) != 0x80 || !legacyDrom(io, r, base, 0, 9, ctl)) return false;
    uint64_t uid;
    if (!legacyDromUid(uid)) return false;
    same = uid == sw.uid;
    return true;
}

// tb_drom_parse_entries uses byte lengths. Disabled adapters need no
// config read. Only lane entries have the dual-link descriptor layout.
bool parseDrom(unsigned r, unsigned size) {
    const auto *bytes = reinterpret_cast<const uint8_t *>(drom);
    unsigned pos = bytes[13] == 3 ? 16 : 22;
    if (size < pos || size != 13U + (bytes[14] | ((bytes[15] & 15U) << 8)))
        return fail("invalid DROM header");
    uint32_t expected;
    __builtin_memcpy(&expected, bytes + 9, sizeof(expected));
    // Linux warns on a data checksum mismatch. A damaged port map cannot
    // establish which live lane owns the IDs in an adoption inventory.
    if (crc32c(bytes + 13, size - 13) != expected) return fail("DROM data checksum");
    if (bytes[13] != 3) {
        uint64_t uid;
        if (!legacyDromUid(uid)) return fail("DROM UID checksum");
        if (!routers[r].usb4) routers[r].uid = uid;
    }
    auto &sw = routers[r];
    // quirks.c keys the Anker Barlow Ridge CLx veto on the product descriptor.
    while (pos < size) {
        const unsigned len = bytes[pos];
        if (len < 2 || pos + len > size) return fail("invalid DROM entry length");
        const unsigned flags = bytes[pos+1], p = flags & 63;
        if (flags == 9 && len >= 8 && sw.vendor == 0x8087 && sw.device == 0x5786 &&
            bytes[pos+4] == 0xea && bytes[pos+5] == 0x01 && bytes[pos+6] == 0xb5 && bytes[pos+7] == 0x83)
            sw.noClx = true;
        if ((flags & 128) && p <= sw.maxPort) {
            auto &a = sw.ports[p];
            a.dromLength = uint8_t(len);
            a.disabled = flags & 64;
            if (!a.disabled && len == 8) {
                a.secondary = bytes[pos+2] & 16;
                if (bytes[pos+2] & 128) {
                    a.partner = bytes[pos+3] & 63;
                    a.dromPair = true;
                }
            }
        }
        pos += len;
    }
    return true;
}

// tb_switch_next_cap decodes short and long VSE links. The legacy header
// upload only needs the plug-events offset. Snapshot the TMU interval after
// enumeration, as tb_switch_add does through tb_switch_tmu_init.
template<class Reader> bool routerCaps(Reader &io, unsigned r, unsigned cap, bool findPlug = false) {
    auto &sw = routers[r];
    uint32_t data[2];
    uint32_t visited[256] {};
    while (cap && cap != 0xffff) {
        if (cap >= 8191 || (visited[cap/32] & (1U << (cap%32)))) return fail("invalid router capability");
        visited[cap/32] |= 1U << (cap%32);
        if (read(io, r, 0, TB_CFG_SWITCH, cap, 2, data) != ConfigRead::Ok) return false;
        const unsigned kind = (data[0] >> 8) & 255;
        unsigned next = data[0] & 255;
        if (kind == TB_SWITCH_CAP_TMU) {
            if (!findPlug) {
                sw.tmuCap = uint16_t(cap);
                sw.tmuUcap = data[0] & TMU_RTR_CS_0_UCAP;
                uint32_t interval;
                if (read(io, r, 0, TB_CFG_SWITCH, cap + TMU_RTR_CS_3, 1, &interval) != ConfigRead::Ok) return false;
                sw.tmuInterval = interval >> TMU_RTR_CS_3_TS_PACKET_INTERVAL_SHIFT;
            }
        } else if (kind == TB_SWITCH_CAP_VSE) {
            switch ((data[0] >> 16) & 255) {
                case TB_VSE_CAP_PLUG_EVENTS:
                    sw.plugCap = uint16_t(cap);
                    if (findPlug) return true;
                    break;
                case TB_VSE_CAP_LINK_CONTROLLER: sw.lcCap = uint16_t(cap); break;
                case TB_VSE_CAP_TIME2: sw.timeVsec = uint16_t(cap); break;
            }
            if (!(data[0] >> 24)) next = data[1] & 0xffff;
        } else return fail("unknown router capability");
        cap = next;
    }
    return true;
}

template<class Reader> bool routerInfo(Reader &io, unsigned r, unsigned cap) {
    auto &sw = routers[r];
    if (!routerCaps(io, r, cap)) return false;
    drom[3] = 0;
    unsigned base = 0, ctl = 0;
    if (sw.usb4) {
        if (!usbDrom(io, r, 3, 1)) return false;
        if (!r && !drom[3]) return true;
    } else {
        if (!sw.plugCap ||
            read(io, r, 0, TB_CFG_SWITCH, sw.plugCap + 12, 1, &base) != ConfigRead::Ok ||
            read(io, r, 0, TB_CFG_SWITCH, sw.plugCap + 4, 1, &ctl) != ConfigRead::Ok ||
            base > 0xffff || (ctl & 0xa0) != 0x80) return fail("legacy EEPROM unavailable");
        if (!sw.fresh) {
            // Arm lane and DP notifications on an inherited router while
            // preserving the firmware's choice for its running xHCI.
            uint32_t events;
            if (read(io, r, 0, TB_CFG_SWITCH, sw.plugCap + 1, 1, &events) != ConfigRead::Ok) return false;
            if ((events & 0x78) && !io.write(sw.route, 0, TB_CFG_SWITCH, sw.plugCap + 1, events & ~0x78U))
                return fail("legacy hotplug enable failed");
        }
        if (!legacyDrom(io, r, base, 14, 2, ctl)) return false;
    }
    const unsigned size = 13 + ((drom[3] >> 16) & 0xfff);
    if (size < 16) return fail("short router DROM");
    if (sw.usb4 ? !usbDrom(io, r, 0, (size+3)/4) : !legacyDrom(io, r, base, 0, size, ctl)) return false;
    return parseDrom(r, size);
}
