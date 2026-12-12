// Under the native CM gate, the display peer can release only an idle host
// router. Root standby settings survive a late PCI veto and are cleared over
// the restarted control channel before discovery resumes.
#pragma once
#include "ConnectTopology.hpp"
#include "NativeDiscovery.hpp"

namespace bstb { namespace native {

template<class Nhi> bool nativeStandbyBusy(const Nhi &n) {
    return n.scanning || n.scanPending || !n.ctl.txIdle() || n.ctl.result == Result::Waiting ||
           n.pciPublication[0].pending || n.pciPublication[1].pending;
}

template<class Nhi> Kept nativeStandbyHold(const Nhi &n) {
    if (nativeStandbyBusy(n)) return Kept::TopologyWork;
    if (!n.ctl.running || !n.rootConfirmed || !n.inventoryValid || n.inventoryEpoch != n.ctl.attachmentChanges)
        return Kept::PortsUnread;
    const auto &f = *n.fabric;
    if (f.tunnelCount) return Kept::Tunnel;
    if (f.routerCount > 1) return Kept::ThunderboltDevice;
    const auto &root = f.routers[0];
    if (f.routerCount != 1 || !root.usb4) return Kept::PortsUnread;
    for (unsigned p = 1; p <= root.maxPort; ++p) {
        const auto &a = root.ports[p];
        if ((a.type == TB_TYPE_DP_HDMI_IN || a.type == TB_TYPE_DP_HDMI_OUT) &&
            ((a.cs0 & (ADP_DP_CS_0_AE | ADP_DP_CS_0_VE)) ||
             (a.type == TB_TYPE_DP_HDMI_OUT && (a.cs2 & ADP_DP_CS_2_HPD)))) return Kept::Tunnel;
    }
    return Kept::None;
}

// The peer worker owns the channel from the first port sample to PCI
// entry. RX still completes and acknowledges events while arm() sleeps.
// A superseding edge, lost RX or a late attachment keeps ForcePower.
template<class Nhi, class Io, class ReadPorts, class Arm, class Current, class EnterPci>
ReleaseReport releaseNativeStandby(Nhi &n, Io &io, ReadPorts ports, Arm arm, Current current, EnterPci enterPci) {
    ReleaseReport report {};
    report.kept = nativeStandbyHold(n);
    if (report.kept != Kept::None) return report;
    Kept veto = Kept::None;
    const auto topology = [&] {
        for (unsigned i = 0; i < 2; ++i) {
            const auto status = io.linkStatus(i);
            if (status == 0xffff) return Kept::PortsUnread;
            if (linkUp(status)) return Kept::Tunnel;
        }
        const auto hold = routerPortHold(ports());
        // The peer can publish a new display edge while PCI save or the
        // last IOM sample is in progress. Check it before withdrawing power.
        return n.standbyConfig && !current() ? Kept::TopologyWork : hold;
    };
    report = standbyReleaseIfIdle(io, topology, [&](auto finalSample) {
        n.standbyConfig = true;
        const bool slept = arm();
        // An RX interrupt can be queued behind this worker even when the
        // router's final config reply and TX completion have reached it.
        n.ctl.interrupt(n, 3, true);
        if (!current() || n.inventoryEpoch != n.ctl.attachmentChanges || !n.ctl.txIdle())
            veto = Kept::TopologyWork;
        else if (!slept) veto = Kept::RouterSleep;
        n.rootConfirmed = n.inventoryValid = false;
        bool rxLost = false;
        const bool stopped = n.pause(rxLost);
        if (rxLost) veto = Kept::TopologyWork;
        bool entered = stopped && veto == Kept::None && enterPci(finalSample);
        n.standbyConfig = false;
        return entered;
    });
    if (veto != Kept::None) report.kept = veto;
    // Even after an unsuccessful stop the old pool belongs to the NHI.
    // Restart must fence both rings before reusing their descriptor bases.
    if (!n.rootConfirmed && !report.forceCleared) n.reconcile = true;
    return report;
}

// A stopped or retried RX0 loses physical observation, not the software
// journal. Keep the last consumed cursor so a root adapter edge recorded
// during arm or a previous recovery attempt still reaches the full walk.
template<class Nhi> void beginNativeRootInventory(Nhi &n) {
    n.rootConfirmed = n.scanPending = n.inventoryValid = false;
    if (n.reconcile) {
        n.rescanAfterStandby = true;
    } else {
        n.haveSnapshot = false;
        n.consumedEvent = n.ctl.plugs.count;
        n.committedEpoch = n.ctl.attachmentChanges;
        n.committedOverflow = n.ctl.overflow;
        n.committedBadCrc = n.ctl.badCrc;
    }
}

struct RootStandby {
    uint64_t ports {};
    // Both obligations are recorded before sending SLP. An ACK can be lost
    // after the root has entered sleep. The gate owns both across retries.
    bool sleep {}, configurationDue {};
    // tb_switch_configure uploads the cached header on resume. Retain the
    // host's working CM version and event delay across the power transition.
    tb_regs_switch_header savedHeader {};
    static constexpr uint32_t Wake = PORT_CS_19_WOC | PORT_CS_19_WOD | PORT_CS_19_WOU4;

    // usb4_switch_set_wake and usb4_switch_set_sleep. Track each write
    // before submission because the router can apply it and lose its reply.
    template<class Channel> bool enter(Channel &io, const BootFabric &f, const tb_regs_switch_header &header) {
        savedHeader = header;
        const auto &root = f.routers[0];
        for (unsigned p = 1; p <= root.maxPort; ++p) {
            const auto &a = root.ports[p];
            if (p == root.up || a.type != TB_TYPE_PORT || !a.usb4Cap) continue;
            unsigned reg = a.usb4Cap + PORT_CS_19;
            uint32_t word;
            if (io(0, p, TB_CFG_PORT, reg, 1, &word) != ConfigRead::Ok) return false;
            word = (word & ~Wake) | (word & PORT_CS_19_PC ? PORT_CS_19_WOD | PORT_CS_19_WOU4 : PORT_CS_19_WOC);
            ports |= uint64_t(1) << p;
            if (!io.write(0, p, TB_CFG_PORT, reg, word)) return false;
        }
        uint32_t word;
        if (io(0, 0, TB_CFG_SWITCH, ROUTER_CS_5, 1, &word) != ConfigRead::Ok) return false;
        sleep = configurationDue = true;
        if (!io.write(0, 0, TB_CFG_SWITCH, ROUTER_CS_5, word | ROUTER_CS_5_SLP)) return false;
        return f.poll(io, 500, [&](bool &ready) {
            if (io(0, 0, TB_CFG_SWITCH, ROUTER_CS_6, 1, &word) != ConfigRead::Ok) return false;
            ready = word & ROUTER_CS_6_SLPR;
            return true;
        });
    }

    // tb_switch_resume assumes the fixed root is present and uploads CS1–4
    // before config reads for wake cleanup. Reapply the working header even
    // when the router retained its old register values across a short D3.
    template<class Channel> bool configure(Channel &io) {
        if (!configurationDue) return true;
        uint32_t words[4];
        __builtin_memcpy(words, reinterpret_cast<const uint8_t *>(&savedHeader) + ROUTER_CS_1 * 4, sizeof(words));
        if (!io.program(0, 0, TB_CFG_SWITCH, ROUTER_CS_1, 4, words)) return false;
        configurationDue = false;
        return true;
    }

    // A D0 veto can leave SLP latched. Retire it and the port wakes over
    // the resumed channel before admitting topology work.
    template<class Channel> bool leave(Channel &io, const BootFabric &f) {
        auto clear = [&](unsigned p, tb_cfg_space space, unsigned offset, uint32_t bits) {
            uint32_t word;
            return io(0, p, space, offset, 1, &word) == ConfigRead::Ok &&
                   (!(word & bits) || io.write(0, p, space, offset, word & ~bits));
        };
        if (sleep && !clear(0, TB_CFG_SWITCH, ROUTER_CS_5, ROUTER_CS_5_SLP)) return false;
        sleep = false;
        for (unsigned p = 1; ports && p <= f.routers[0].maxPort; ++p) {
            uint64_t bit = uint64_t(1) << p;
            if (!(ports & bit)) continue;
            if (!clear(p, TB_CFG_PORT, f.routers[0].ports[p].usb4Cap + PORT_CS_19, Wake)) return false;
            ports &= ~bit;
        }
        return true;
    }
};

// The resume worker already owns live RX0/TX0 under the gate. Record the
// verified route reply before disarming wake can reuse the reply buffer.
template<class Nhi, class Channel, class Confirm>
bool resumeNativeRoot(Nhi &n, Channel &io, Confirm confirm) {
    if (!n.rootStandby.configure(io)) return false;
    if (!n.rootConfirmed) {
        uint32_t words[5];
        if (io(0, 0, TB_CFG_SWITCH, 0, 5, words) != ConfigRead::Ok) return false;
        confirm();
    }
    return n.rootStandby.leave(io, *n.fabric);
}

// A missing config reply with drained TX is a protocol timeout. Keep the
// same rings and resume phase. Rebuild only if the channel or TX is stalled.
inline bool canRetryNativeRoot(const Control &ctl) {
    return ctl.running && ctl.txIdle();
}
}} // namespace bstb::native
