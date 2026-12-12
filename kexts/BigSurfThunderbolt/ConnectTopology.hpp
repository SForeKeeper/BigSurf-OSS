// #966: ask the Thunderbolt controller's firmware connection manager to build its tunnels (BigSurfThunderbolt).
//
// macOS has no connection manager for Lunar Lake's integrated Thunderbolt/USB4 controller (NHI 8086:a833/a834;
// #69), so a Thunderbolt display has a DisplayPort tunnel only when the boot firmware built one before the kernel
// started. The firmware builds it by sending the controller's firmware connection manager the "connect topology"
// command; the platform's ASL sends the same command whenever the controller returns from D3cold in firmware
// connection manager mode, the mode a system without the USB4 _OSC handshake stays in:
//
//   TcssSsdt \_SB.PC00.TDM0.CNTP: DFPE (0xFC bit 1) = 1 with DMAD (0xFC bits 31:24) = 0x22, wait for INFR
//   (0xC8 bit 31), ITMB(0x3E): P2TB (0xF0) = 0x3E | 1; then WFCC: wait for TB2P (0xEC) bit 0, P2TB = 0, wait for
//   the bit to clear; DFPE = 0.
//
// Those are the registers of Linux's Ice Lake and later NHI operations (refs/linux/drivers/thunderbolt/pci.c,
// nhi_regs.h): VS_CAP_22 force power (icl_nhi_force_power, 350 polls of VS_CAP_9 FW_READY 3 ms apart), and the LC
// mailbox VS_CAP_19 (command << 1 | valid) / VS_CAP_18 done (icl_nhi_lc_mailbox_cmd, _cmd_complete, 1 ms polls).
// Linux icm_probe has no Lunar Lake ICM entry. The 0x1F command used at startup comes from the Surface ASL.
//
// When no tunnel comes up, connectTopology() leaves ForcePower set and D3coldEnable clear, which is how Surface
// Lunar Lake UEFI hands over a boot without a tunnel (VS_CAP_22 = 0x22061002) and how Linux leaves the controller
// after icl_nhi_resume. That keeps the host router and the Type-C subsystem's PLL (SE_TCSS_PLL) powered. When a
// tunnel comes up, ForcePower is cleared only if this operation set it.
//
// The idle NHI gives that power up for a standby interval only (#1041, #1057): standbyRelease() when the interval
// begins and standbyRestore() when it ends, both described where they are defined below.
//
// The command is sent only when neither Thunderbolt root port has a link, that is when the firmware has built no
// PCIe tunnel. A display that tunnels PCIe as well as DisplayPort (the Studio Display XDR's hub does) shows the
// state of the whole topology there: 0x3041 (data link layer active, x4) in a lit boot, 0x1001 in a dark one.
//
// When connect topology brings no link, the firmware's second sequence is tried once, the one its platform _OSC
// handler runs for an OS without native USB4 (DSDT \_SB.DOCM -> TDM0.STCM(0) -> CHCM(0), also run by _WAK(4)):
// command 0x22, firmware connection manager mode (CMMB(0): ITMB(0x44), a 500 ms wait), then connect topology
// again. That covers both ways the first command fails: it completes and connects nothing, or it is never
// answered. The second is what the Surface does in a dark boot (run 1121j: firmware ready with force power
// already set, VS_CAP_22 0x22061002, VS_CAP_9 0x80000f01, and VS_CAP_18 done never set in 5 s, at boot and again
// half an hour later), which is a controller whose firmware connection manager is not running. Report.step says
// which sequence brought the link: 1 connect topology, 2 the mode command and connect topology.
//
// Before the commands the firmware's own power-on steps are done when their state asks for it, as the ASL does
// when the OS turns the controller's power resources on (D3C._ON: TCON; TBT0._ON: TG0N -> TDM0.D3CX): the Type-C
// subsystem's D3cold request in the IOM (TD3C, IOM + 0x40 bit 15, set by TCOF when the OS puts the devices to
// sleep) is withdrawn through TCON, and the NHI's D3cold enable (DD3E, VS_CAP_22 bit 0) is cleared. The dark boot
// of run 1121j read both clear.
//
// connectTopology() is one operation of the driver that owns the NHI, run through its command gate. Io gives it
// the NHI's configuration space (read, write), the two root ports' Link Status (linkActive), the IOM's D3cold
// request through the platform's ACPI (iomD3cold: 1 requested, 0 not, -1 not readable; exitIomD3cold) and sleepMs.
#pragma once
#include <stdint.h>
#include "../BigSurfPower/StandbyPeer.hpp"

namespace bstb {
constexpr uint8_t VendorDevice = 0x00;
constexpr uint8_t VsCap9 = 0xc8;
constexpr uint32_t FwReady = 1u << 31;
constexpr uint8_t VsCap15 = 0xe0, VsCap16 = 0xe4;  // LTR as programmed, the largest LTR the controller takes
constexpr uint8_t VsCap18 = 0xec;
constexpr uint32_t Done = 1u << 0;
constexpr uint8_t VsCap19 = 0xf0;
constexpr uint32_t Valid = 1u << 0;
constexpr unsigned CommandShift = 1;
constexpr uint8_t VsCap22 = 0xfc;
constexpr uint32_t D3coldEnable = 1u << 0;
constexpr uint32_t ForcePower = 1u << 1;
constexpr uint32_t DmaDelayMask = 0xffu << 24;
constexpr uint32_t DmaDelay = 0x22u << 24;
constexpr uint32_t ConnectTopology = 0x1f;
constexpr uint32_t FirmwareCmMode = 0x22;

constexpr unsigned ReadyRetries = 350, ReadyStepMs = 3;  // icl_nhi_force_power
constexpr unsigned DoneMs = 5000;                        // the firmware's connect topology wait (WFCC)
constexpr unsigned ModeMs = 500;                         // CMMB: WTBS(0x01F4)
constexpr unsigned ClearMs = 500;                        // ICL_LC_MAILBOX_TIMEOUT
constexpr unsigned LinkMs = 3000, LinkStepMs = 50;       // the root port's link after the tunnel exists

// Link Status of a root port: data link layer active (bit 13). A port in D3cold reads all ones.
constexpr bool linkUp(uint16_t linkStatus) {return linkStatus != 0xffff && (linkStatus & 0x2000);}

enum class Result : uint8_t {
    None,
    TunnelPresent,     // a root port had a link: nothing sent
    Connected,         // the command completed and a root port link came up
    TunnelAbsent,      // both sequences ran and no root port link came up: the firmware found nothing to tunnel
    ControllerAbsent,  // the NHI's vendor ID reads all ones (the controller is in D3cold): nothing sent
    FirmwareNotReady,  // forced power, the firmware never reported ready: nothing sent
    MailboxTimeout,    // neither connect topology nor the mode command ever reported done
    ConnectTimeout,    // the mode command reported done, the connect topology after it never did
};

inline const char *name(Result r) {
    switch (r) {
    case Result::TunnelPresent: return "tunnel present";
    case Result::Connected: return "connected";
    case Result::TunnelAbsent: return "tunnel absent";
    case Result::ControllerAbsent: return "controller absent";
    case Result::FirmwareNotReady: return "firmware not ready";
    case Result::MailboxTimeout: return "mailbox timeout";
    case Result::ConnectTimeout: return "connect timeout";
    default: return "none";
    }
}

struct Report {
    Result result = Result::None;
    uint32_t vendor = 0, vsCap22 = 0, vsCap9 = 0, vsCap18 = 0;  // as read: VS_CAP_22 before the commands
    uint32_t readyMs = 0, connectMs[2] = {0, 0}, modeMs = 0, linkMs = 0;  // connect topology: first, second
    uint8_t step = 0, commands = 0;
    int8_t iomD3cold = -1;  // the IOM's D3cold request when the operation started
    bool linkBefore = false, linkAfter = false, connectDone[2] = {false, false}, modeDone = false, iomExit = false;
};

// A write to debug.bigsurftb. 1 runs connectTopology(). The others are the only writes to the firmware's CMOS the
// driver makes; each is one byte, on request, and no operation of the driver makes one by itself (Io has no CMOS
// access): 2 writes extended CMOS 0xF3 = 0 (the DSDT's WRCM with Zero), 0xF400 | v writes 0xF4 = v (its WVCM;
// any byte, so that the value read before a change can be written back). What the firmware does with either
// byte at boot is not known from the ASL, which is why nothing writes them unasked.
constexpr uint8_t CmosSleepMark = 0xf3, CmosOsRecord = 0xf4;
struct Request {
    enum Kind : uint8_t { Invalid, Connect, Cmos } kind;
    uint8_t index, value;
};
constexpr Request request(int value) {
    return value == 1 ? Request {Request::Connect, 0, 0}
         : value == 2 ? Request {Request::Cmos, CmosSleepMark, 0}
         : value >= 0xf400 && value <= 0xf4ff ? Request {Request::Cmos, CmosOsRecord, uint8_t(value & 0xff)}
         : Request {Request::Invalid, 0, 0};
}

template <class Io> void forcePower(Io &io, bool on) {
    uint32_t value = io.read(VsCap22);
    if (on) value = (value & ~DmaDelayMask) | DmaDelay | ForcePower;
    else value &= ~ForcePower;
    io.write(VsCap22, value);
}

// icl_nhi_lc_mailbox_cmd and _cmd_complete: the command with the valid bit, done polled 1 ms apart, the valid bit
// cleared; then, as the firmware's WFCC, done polled until it is clear again.
template <class Io> bool mailbox(Io &io, Report &r, uint32_t command, unsigned limitMs, uint32_t &waitedMs) {
    io.write(VsCap19, (command << CommandShift) | Valid);
    ++r.commands;
    waitedMs = 0;
    bool done = false;
    for (;;) {
        r.vsCap18 = io.read(VsCap18);
        done = r.vsCap18 & Done;
        if (done || waitedMs >= limitMs) break;
        io.sleepMs(1);
        ++waitedMs;
    }
    io.write(VsCap19, 0);
    for (unsigned ms = 0; done; ++ms) {
        if (!(io.read(VsCap18) & Done) || ms >= ClearMs) break;
        io.sleepMs(1);
    }
    return done;
}

// icl_nhi_force_power's wait: VS_CAP_9 FW_READY polled ReadyRetries times, ReadyStepMs apart.
template <class Io> bool firmwareReady(Io &io, uint32_t &vsCap9, uint32_t &waitedMs) {
    for (unsigned i = 0; i < ReadyRetries; ++i) {
        vsCap9 = io.read(VsCap9);
        if (vsCap9 & FwReady) return true;
        io.sleepMs(ReadyStepMs);
        waitedMs += ReadyStepMs;
    }
    return false;
}

template <class Io> bool linkWithin(Io &io, Report &r) {
    r.linkMs = 0;
    for (;;) {
        r.linkAfter = io.linkActive();
        if (r.linkAfter || r.linkMs >= LinkMs) return r.linkAfter;
        io.sleepMs(LinkStepMs);
        r.linkMs += LinkStepMs;
    }
}

template <class Io> Report connectTopology(Io &io) {
    Report r;
    r.vendor = io.read(VendorDevice);
    if (r.vendor == 0xffffffffu) {
        r.result = Result::ControllerAbsent;
        return r;
    }
    r.linkBefore = r.linkAfter = io.linkActive();
    if (r.linkBefore) {
        r.result = Result::TunnelPresent;
        return r;
    }
    r.iomD3cold = int8_t(io.iomD3cold());
    if (r.iomD3cold == 1) r.iomExit = io.exitIomD3cold();
    r.vsCap22 = io.read(VsCap22);
    const bool forced = !(r.vsCap22 & ForcePower);
    io.write(VsCap22, (r.vsCap22 & ~(DmaDelayMask | D3coldEnable)) | DmaDelay | ForcePower);
    const bool ready = firmwareReady(io, r.vsCap9, r.readyMs);
    if (!ready) r.result = Result::FirmwareNotReady;
    else {
        r.connectDone[0] = mailbox(io, r, ConnectTopology, DoneMs, r.connectMs[0]);  // CNTP
        if (r.connectDone[0] && linkWithin(io, r)) r.step = 1;
        else if ((r.modeDone = mailbox(io, r, FirmwareCmMode, ModeMs, r.modeMs))) {  // CHCM(0)
            r.connectDone[1] = mailbox(io, r, ConnectTopology, DoneMs, r.connectMs[1]);
            if (r.connectDone[1] && linkWithin(io, r)) r.step = 2;
            else if (!r.connectDone[1]) r.result = Result::ConnectTimeout;
        } else if (!r.connectDone[0]) r.result = Result::MailboxTimeout;
    }
    // Without a tunnel ForcePower stays as written above, whoever set it first: nothing else holds the Type-C
    // subsystem up for a device plugged in later (the file header has the reason).
    if (r.linkAfter && forced) forcePower(io, false);
    if (r.result == Result::None) r.result = r.linkAfter ? Result::Connected : Result::TunnelAbsent;
    return r;
}

// The standby interval's release of the idle NHI and its return (#1041, #1057).
//
// With ForcePower set the host router and SE_TCSS_PLL stay on, which keeps the package out of its deepest idle
// state while the display sleeps. With ForcePower cleared for the whole boot, a device plugged into a Type-C port
// after standby intervals was not seen again until a reboot (an iPad on the Surface's USB-C port, 25G241: its
// first USB 2 attach arrived and the attach after its mode switch never did; in a boot without an interval the
// same release did no harm). A release lasts for the interval and requires the router to have no downstream
// Thunderbolt/USB4 device or active tunnel. Plain USB traffic uses the xHCI.
//
// Linux for comparison (drivers/thunderbolt, the commit pinned in refs.lock): the idle NHI runtime-suspends 15 s
// after its last use (nhi_probe, TB_AUTOSUSPEND_DELAY) through icl_nhi_suspend, which does nothing while a
// Thunderbolt device is connected (icl_nhi_is_device_connected) and otherwise
// clears ForcePower; every resume is icl_nhi_resume: ForcePower, the firmware-ready wait, the LTR. The differences
// here, each with its reason:
//   - Display wake ends a release. The native CM arms USB4 port wake as in tb_switch_suspend, but delivery
//     of a dark attachment through NHI PME is unverified on this platform. It scans every lane on return.
//   - tb_tunnel_one_dp holds runtime PM on both endpoints. The native CM checks its committed inventory
//     and outstanding work. Both CM modes also sample the PCIe root links and the local IOM mux state
//     around PCI save. A connected Thunderbolt mux or Thunderbolt-sourced HPD keeps the router in D0.
//   - Lunar Lake is absent from icm_probe, so icl_nhi_suspend skips PREPARE_FOR_RESET.
//     The Surface firmware's TBOF -> TG0F -> D3CE also enables D3cold without this command.
//   - D3coldEnable is set with the release and cleared with the return (TcssSsdt TDM0.D3CE and D3CX). Linux leaves
//     that to the ACPI power resources the PCI core turns off and on; macOS evaluates neither.
//   - The return withdraws the IOM's D3cold request through TCON when it reads set, before the NHI is brought to
//     D0. On Linux that is D3C._ON, run by the PCI core before icl_nhi_resume.
enum class Kept : uint8_t {
    None,           // released
    Tunnel,         // a PCIe root link or Thunderbolt DP HPD source is selected
    ThunderboltDevice,  // the IOM reports Thunderbolt/USB4 mode
    PciD3,          // the PCI save or D3 transition failed
    UnknownMode,    // firmware has not reported a recognized mux activity
    TopologyWork,   // the native CM has an outstanding consumer or an attachment change
    RouterSleep,    // the idle router did not acknowledge its wake or sleep configuration
    PortsUnread,    // the IOM's port status could not be read
};

inline const char *name(Kept k) {
    switch (k) {
    case Kept::Tunnel: return "tunnel";
    case Kept::ThunderboltDevice: return "Thunderbolt/USB4 device";
    case Kept::PciD3: return "PCI D3 failed";
    case Kept::UnknownMode: return "unknown port mode";
    case Kept::TopologyWork: return "topology work";
    case Kept::RouterSleep: return "router sleep failed";
    case Kept::PortsUnread: return "ports unread";
    default: return "none";
    }
}

// IOM_TYPEC_SW_CONFIGURATION_1 (TcssSsdt IOMR Offset 0x40): bit 15 TD3C, bit 16 TACK, bit 17 DPOF.
// DSDT PEPD._DSM Intel function 5 sets \_SB.PC00.DPOF = 1 on S0ix entry (after Intel 3, Microsoft 3, Microsoft 7)
// when TXHC is present and TDM0._STA == 0x0f && TDM0.SCME == 0 (else TDM1._STA == 0x0f && TDM1.SCME == 0), and
// Intel function 6 clears DPOF = 0 first on S0ix exit (before Microsoft 9/8/4, Intel 4 and dpm_resume; Linux
// drivers/acpi/x86/s2idle.c:acpi_s2idle_prepare_late_lps0, acpi_s2idle_restore_early_lps0) (#1052).
//
// BigSurfPower omits raw PEPD._DSM Intel function 5/6 because GUAM(1) -> SPL1() also decrements MCHBAR PWRU and
// overwrites PPL1, and instead dispatches StandbyPepdLps0Function at DsmPairs[4] to PepdIomDpOff under
// BigSurfThunderbolt's command gate (the same gate that runs TCON's TD3C = 0 write; TACK has no software writers
// and TCOF runs only in ACPI D3C._OFF during system sleep after runtime standby exits).
//
// Rejects all-ones (0xffffffff) IOM reads before writing and on readback, latches `held = true` before writing DPOF
// on entry so a failed readback still owes the exit clear. TCON needs this same register for TD3C and TACK.
constexpr unsigned IomSwConfig1 = 0x40;
constexpr uint32_t IomDpOff = 1u << 17;
constexpr uint32_t iomSwConfigDpOff(uint32_t reg, bool dpOff) {
    return dpOff ? (reg | IomDpOff) : (reg & ~IomDpOff);
}

struct PepdIomDpOff {
    bool held {};
    bool lastSet {};
    bool lastCleared {};

    template <class DpIo>
    bool enter(DpIo &io) {
        lastSet = false;
        if (!io.txhcPresent()) return true;
        bool shouldSet = false;
        if (io.tdmPresent(0)) {
            uint64_t sta = 0, scme = 1;
            if (!io.tdmSta(0, sta)) return false;
            if (sta == 0x0fU) {
                if (!io.tdmScme(0, scme)) return false;
                shouldSet = scme == 0U;
            }
        } else if (io.tdmPresent(1)) {
            uint64_t sta = 0, scme = 1;
            if (!io.tdmSta(1, sta)) return false;
            if (sta == 0x0fU) {
                if (!io.tdmScme(1, scme)) return false;
                shouldSet = scme == 0U;
            }
        }
        if (!shouldSet) return true;
        uint32_t before = 0xffffffffU;
        if (!io.readSwConfig1(before) || before == 0xffffffffU) return false;
        held = true;
        if (!io.writeSwConfig1(iomSwConfigDpOff(before, true))) return false;
        uint32_t after = 0xffffffffU;
        if (!io.readSwConfig1(after) || after == 0xffffffffU || !(after & IomDpOff)) return false;
        lastSet = true;
        return true;
    }

    template <class DpIo>
    bool leave(DpIo &io) {
        lastCleared = false;
        if (!io.txhcPresent() && !held) return true;
        uint32_t before = 0xffffffffU;
        if (!io.readSwConfig1(before) || before == 0xffffffffU) return false;
        if (!io.writeSwConfig1(iomSwConfigDpOff(before, false))) return false;
        uint32_t after = 0xffffffffU;
        if (!io.readSwConfig1(after) || after == 0xffffffffU || (after & IomDpOff) != 0U) return false;
        held = false;
        lastCleared = true;
        return true;
    }
};

// TcssSsdt TXHC.RHUB.SS01..SS04 assign USB4 ports 0/1 to TDM0 and 2/3 to TDM1.
// intel_pmc_mux's update_port_status indexes the IOM words by USB3 port minus one.
constexpr unsigned firstRouterPort(unsigned nhiFunction) { return nhiFunction == 2 ? 0 : 2; }

// pmc_usb_mux_tbt and pmc_usb_mux_usb4 accept the same two IOM activity types. A
// Thunderbolt HPD source keeps the router powered even while the sink drives HPD low.
// Native DP Alt Mode has its own HPD source and uses the Type-C display lanes directly.
inline Kept routerPortHold(const uint32_t *ports) {
    if (!ports) return Kept::PortsUnread;
    constexpr uint32_t connected = 1u << 31;
    constexpr uint32_t hpdSourceTbt = 1u << 14;
    constexpr unsigned tbt = 0x7, altModeTbtUsb = 0xd;
    for (unsigned i = 0; i < 2; ++i) {
        const uint32_t status = ports[i];
        if (status == 0xffffffffu) return Kept::PortsUnread;
        if (!(status & connected)) continue;
        const unsigned activity = (status >> 6) & 0xf;
        if (activity == tbt || activity == altModeTbtUsb) return Kept::ThunderboltDevice;
        if (status & hpdSourceTbt) return Kept::Tunnel;
        // intel_pmc_mux defines USB, safe, native DP, DP multi-function and
        // USB Alt Mode. An unrecognized connected mode cannot establish router idleness.
        if (activity != 3 && activity != 4 && activity != 5 && activity != 6 && activity != 0xc)
            return Kept::UnknownMode;
    }
    return Kept::None;
}

struct ReleaseReport {
    Kept kept = Kept::None;
    bool forceCleared = false, enteredD3 = false;
    uint32_t vsCap22 = 0;
};

// Under the NHI gate. An odd edge is an active interval. Keep firmware recovery owed
// after a failed D3 write, but count only completed intervals and their returns.
struct StandbyState {
    uint32_t edge {}, releases {}, kept {}, restores {};
    bool held {}, enteredD3 {}, failedEntry {};

    bool needsRestore(uint32_t newest) const { return held && newest != edge; }
    bool needsRelease(uint32_t newest) const {
        return (newest & 1) && !held && !(failedEntry && newest == edge);
    }
    void released(uint32_t newest, const ReleaseReport &report) {
        edge = newest;
        held = report.forceCleared;
        enteredD3 = report.enteredD3;
        failedEntry = report.kept == Kept::PciD3 || report.kept == Kept::RouterSleep;
        if (enteredD3) ++releases;
        else ++kept;
    }
    template<class Restore> bool resume(Restore restore) {
        if (!held) return true;
        if (!restore()) return false;
        if (enteredD3) ++restores;
        held = false;
        return true;
    }
    template<class Release, class Restore> void apply(uint32_t newest, Release release, Restore restore) {
        if (needsRestore(newest) && !resume(restore)) return;
        if (!needsRelease(newest)) return;
        released(newest, release());
        if (failedEntry) resume(restore);
    }
};

// IOPCIDevice::setPCIPowerState records On before the physical D0 write. Drive PMCSR
// under arbitration and use a permanent bridge shadow so both steps can be retried.
// TDM0 can lose its shared supply immediately after D3 entry. Only the caller can
// bring it back through DPOF and TCON, before attempting the PCI restore.
struct NhiPciState {
    static constexpr unsigned Pmcsr = 0x84;
    uint16_t pmcsr = 0xffff, entryPmcsr = 0xffff;
    uint16_t command {};
    uint32_t bar0 {}, barHigh {};
    bool restoreDue {};

    template<class Pci, class Delay, class Prepare> bool enter(Pci &pci, Delay delayMs, Prepare prepare) {
        entryPmcsr = 0xffff;
        if (!pci.lockForArbitration()) return false;
        pmcsr = pci.configRead16(Pmcsr);
        bool entered = false;
        if (!restoreDue && (pmcsr & 3) == 0) {
            command = pci.configRead16(bsp::StandbyPciCommand);
            bar0 = pci.configRead32(bsp::StandbyPciBar0);
            if ((bar0 & 7) == 4) barHigh = pci.configRead32(bsp::StandbyPciBar0 + 4);
            if (command != 0xffff && bar0 != 0xffffffff &&
                pci.saveDeviceState(bsp::StandbyPciShadowPermanent) == 0 && prepare()) {
                restoreDue = true;
                // PME_Status is write-one-to-clear. Preserve pending wake and PME_Enable.
                pci.configWrite16(Pmcsr, (pmcsr & ~bsp::StandbyPciPmcsrPmeStatus) | 3);
                delayMs(bsp::StandbyPciD3hotDelayMs);
                entryPmcsr = pmcsr = pci.configRead16(Pmcsr);
                entered = (pmcsr & 3) == 3;
            }
        }
        pci.unlockForArbitration();
        return entered;
    }

    // Split native replay at the bridge call. A thread call runs that step
    // outside both the NHI gate and PCI arbitration, then verifies its shadow.
    template<class Pci, class Delay> void powerUpLocked(Pci &pci, Delay delayMs) {
        pmcsr = pci.configRead16(Pmcsr);
        if (restoreDue && pmcsr != 0xffff && (pmcsr & 3)) {
            pci.configWrite16(Pmcsr, pmcsr & ~(bsp::StandbyPciPmcsrPmeStatus | 3));
            delayMs(bsp::StandbyPciD3hotDelayMs);
            pmcsr = pci.configRead16(Pmcsr);
        }
    }
    template<class Pci> void verifyReplayLocked(Pci &pci) {
        // IOPCIBridge may return success after a failed internal replay.
        pmcsr = pci.configRead16(Pmcsr);
        restoreDue = (pmcsr & 3) != 0 || pci.configRead16(bsp::StandbyPciCommand) != command ||
                     pci.configRead32(bsp::StandbyPciBar0) != bar0 ||
                     ((bar0 & 7) == 4 && pci.configRead32(bsp::StandbyPciBar0 + 4) != barHigh);
    }
    template<class Pci, class Delay> bool prepareNativeReplay(Pci &pci, Delay delayMs) {
        if (!pci.lockForArbitration()) return false;
        powerUpLocked(pci, delayMs);
        pci.unlockForArbitration();
        return (pmcsr & 3) == 0;
    }
    template<class Pci> void finishNativeReplay(Pci &pci) {
        if (!pci.lockForArbitration()) return;
        verifyReplayLocked(pci);
        pci.unlockForArbitration();
    }
    template<class Pci, class Delay> bool restore(Pci &pci, Delay delayMs) {
        if (!pci.lockForArbitration()) return false;
        powerUpLocked(pci, delayMs);
        if (restoreDue && (pmcsr & 3) == 0 && pci.restoreDeviceState(0) == 0)
            verifyReplayLocked(pci);
        pci.unlockForArbitration();
        return !restoreDue && (pmcsr & 3) == 0;
    }
};

// A refused native handover owes the firmware its pre-probe D-state. Keep
// PME_Status (W1C) intact. TDM0 can become config-inaccessible on entering D3.
template<class Pci, class Delay>
bool restorePreparationPower(Pci &pci, uint16_t original, Delay delayMs) {
    if (!pci.lockForArbitration()) return false;
    uint16_t pm = pci.configRead16(NhiPciState::Pmcsr);
    unsigned target = original & 3;
    if (pm != 0xffff && (pm & 3) != target) {
        pci.configWrite16(NhiPciState::Pmcsr, uint16_t((pm & ~(bsp::StandbyPciPmcsrPmeStatus | 3)) | target));
        delayMs(bsp::StandbyPciD3hotDelayMs);
        pm = pci.configRead16(NhiPciState::Pmcsr);
        if (pm == 0xffff && target == 3) { pci.unlockForArbitration(); return true; }
    }
    pci.unlockForArbitration();
    return pm != 0xffff && (pm & 3) == target;
}

// didTerminate keeps the provider attached until every owned step completes.
// The work-loop retry enters here with the same state after an inaccessible IOM,
// failed PCI replay or firmware-ready timeout.
template<class Clear, class Firmware, class Pci>
bool finishTermination(StandbyState &standby, const PepdIomDpOff &dpOff, const NhiPciState &pci,
                       Clear clear, Firmware firmware, Pci restorePci) {
    if (dpOff.held && !clear()) return false;
    if (standby.held) return standby.resume(firmware);
    return !pci.restoreDue || restorePci();
}

// Caller owns the NHI gate. Read the two local mux words only when both root
// links are down. The PCI D3 transition follows icl_nhi_suspend on Linux.
template <class Io, class Topology, class EnterD3hot>
ReleaseReport standbyReleaseIfIdle(Io &io, Topology topology, EnterD3hot enterD3hot) {
    ReleaseReport r;
    r.kept = topology();
    if (r.kept != Kept::None) return r;
    r.enteredD3 = enterD3hot([&] {
        // PCI arbitration and the bridge snapshot can sleep while the firmware
        // negotiates. Sample again with the shadow saved, before either power write.
        r.kept = topology();
        if (r.kept != Kept::None) return false;
        r.vsCap22 = io.read(VsCap22);
        io.write(VsCap22, (r.vsCap22 & ~ForcePower) | D3coldEnable);
        r.forceCleared = true;
        return true;
    });
    if (!r.enteredD3 && r.kept == Kept::None) r.kept = Kept::PciD3;
    return r;
}

template<class Io, class ReadPorts, class EnterD3hot>
ReleaseReport standbyRelease(Io &io, ReadPorts readPorts, EnterD3hot enterD3hot) {
    return standbyReleaseIfIdle(io, [&] { return io.linkActive() ? Kept::Tunnel : routerPortHold(readPorts()); },
                                enterD3hot);
}

// System-sleep counterpart to standbyRelease (#1052): matches Linux icl_nhi_suspend_noirq ->
// icl_nhi_suspend (drivers/thunderbolt/pci.c:373-403) for S0ix (!pm_suspend_via_firmware()).
// Clears ForcePower and sets D3coldEnable in VS_CAP_22 when no tunnel or USB4/TB device is
// attached, but leaves PCI config save and PMCSR=D3hot to IOPCIDevice::setPowerState(0) so
// IOPCIFamily owns the PCI D-state transition from D0.
template<class Io, class ReadPorts>
ReleaseReport systemSleepSuspend(Io &io, ReadPorts readPorts) {
    ReleaseReport r;
    r.kept = io.linkActive() ? Kept::Tunnel : routerPortHold(readPorts());
    if (r.kept != Kept::None) return r;
    r.vsCap22 = io.read(VsCap22);
    io.write(VsCap22, (r.vsCap22 & ~ForcePower) | D3coldEnable);
    r.forceCleared = true;
    return r;
}

// Under the NHI gate. Tracks TDM0 firmware power across macOS system sleep (setPowerState(0/1)).
struct SystemSleepState {
    uint32_t suspends {}, kept {}, resumes {};
    bool suspended {}, forceCleared {};

    template<class Suspend> bool suspend(Suspend doSuspend) {
        if (suspended) return false;
        const ReleaseReport r = doSuspend();
        suspended = true;
        forceCleared = r.forceCleared;
        if (forceCleared) ++suspends;
        else ++kept;
        return forceCleared;
    }

    template<class Restore> bool resume(Restore restore) {
        if (!suspended) return true;
        const bool needFirmware = forceCleared;
        const bool ok = !needFirmware || restore();
        suspended = false;
        forceCleared = false;
        if (needFirmware && ok) ++resumes;
        return ok;
    }
};

struct RestoreReport {
    bool d0 = false, present = false, ready = false, iomExit = false;
    int8_t iomD3cold = -1;  // the IOM's D3cold request when the interval ended
    // VS_CAP_22 as the interval left it (the release wrote ForcePower clear and D3coldEnable set over the bits
    // read then; another value says the controller lost its state in between), VS_CAP_9 at the last poll, the LTR
    // written.
    uint32_t vsCap22 = 0, vsCap9 = 0, ltr = 0, readyMs = 0;
};

// The return from a release, under the command gate: the IOM's D3cold request withdrawn if set, the NHI to D0
// (enterD0), then icl_nhi_resume: ForcePower with the 0x22 DMA delay and D3coldEnable cleared, the firmware-ready
// wait, and the LTR (icl_nhi_set_ltr: the controller's largest value for snoop and no-snoop). An inaccessible
// PMCSR leaves D0 unconfirmed and the NHI takes no firmware writes: `present` stays false and the caller keeps the
// release as in force. Firmware that does not report ready leaves ForcePower set and the LTR unwritten, as
// icl_nhi_resume returns before the LTR on that error.
template <class Io, class EnterD0>
RestoreReport standbyRestore(Io &io, const PepdIomDpOff &dpOff, EnterD0 &&enterD0) {
    RestoreReport r;
    // A bridge wake or a peer unwind after a failed Intel LPS0 exit can arrive
    // before the DPOF clear. Leave the restore owed until the PEPD exit completes.
    if (dpOff.held) return r;
    r.iomD3cold = int8_t(io.iomD3cold());
    if (r.iomD3cold == 1) r.iomExit = io.exitIomD3cold();
    if (r.iomD3cold == 1 && !r.iomExit) return r;
    // Linux calls icl_nhi_resume after the PCI core powered up the function. IOPCIDevice can
    // fail the D0 restore with configuration space still readable in D3hot.
    r.d0 = enterD0();
    if (!r.d0) return r;
    // The PCI restore has already read PMCSR in D0, including after a TCON that returned from D3cold.
    r.present = true;
    r.vsCap22 = io.read(VsCap22);
    io.write(VsCap22, (r.vsCap22 & ~(DmaDelayMask | D3coldEnable)) | DmaDelay | ForcePower);
    r.ready = firmwareReady(io, r.vsCap9, r.readyMs);
    if (!r.ready) return r;
    const uint32_t largest = io.read(VsCap16) & 0xffff;
    r.ltr = largest << 16 | largest;
    io.write(VsCap15, r.ltr);
    return r;
}
}  // namespace bstb
