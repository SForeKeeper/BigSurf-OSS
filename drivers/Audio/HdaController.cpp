// SPDX-License-Identifier: BSD-3-Clause
// Audio A2 controller discovery; see HdaController.hpp. Line references are to
// Linux v7.3 sound/soc/sof/intel unless a path is given.
#include "HdaController.hpp"

namespace BigSurfAudio {

const char *statusName(HdaStatus status) {
    switch (status) {
    case HdaStatus::Ok: return "ok";
    case HdaStatus::ResetEnterTimeout: return "reset-enter-timeout";
    case HdaStatus::ResetExitTimeout: return "reset-exit-timeout";
    case HdaStatus::UnsupportedLink: return "unsupported-link";
    case HdaStatus::NoSoundWireLink: return "no-soundwire-link";
    case HdaStatus::SublinkCount: return "sublink-count";
    case HdaStatus::BarTooSmall: return "bar-too-small";
    case HdaStatus::Acpi: return "acpi";
    case HdaStatus::LayoutChanged: return "layout-changed";
    }
    return "unknown";
}

namespace {

struct Discovery {
    Mmio &mmio;
    PciConfig &pci;
    Delay &delay;
    ControllerReport &r;

    // hda_dsp_ctrl_link_reset (hda-ctrl.c:30-56): update CRST, then poll it every
    // 0.5-1 ms until it matches or 100 ms pass.
    bool linkReset(bool reset) {
        const uint32_t want = reset ? 0 : Hda::GCTL_CRST;
        const uint32_t gctl = mmio.read32(Hda::GCTL);
        mmio.write32(Hda::GCTL, (gctl & ~Hda::GCTL_CRST) | want);
        const uint64_t deadline = delay.nowUs() + Hda::RESET_TIMEOUT_US;
        while (delay.nowUs() < deadline) {
            ++r.resetPolls;
            if ((mmio.read32(Hda::GCTL) & Hda::GCTL_CRST) == want) return true;
            delay.sleep(500, 1000);
        }
        r.status = reset ? HdaStatus::ResetEnterTimeout : HdaStatus::ResetExitTimeout;
        return false;
    }

    // hda_dsp_ctrl_get_caps (hda-ctrl.c:58-131)
    bool capabilities() {
        if (!linkReset(true) || !linkReset(false)) return false;   // :69-75
        uint32_t offset = mmio.read32(Hda::LLCH);                  // :77
        unsigned count = 0;
        do {
            const uint32_t at = offset & Hda::CAP_NEXT_MASK;
            const uint32_t cap = mmio.read32(at);                  // :83
            if (cap == 0xffffffffu) break;                         // :85-88
            ++r.capabilityCount;
            switch ((cap & Hda::CAP_ID_MASK) >> Hda::CAP_ID_SHIFT) {
            case Hda::CAP_PP: r.capPP = at; break;
            case Hda::CAP_SPIB: r.capSPIB = at; break;
            case Hda::CAP_DRSM: r.capDRSM = at; break;
            case Hda::CAP_GTS: r.capGTS = at; break;
            case Hda::CAP_ML: r.capML = at; break;
            default: break;
            }
            offset = cap & Hda::CAP_NEXT_MASK;                     // :127
        } while (count++ <= Hda::MAX_CAPS && offset);              // :128
        return true;
    }

    // hda_dsp_stream_init (hda-stream.c:918-939). Its checks that ISS and OSS are
    // below 16 (:929-939) cannot fail on 4-bit fields and are not repeated.
    void streams() {
        r.gcap = mmio.read32(Hda::GCAP);
        r.vmin = uint8_t(r.gcap >> 16);   // VMIN 0x02 and VMAJ 0x03 share GCAP's dword
        r.vmaj = uint8_t(r.gcap >> 24);
        r.inputStreams = uint8_t((r.gcap >> 8) & 0x0f);
        r.outputStreams = uint8_t((r.gcap >> 12) & 0x0f);
    }

    // hda_dsp_ctrl_misc_clock_gating (hda-ctrl.c:151-155) through
    // snd_sof_pci_update_bits (sound/soc/sof/ops.c:15-36): write only on change.
    void clockGating(bool enable) {
        const uint32_t old = pci.read32(Hda::PCI_CGCTL);
        const uint32_t value = (old & ~Hda::PCI_CGCTL_MISCBDCGE) | (enable ? Hda::PCI_CGCTL_MISCBDCGE : 0);
        if (value != old) pci.write32(Hda::PCI_CGCTL, value);
    }

    // hdaml_lnk_enum (hda-mlink.c:110-200) for link INDEX.
    bool enumerate(unsigned index) {
        MultiLink &l = r.links[index];
        const uint32_t base = r.capML + Hda::ML_BASE + Hda::ML_INTERVAL * index;   // :403
        l.lcap = mmio.read32(base + Hda::ML_LCAP);
        l.alt = l.lcap & Hda::ML_LCAP_ALT;
        if (!l.alt) {                                                             // :119-131
            l.sublinks = 1;
            l.lsdiid[0] = mmio.read16(base + Hda::ML_LSDIID);
            return true;
        }
        l.sublinks = uint8_t(((l.lcap & Hda::ML_LCAP_SLCOUNT_MASK) >> Hda::ML_LCAP_SLCOUNT_SHIFT) + 1);   // :138
        l.leptr = mmio.read32(base + Hda::ML_LEPTR);                              // :143
        l.elid = uint8_t(l.leptr >> Hda::ML_LEPTR_ID_SHIFT);
        l.offset = l.leptr & Hda::ML_LEPTR_PTR_MASK;
        switch (l.elid) {                                                         // :148-187
        case Hda::ML_ID_SDW:
            if (r.soundWire < 0) r.soundWire = int(index);
            return true;
        case Hda::ML_ID_SSP:
        case Hda::ML_ID_DMIC:
        case Hda::ML_ID_UAOL:
            return true;
        default:
            r.status = HdaStatus::UnsupportedLink;
            return false;
        }
    }

    // hda_bus_ml_init (hda-mlink.c:426-452): one enumeration of MLCD + 1 links.
    bool multiLink() {
        if (!r.capML) return true;                                                // :432-433
        r.multiLinkCount = mmio.read32(r.capML + Hda::ML_MLCD) + 1;              // :439
        // Fixed storage: a count past it means the read is not this controller's
        // (Lunar Lake has five links); Linux allocates one entry per link.
        if (r.multiLinkCount > kMaxMultiLinks) {
            r.status = HdaStatus::UnsupportedLink;
            return false;
        }
        for (unsigned i = 0; i < r.multiLinkCount; ++i)
            if (!enumerate(i)) return false;
        return true;
    }

    // hda_dsp_ctrl_init_chip (hda-ctrl.c:186-292), the parts that apply before
    // any stream or interrupt exists.
    bool initChip() {
        // :207 hda_codec_set_codec_wakeup is skipped: it wakes HDA-link codecs
        // (the display's audio codec), which this driver does not drive.
        clockGating(false);                                                       // :209
        const uint32_t gctl = mmio.read32(Hda::GCTL);                             // :212-215
        // Linux writes 32 bits at 0x0e, which also writes 0 to GSTS (0x10); GSTS
        // is write-1-to-clear, so a 16-bit WAKESTS write is the same and aligned.
        if (gctl & Hda::GCTL_CRST) mmio.write16(Hda::WAKESTS, Hda::WAKESTS_INT_MASK);
        bool ok = linkReset(true);                                                // :218-222
        if (ok) {
            delay.sleep(500, 1000);                                               // :224
            ok = linkReset(false);                                                // :227-231
        }
        if (ok) {
            delay.sleep(1000, 1200);                                              // :232
            const uint32_t v = mmio.read32(Hda::GCTL);                            // :235
            mmio.write32(Hda::GCTL, v | Hda::GCTL_UNSOL);
            ok = multiLink();                                                     // :238-243
        }
        if (ok) {
            // :245-276 are skipped: codec detection, CORB/RIRB and stream status
            // belong to HDA codecs and streams; INTSTS/INTCTL wait for the
            // interrupt handler (A3/A4); the position buffer for streams (A4).
            for (unsigned i = 0; i < r.multiLinkCount; ++i)                       // :285, hda-mlink.c:887-893
                mmio.write32(r.capML + Hda::ML_BASE + Hda::ML_INTERVAL * i + Hda::ML_LOSIDV, 0);
            r.gctl = mmio.read32(Hda::GCTL);
        }
        clockGating(true);                                                        // :290
        return ok;
    }

    // hda_sdw_check_lcount_ext (hda-dsp.c:1286-1309) and the sublink LSDIID
    // reads (hda-mlink.c:814-828).
    bool soundWire(uint64_t barLength) {
        if (r.soundWire < 0) {
            r.status = HdaStatus::NoSoundWireLink;
            return false;
        }
        MultiLink &l = r.links[r.soundWire];
        r.soundWireSublinks = l.sublinks;
        if (l.sublinks < r.acpi.count) {
            r.status = HdaStatus::SublinkCount;
            return false;
        }
        // The SoundWire shim and IP of sublink n sit at the LEPTR offset plus
        // 0x8000 n (hda-mlink.c:152-158, sdw_intel.h:121-122). Linux maps BAR0
        // and relies on the layout; an access past an IOKit mapping faults the
        // kernel, so the layout is checked once against the BAR here.
        if (uint64_t(l.offset) + uint64_t(Hda::SDW_INSTANCE_OFFSET) * l.sublinks > barLength) {
            r.status = HdaStatus::BarTooSmall;
            return false;
        }
        const uint32_t base = r.capML + Hda::ML_BASE + Hda::ML_INTERVAL * unsigned(r.soundWire);
        for (unsigned s = 0; s < l.sublinks && s < kMaxSublinks; ++s)
            l.lsdiid[s] = mmio.read16(base + Hda::ML_LSDIID + 2 * s);
        return true;
    }
};

// snd_sof_pci_update_bits (sound/soc/sof/ops.c:15-36) on the TCSEL/PGCTL byte: write only on change.
void pciUpdate(PciConfig &pci, uint8_t reg, uint32_t mask, uint32_t value) {
    const uint32_t old = pci.read32(reg);
    const uint32_t v = (old & ~mask) | (value & mask);
    if (v != old) pci.write32(reg, v);
}

}  // namespace

HdaStatus suspendController(Mmio &mmio, PciConfig &pci, Delay &delay, const ControllerReport &r) {
    // hda_dsp_ctrl_stop_chip: every stream's interrupt enables (:302-309).
    const unsigned streams = unsigned(r.inputStreams) + r.outputStreams;
    for (unsigned i = 0; i < streams; ++i) {
        const uint32_t sd = Hda::SD_BASE + Hda::SD_INTERVAL * i;
        const uint32_t ctl = mmio.read32(sd);
        if (ctl & Hda::SD_INT_MASK) mmio.write32(sd, ctl & ~Hda::SD_INT_MASK);
    }
    // SIE (:312-313), then CIE and GIE (:316-318).
    uint32_t v = mmio.read32(Hda::INTCTL);
    mmio.write32(Hda::INTCTL, v & ~Hda::INT_ALL_STREAM);
    v = mmio.read32(Hda::INTCTL);
    mmio.write32(Hda::INTCTL, v & ~(Hda::INT_CTRL_EN | Hda::INT_GLOBAL_EN));
    // Stream status (:321-326; 8-bit as the streams write SD_STS), WAKESTS (:330-331),
    // INTSTS (:336-337). No CORB/RIRB (:334, :339) and no position buffer (:342-346).
    for (unsigned i = 0; i < streams; ++i) mmio.write8(Hda::SD_BASE + Hda::SD_INTERVAL * i + Hda::SD_STS, Hda::SD_INT_MASK);
    mmio.write16(Hda::WAKESTS, Hda::WAKESTS_INT_MASK);
    mmio.write32(Hda::INTSTS, Hda::INT_CTRL_EN | Hda::INT_ALL_STREAM);
    // LP retention mode off (hda-dsp.c:843-844), then the controller into reset (:847).
    pciUpdate(pci, Hda::PCI_TCSEL, Hda::PCI_PGCTL_LSRMD, Hda::PCI_PGCTL_LSRMD);
    ControllerReport scratch = r;
    Discovery d{mmio, pci, delay, scratch};
    return d.linkReset(true) ? HdaStatus::Ok : scratch.status;
}

HdaStatus resumeController(Mmio &mmio, PciConfig &pci, Delay &delay, const ControllerReport &r) {
    pciUpdate(pci, Hda::PCI_TCSEL, Hda::PCI_TCSEL_MASK, 0);   // hda-dsp.c:871
    ControllerReport now;
    now.capML = r.capML;
    Discovery d{mmio, pci, delay, now};
    if (!d.initChip()) return now.status;                     // hda-dsp.c:874
    if (now.multiLinkCount != r.multiLinkCount || now.soundWire != r.soundWire) return HdaStatus::LayoutChanged;
    const MultiLink &a = now.links[now.soundWire], &b = r.links[r.soundWire];
    if (a.offset != b.offset || a.sublinks != b.sublinks || a.lcap != b.lcap) return HdaStatus::LayoutChanged;
    return HdaStatus::Ok;
}

ControllerReport discoverController(Mmio &mmio, PciConfig &pci, Delay &delay, uint64_t barLength, AcpiNode sndwDsd,
                                    const AcpiScope &sndwScope) {
    ControllerReport r;
    Discovery d{mmio, pci, delay, r};
    // hda_init (hda.c:503-560) then hda_dsp_probe (hda.c:803-) up to hda_init_caps.
    if (!d.capabilities()) return r;
    d.streams();
    if (!d.initChip()) return r;
    // hda_init_caps (hda.c:643-671): the ACPI scan, then the hardware check.
    r.acpiStatus = decodeController(sndwDsd, sndwScope, r.acpi);
    if (r.acpiStatus != AcpiStatus::Ok) {
        r.status = HdaStatus::Acpi;
        return r;
    }
    d.soundWire(barLength);
    return r;
}

const char *pciPowerName(PciPower p) {
    switch (p) {
    case PciPower::NotRun: return "not-run";
    case PciPower::AlreadyD0: return "d0";
    case PciPower::PoweredUp: return "powered-up";
    case PciPower::NoCapability: return "no-pm-capability";
    case PciPower::Absent: return "absent";
    case PciPower::Refused: return "refused";
    }
    return "unknown";
}

PciPowerReport pciPowerUp(PciConfig &pci, Delay &delay, uint8_t pmCap, uint64_t bar0Address) {
    PciPowerReport r;
    if (!pmCap) {
        r.result = PciPower::NoCapability;
        return r;
    }
    const uint8_t csr = uint8_t(pmCap + Hda::PCI_PM_CTRL);
    const uint32_t before = pci.read32(csr);
    r.pmcsrBefore = r.pmcsrAfter = uint16_t(before);
    if (r.pmcsrBefore == 0xffff) {
        r.result = PciPower::Absent;
        return r;
    }
    const unsigned state = r.pmcsrBefore & Hda::PCI_PM_CTRL_STATE_MASK;
    if (state == 0) {
        r.result = PciPower::AlreadyD0;
        return r;
    }
    // The word forced to 0; the bytes above it (PMCSR_BSE, Data) are read-only.
    pci.write32(csr, before & 0xffff0000u);
    if (state == 3) delay.sleep(Hda::PCI_PM_D3HOT_WAIT_US, Hda::PCI_PM_D3HOT_WAIT_US);
    else if (state == 2) delay.sleep(Hda::PCI_PM_D2_DELAY_US, Hda::PCI_PM_D2_DELAY_US);
    r.pmcsrAfter = uint16_t(pci.read32(csr));
    if (r.pmcsrAfter == 0xffff || (r.pmcsrAfter & Hda::PCI_PM_CTRL_STATE_MASK) != 0) {
        r.result = PciPower::Refused;
        return r;
    }
    r.result = PciPower::PoweredUp;
    if (state == 3 && !(r.pmcsrBefore & Hda::PCI_PM_CTRL_NO_SOFT_RESET)) {
        // pci_restore_bars for the one BAR in use: a 64-bit memory BAR, its low
        // four bits read-only.
        const uint32_t low = pci.read32(Hda::PCI_BAR0), high = pci.read32(Hda::PCI_BAR0 + 4);
        if ((uint64_t(high) << 32 | (low & ~0xfu)) != (bar0Address & ~uint64_t(0xf))) {
            pci.write32(Hda::PCI_BAR0, uint32_t(bar0Address) & ~0xfu);
            pci.write32(Hda::PCI_BAR0 + 4, uint32_t(bar0Address >> 32));
            r.barRestored = true;
        }
    }
    return r;
}

const char *interruptKindName(InterruptKind k) {
    switch (k) {
    case InterruptKind::None: return "none";
    case InterruptKind::Msi: return "msi";
    case InterruptKind::Legacy: return "legacy";
    }
    return "unknown";
}

InterruptChoice chooseInterrupt(const uint32_t *types, unsigned count) {
    InterruptChoice c;
    for (unsigned i = 0; i < count; ++i) {
        if (types[i] & kInterruptTypeMessaged) {
            c.kind = InterruptKind::Msi;
            c.index = int(i);
            return c;
        }
    }
    if (count) {   // "use legacy interrupt mode" (hda.c:877-884): the function's first source
        c.kind = InterruptKind::Legacy;
        c.index = 0;
    }
    return c;
}

}  // namespace BigSurfAudio
