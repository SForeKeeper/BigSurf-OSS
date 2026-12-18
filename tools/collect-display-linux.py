#!/usr/bin/env python3
"""Collect Linux display evidence for #42/#45/#46/#47 in one run; never changes modes or bindings.

Usage (as root, on the Surface under Linux, panel on, xe or i915 bound):
  sudo python3 -I tools/collect-display-linux.py local/display-60 --expect-refresh 60
  sudo python3 -I tools/collect-display-linux.py local/display-120 --expect-refresh 120

Every item is attempted. A missing source is recorded as "absent" with the path
or command tried; the run never stops early. The output directory receives
manifest.json (every entry, with sha256), SHA256SUMS and summary.txt (paste it
back). The end of the run lists REQUIRED items that are missing and what to do
while still in Linux. Exit 0: complete; 1: required evidence missing; 2: usage.

Read-only by design: sysfs/debugfs reads, DPCD reads through /dev/drm_dp_aux*
(AUX native reads), and `intel_reg read` of a fixed register list when
intel-gpu-tools is installed. Nothing is mounted, loaded, written or modeset.
Kernel reads may wake display power domains or use AUX. Raw output stays private.

--root redirects every path (sys/, proc/, dev/, lib/firmware) for host tests;
external commands are still found through PATH.
"""

import argparse
from datetime import datetime, timezone
import hashlib
import json
import os
from pathlib import Path
import platform
import re
import shutil
import subprocess
import sys


PCI = "0000:00:02.0"
EXPECTED_IDS = (b"0x8086", b"0x64a0")
DRIVERS = ("xe", "i915")

CORE, BOOT, OPT = "core", "boot", "optional"

# Names verified against the pinned Linux v7.3 display debugfs registration
# (intel_display_debugfs.c and the per-feature *_debugfs_add functions).
ROOT_FILES = (
    ("i915_display_info", CORE), ("i915_vbt", CORE),
    ("i915_dmc_info", BOOT), ("i915_cdclk_info", BOOT),
    ("i915_power_domain_info", BOOT), ("i915_edp_psr_status", BOOT),
    ("i915_opregion", BOOT), ("i915_ddb_info", BOOT), ("state", BOOT),
    ("name", OPT), ("info", OPT), ("intel_display_caps", OPT),
    ("i915_gem_framebuffer", OPT), ("i915_shared_dplls_info", OPT),
    ("i915_lpsp_status", OPT), ("i915_sr_status", OPT),
    ("i915_frontbuffer_tracking", OPT), ("i915_sagv_status", OPT),
    ("i915_ipc_status", OPT), ("i915_pri_wm_latency", OPT),
    ("i915_spr_wm_latency", OPT), ("i915_cur_wm_latency", OPT),
    ("framebuffer", OPT), ("intel_display_reset_count", OPT),
)
CONNECTOR_FILES = (
    ("i915_panel_timings", BOOT), ("i915_dsc_fec_support", BOOT),
    ("i915_psr_status", BOOT), ("i915_psr_sink_status", OPT),
    ("i915_dp_max_link_rate", OPT), ("i915_dp_max_lane_count", OPT),
    ("intel_dp_allowed_link_configs", OPT), ("i915_lpsp_capability", OPT),
    ("i915_dsc_bpc", OPT), ("i915_dsc_output_format", OPT),
    ("i915_dsc_fractional_bpp", OPT), ("i915_drrs_type", OPT),
    ("i915_edp_lobf_info", OPT), ("vrr_range", OPT), ("output_bpc", OPT),
)
CRTC_FILES = ("i915_current_bpc", "i915_pipe", "i915_update_info",
              "i915_fbc_status", "i915_drrs_status")
SYSFS_CONNECTOR = ("status", "enabled", "modes", "edid", "dpms", "connector_id")
BACKLIGHT_FILES = ("type", "brightness", "actual_brightness", "max_brightness",
                   "bl_power", "scale")

# (offset, length, name, tier). Reads only; the eDP backlight method (#45)
# needs 0x700 (VESA) and 0x340 (Intel HDR, visible after Linux's source-OUI write).
DPCD_RANGES = (
    (0x0000, 0x100, "receiver-caps", BOOT), (0x0100, 0x30, "link-config", BOOT),
    (0x0160, 0x10, "dsc-enable", OPT), (0x0200, 0x10, "sink-status", BOOT),
    (0x0300, 0x10, "source-oui", BOOT), (0x0340, 0x10, "intel-hdr-backlight", OPT),
    (0x0400, 0x10, "sink-oui", BOOT), (0x0500, 0x10, "branch-oui", OPT),
    (0x0600, 0x01, "set-power", OPT), (0x0700, 0x100, "edp", BOOT),
    (0x2200, 0x20, "extended-caps", OPT),
)


def _registers():
    """Fixed Xe2LPD read list; offsets from the pinned i915 display *_regs.h."""
    regs = []
    for t, base in (("A", 0x60000), ("B", 0x61000)):
        for name, off in (("TRANS_HTOTAL", 0x0), ("TRANS_HBLANK", 0x4),
                          ("TRANS_HSYNC", 0x8), ("TRANS_VTOTAL", 0xc),
                          ("TRANS_VBLANK", 0x10), ("TRANS_VSYNC", 0x14),
                          ("PIPESRC", 0x1c), ("DATA_M1", 0x30), ("DATA_N1", 0x34),
                          ("LINK_M1", 0x40), ("LINK_N1", 0x44),
                          ("TRANS_DDI_FUNC_CTL", 0x400), ("TRANS_DDI_FUNC_CTL2", 0x404),
                          ("DP_TP_CTL", 0x540), ("DP_TP_STATUS", 0x544),
                          ("PSR_CTL", 0x800), ("PSR_STATUS", 0x840),
                          ("PSR2_CTL", 0x900), ("PSR2_STATUS", 0x940)):
            regs.append((name + "_" + t, base + off))
    for p, base in (("A", 0x70000), ("B", 0x71000)):
        regs += [("TRANSCONF_" + p, base + 0x8), ("PIPE_MISC_" + p, base + 0x30)]
        for name, off in (("CTL", 0x180), ("STRIDE", 0x188), ("POS", 0x18c),
                          ("SIZE", 0x190), ("SURF", 0x19c), ("OFFSET", 0x1a4),
                          ("SURFLIVE", 0x1ac), ("COLOR_CTL", 0x1cc), ("BUF_CFG", 0x27c)):
            regs.append(("PLANE_%s_1_%s" % (name, p), base + off))
        regs += [("PLANE_WM_1_%s_%d" % (p, i), base + 0x240 + 4 * i) for i in range(8)]
    regs += [("TRANSCONF_C", 0x72008), ("TRANSCONF_D", 0x73008),
             ("TRANS_CLK_SEL_A", 0x46140), ("TRANS_CLK_SEL_B", 0x46144),
             ("DDI_BUF_CTL_A", 0x64000), ("DDI_BUF_CTL_B", 0x64100),
             ("XELPDP_PORT_BUF_CTL1_A", 0x16fa00), ("XELPDP_PORT_BUF_CTL1_B", 0x16fc00),
             ("XELPDP_PORT_CLOCK_CTL_A", 0x16fa60), ("XELPDP_PORT_CLOCK_CTL_B", 0x16fc60),
             ("XELPDP_DP_AUX_CH_CTL_A", 0x16fa10), ("XELPDP_DP_AUX_CH_CTL_B", 0x16fc10),
             ("XE2LPD_PICA_PW_CTL", 0x16fe04)]
    for i, base in ((0, 0xc7200), (1, 0xc7300)):
        regs += [("PP_STATUS_%d" % i, base), ("PP_CONTROL_%d" % i, base + 4),
                 ("PP_ON_DELAYS_%d" % i, base + 8), ("PP_OFF_DELAYS_%d" % i, base + 0xc),
                 ("PP_DIVISOR_%d" % i, base + 0x10)]
    for i, base in ((1, 0xc8250), (2, 0xc8350)):
        regs += [("BXT_BLC_PWM_CTL%d" % i, base), ("BXT_BLC_PWM_FREQ%d" % i, base + 4),
                 ("BXT_BLC_PWM_DUTY%d" % i, base + 8)]
    regs += [("UTIL_PIN_CTL", 0x48400), ("CDCLK_CTL", 0x46000),
             ("CDCLK_SQUASH_CTL", 0x46008), ("CDCLK_PLL_ENABLE", 0x46070),
             ("MBUS_CTL", 0x4438c), ("DBUF_CTL_S0", 0x45008), ("DBUF_CTL_S1", 0x44fe8),
             ("DBUF_CTL_S2", 0x44300), ("DBUF_CTL_S3", 0x44304),
             ("PWR_WELL_CTL_BIOS", 0x45400), ("PWR_WELL_CTL_DRIVER", 0x45404),
             ("PWR_WELL_CTL_KVMR", 0x45408), ("PWR_WELL_CTL_DEBUG", 0x4540c),
             ("DC_STATE_EN", 0x45504), ("MTL_PIPEDMC_CONTROL", 0x45250)]
    for dmc, base in (("MAIN", 0x8f034), ("PIPEA", 0x5f034), ("PIPEB", 0x5f434)):
        regs += [("DMC_EVT_CTL_%s_%d" % (dmc, i), base + 4 * i) for i in range(8)]
    return tuple(regs)


REGISTERS = _registers()
KEY_REGISTERS = ("TRANSCONF_A", "TRANSCONF_B", "TRANS_DDI_FUNC_CTL_A",
                 "TRANS_DDI_FUNC_CTL_B", "PIPESRC_A", "PLANE_CTL_1_A",
                 "PLANE_STRIDE_1_A", "PLANE_SURF_1_A", "PLANE_CTL_1_B",
                 "DDI_BUF_CTL_A", "DDI_BUF_CTL_B", "XELPDP_PORT_CLOCK_CTL_A",
                 "PP_CONTROL_0", "PP_CONTROL_1", "PP_ON_DELAYS_0", "PP_OFF_DELAYS_0",
                 "BXT_BLC_PWM_CTL1", "BXT_BLC_PWM_CTL2", "CDCLK_CTL",
                 "PSR_CTL_A", "PSR2_CTL_A", "DC_STATE_EN", "MTL_PIPEDMC_CONTROL")

REMEDY = {
    "debugfs": "debugfs has no xe/i915 directory for %s: run `mount -t debugfs none "
               "/sys/kernel/debug` (note that you did) and rerun this step" % PCI,
    "drm-debug": "reboot Linux with `drm.debug=0x1e log_buf_len=16M` appended to the "
                 "kernel command line (GRUB: press e), then redo every step",
    "dmesg": "probe-time display messages are missing from dmesg and the journal: reboot "
             "with `drm.debug=0x1e log_buf_len=16M`, then redo every step",
    "intel_reg": "install intel-gpu-tools (Debian/Ubuntu: apt install intel-gpu-tools; "
                 "Fedora/Arch: igt-gpu-tools) and rerun this step",
    "lockdown": "kernel lockdown blocks intel_reg and writable-mode debugfs files: "
                "disable Secure Boot in the Surface UEFI and boot Linux again",
    "dpcd": "no readable /dev/drm_dp_aux* for the eDP connector: the kernel lacks "
            "CONFIG_DRM_DISPLAY_DP_AUX_CHARDEV; use an Ubuntu or Fedora live image",
    "backlight": "no /sys/class/backlight entry: do not add acpi_backlight= options; "
                 "keep the capture (dmesg shows why) and report it",
    "refresh": "the active mode does not match --expect-refresh: switch the refresh "
               "rate (see linux-capture-checklist.md) and rerun into a new directory",
    "cmdline": "cannot read /proc/cmdline or the kernel release; rerun as root",
    "driver": "xe (or i915) must be bound to %s with the panel on" % PCI,
    "firmware-phase": "the firmware phase must run before xe/i915 is loaded "
                      "(boot with modprobe.blacklist=xe,i915)",
}


def read_file(path):
    # Use a subprocess so a stuck debugfs read has a userspace timeout.
    # A kernel task in uninterruptible sleep can still require a reboot.
    return subprocess.run(
        ["cat", "--", str(path)], check=True, capture_output=True, timeout=10
    ).stdout


_PREAD = ("import os,sys\nfd=os.open(sys.argv[1],os.O_RDONLY)\n"
          "sys.stdout.buffer.write(os.pread(fd,int(sys.argv[3]),int(sys.argv[2])))")


def read_dpcd(path, offset, length):
    """One positioned read of the AUX character device (drm_dp_dpcd_read)."""
    return subprocess.run(
        [sys.executable, "-I", "-c", _PREAD, str(path), str(offset), str(length)],
        check=True, capture_output=True, timeout=10, stdin=subprocess.DEVNULL,
    ).stdout


def run_command(argv, timeout=30):
    exe = shutil.which(argv[0])
    if exe is None:
        raise FileNotFoundError("command not installed: " + argv[0])
    return subprocess.run([exe] + list(argv[1:]), capture_output=True,
                          timeout=timeout, stdin=subprocess.DEVNULL)


def matching_debugfs(root, pci, reader=read_file):
    matches = []
    for node in sorted(root.glob("*")):
        if not node.is_dir():
            continue
        try:
            name = reader(node / "name").decode("ascii", errors="replace")
        except (OSError, subprocess.SubprocessError):
            continue
        # DRM minor numbers need not equal card numbers. Match the PCI identity.
        if re.search(r"^\s*(xe|i915)\b", name) and re.search(
            r"(?<![0-9a-fA-F:.])" + re.escape(pci) + r"(?![0-9a-fA-F:.])", name
        ):
            matches.append(node)
    # Some kernels expose a by-device symlink to the same directory.
    return list({node.resolve(): node for node in matches}.values())


def text(data):
    return data.decode("utf-8", errors="replace") if data else ""


class Capture:
    def __init__(self, output, root, reader, runner, dpcd_reader, pci=PCI):
        self.output, self.root, self.reader = output, root, reader
        self.runner, self.dpcd_reader, self.pci = runner, dpcd_reader, pci
        self.entries, self.data, self.facts = [], {}, {}

    def path(self, *parts):
        return self.root.joinpath(*parts)

    def add(self, item, tier, status, source, **extra):
        entry = {"item": item, "tier": tier, "required": tier != OPT,
                 "status": status, "source": str(source)}
        entry.update(extra)
        self.entries.append(entry)
        return entry

    def write(self, relative, data):
        dest = self.output / relative
        dest.parent.mkdir(parents=True, exist_ok=True)
        dest.write_bytes(data)

    def file(self, source, relative, tier=OPT, nonempty=False, item=None, remedy=None):
        item = item or relative
        if not source.exists() and not source.is_symlink():
            self.add(item, tier, "absent", source, file=relative,
                     error="path not present", remedy=remedy)
            return None
        try:
            data = self.reader(source)
        except (OSError, ValueError, subprocess.SubprocessError) as error:
            self.add(item, tier, "failed", source, file=relative, error=str(error),
                     remedy=remedy)
            return None
        self.write(relative, data)
        if nonempty and not data:
            self.add(item, tier, "empty", source, file=relative, bytes=0,
                     error="empty evidence", remedy=remedy)
            return None
        self.add(item, tier, "ok", source, file=relative, bytes=len(data))
        self.data[relative] = data
        return data

    def command(self, argv, relative, tier=OPT, item=None, remedy=None, timeout=30):
        item = item or relative
        source = " ".join(argv)
        if self.runner is None:
            self.add(item, tier, "absent", source, file=relative,
                     error="commands not run by this caller", remedy=remedy)
            return None
        try:
            result = self.runner(argv, timeout)
        except FileNotFoundError as error:
            self.add(item, tier, "absent", source, file=relative, error=str(error),
                     remedy=remedy)
            return None
        except (OSError, subprocess.SubprocessError) as error:
            self.add(item, tier, "failed", source, file=relative, error=str(error),
                     remedy=remedy)
            return None
        data = result.stdout
        if result.stderr:
            data += b"\n--- stderr ---\n" + result.stderr
        self.write(relative, data)
        if result.returncode != 0:
            self.add(item, tier, "failed", source, file=relative, bytes=len(data),
                     error="exit status %d" % result.returncode, remedy=remedy)
            return None
        self.add(item, tier, "ok", source, file=relative, bytes=len(data))
        self.data[relative] = result.stdout
        return result.stdout

    def check(self, item, tier, ok, source, error=None, remedy=None, **extra):
        if ok:
            return self.add(item, tier, "ok", source, **extra)
        return self.add(item, tier, "missing", source, error=error, remedy=remedy, **extra)


def collect_kernel(c):
    cmdline = c.file(c.path("proc/cmdline"), "kernel/cmdline", BOOT,
                     nonempty=True, remedy=REMEDY["cmdline"])
    c.file(c.path("proc/sys/kernel/osrelease"), "kernel/osrelease", BOOT,
           nonempty=True, remedy=REMEDY["cmdline"])
    c.file(c.path("proc/version"), "kernel/version")
    drm_param = c.file(c.path("sys/module/drm/parameters/debug"), "kernel/drm.debug")
    lockdown = c.file(c.path("sys/kernel/security/lockdown"), "kernel/lockdown")
    match = re.search(r"(?:^|\s)drm\.debug=(\S+)", text(cmdline))
    value = None
    if match:
        try:
            value = int(match.group(1), 0)
        except ValueError:
            value = None
    c.facts["drm_debug_cmdline"] = match.group(1) if match else None
    c.facts["drm_debug_now"] = text(drm_param).strip() or None
    c.facts["log_buf_len"] = (re.search(r"(?:^|\s)log_buf_len=(\S+)", text(cmdline)) or
                              [None, None])[1]
    c.check("drm.debug at boot", BOOT, value is not None and value & 0x06 == 0x06,
            "proc/cmdline", error="drm.debug with DRIVER|KMS (0x06) bits not on the "
            "boot command line (found %r)" % c.facts["drm_debug_cmdline"],
            remedy=REMEDY["drm-debug"])
    active = re.search(r"\[(\w+)\]", text(lockdown))
    mode = active.group(1) if active else ("absent" if lockdown is None else "unknown")
    c.facts["lockdown"] = mode
    c.check("kernel lockdown off", BOOT, mode in ("none", "absent"),
            "sys/kernel/security/lockdown", error="lockdown is " + mode,
            remedy=REMEDY["lockdown"])
    for module in ("xe", "i915"):
        params = c.path("sys/module", module, "parameters")
        if params.is_dir():
            for param in sorted(params.iterdir()):
                c.file(param, "kernel/%s.parameters/%s" % (module, param.name))
    names = []
    for sub in ("i915", "xe"):
        folder = c.path("lib/firmware", sub)
        if folder.is_dir():
            for fw in sorted(folder.iterdir()):
                if re.search(r"lnl|xe2lpd|xe2", fw.name) and fw.is_file():
                    try:
                        blob = fw.read_bytes()
                    except OSError as error:
                        names.append("unreadable  %s/%s  %s" % (sub, fw.name, error))
                        continue
                    names.append("%s  %8d  %s/%s" % (
                        hashlib.sha256(blob).hexdigest(), len(blob), sub, fw.name))
    if names:
        c.write("firmware/lib-firmware.txt", ("\n".join(names) + "\n").encode())
        c.add("firmware files", OPT, "ok", c.path("lib/firmware"),
              file="firmware/lib-firmware.txt")
    else:
        c.add("firmware files", OPT, "absent", c.path("lib/firmware/{i915,xe}"),
              error="no lnl/xe2lpd firmware files found")
    for field in ("bios_version", "bios_date", "product_name", "product_version"):
        c.file(c.path("sys/class/dmi/id", field), "firmware/" + field)


def collect_gpu(c, phase):
    device = c.path("sys/bus/pci/devices", c.pci)
    for field in ("vendor", "device", "subsystem_vendor", "subsystem_device",
                  "revision", "resource", "boot_vga"):
        c.file(device / field, "pci/" + field,
               CORE if field in ("vendor", "device") else OPT)
    config = c.file(device / "config", "pci/config.bin")
    if config and len(config) >= 0x100:
        c.facts["asls"] = "0x%08x" % int.from_bytes(config[0xfc:0x100], "little")
    ids = (c.data.get("pci/vendor", b"").strip().lower(),
           c.data.get("pci/device", b"").strip().lower())
    c.check("expected GPU 8086:64a0", CORE, ids == EXPECTED_IDS, device,
            error="found %s:%s; this capture is not qualified" % (
                ids[0].decode(errors="replace"), ids[1].decode(errors="replace")))
    driver = (device / "driver").resolve().name if (device / "driver").is_symlink() else None
    c.facts["driver"] = driver
    c.add("driver binding", OPT, "ok" if driver else "absent", device / "driver",
          driver=driver)
    if phase == "firmware":
        c.check("no display driver loaded (firmware phase)", CORE, driver not in DRIVERS,
                device / "driver", error="%s is already bound" % driver,
                remedy=REMEDY["firmware-phase"])
    else:
        c.check("xe or i915 bound", CORE, driver in DRIVERS, device / "driver",
                error="bound driver is %r" % driver, remedy=REMEDY["driver"])
    return device


def collect_drm(c, device):
    panels = []
    for card in sorted(c.path("sys/class/drm").glob("card*")):
        if not re.fullmatch(r"card\d+", card.name):
            continue
        if (card / "device").resolve() != device.resolve():
            continue
        for connector in sorted(card.parent.glob(card.name + "-*")):
            internal = "-eDP-" in connector.name
            if internal:
                panels.append(connector)
            for field in SYSFS_CONNECTOR:
                core = internal and field in ("status", "enabled", "modes", "edid")
                c.file(connector / field, "drm/" + connector.name + "/" + field,
                       CORE if core else OPT, nonempty=core)
    c.check("eDP connector on target GPU", CORE, bool(panels), c.path("sys/class/drm"),
            error="no eDP connector associated with " + c.pci, remedy=REMEDY["driver"])
    return panels


def collect_debugfs(c, panels):
    roots = matching_debugfs(c.path("sys/kernel/debug/dri"), c.pci, c.reader)
    c.check("one xe/i915 debugfs directory", CORE, len(roots) == 1,
            c.path("sys/kernel/debug/dri"),
            error="expected one xe/i915 debugfs directory matching %s; found %d" % (
                c.pci, len(roots)), remedy=REMEDY["debugfs"])
    if len(roots) != 1:
        return
    debug = roots[0]
    for field, tier in ROOT_FILES:
        c.file(debug / field, "debugfs/" + field, tier, nonempty=tier == CORE)
    for params in sorted(debug.glob("*_params")):
        for param in sorted(p for p in params.iterdir() if p.is_file()):
            c.file(param, "debugfs/%s/%s" % (params.name, param.name))
    for panel in panels:
        name = panel.name.split("-", 1)[1]
        for field, tier in CONNECTOR_FILES:
            c.file(debug / name / field, "debugfs/%s/%s" % (name, field), tier)
    for crtc in sorted(debug.glob("crtc-*")):
        for field in CRTC_FILES:
            if (crtc / field).exists():
                c.file(crtc / field, "debugfs/%s/%s" % (crtc.name, field))


def collect_backlight(c):
    found = sorted(c.path("sys/class/backlight").glob("*"))
    for backlight in found:
        for field in BACKLIGHT_FILES:
            c.file(backlight / field, "backlight/%s/%s" % (backlight.name, field))
    c.check("backlight sysfs device", BOOT, bool(found), c.path("sys/class/backlight"),
            error="no backlight device", remedy=REMEDY["backlight"],
            devices=[b.name for b in found])


def collect_dpcd(c, panels):
    candidates = []
    for panel in panels:
        candidates += sorted(panel.glob("drm_dp_aux*"))
    if not candidates:
        named = []
        for aux in sorted(c.path("sys/class/drm_dp_aux_dev").glob("drm_dp_aux*")):
            name = text(c.file(aux / "name", "dpcd/%s.name" % aux.name))
            if re.match(r"AUX [AB]\b", name):
                named.append(aux)
        candidates = named if len(named) == 1 else []
    else:
        for aux in candidates:
            c.file(aux / "name", "dpcd/%s.name" % aux.name)
    if len(candidates) != 1:
        c.check("eDP DPCD", BOOT, False, c.path("dev/drm_dp_aux*"),
                error="found %d eDP AUX character devices" % len(candidates),
                remedy=REMEDY["dpcd"])
        return
    node = c.path("dev", candidates[0].name)
    c.facts["aux_device"] = str(node)
    for offset, length, name, tier in DPCD_RANGES:
        relative = "dpcd/%05x-%s.bin" % (offset, name)
        item = "DPCD 0x%05x %s" % (offset, name)
        if not node.exists():
            c.add(item, tier, "absent", node, file=relative, error="path not present",
                  remedy=REMEDY["dpcd"])
            continue
        try:
            data = c.dpcd_reader(node, offset, length)
        except (OSError, subprocess.SubprocessError) as error:
            c.add(item, tier, "failed", node, file=relative, error=str(error),
                  remedy=REMEDY["dpcd"])
            continue
        c.write(relative, data)
        c.data[relative] = data
        status = "ok" if len(data) == length else "short"
        c.add(item, tier, status, node, file=relative,
              offset=offset, bytes=len(data), remedy=None if status == "ok" else REMEDY["dpcd"])


def collect_registers(c, tier):
    lines, raw, failures = [], [], []
    absent = None
    for name, offset in REGISTERS:
        if c.runner is None:
            absent = "commands not run by this caller"
            break
        argv = ["intel_reg", "read", "0x%x" % offset]
        try:
            result = c.runner(argv, 10)
        except FileNotFoundError as error:
            absent = str(error)
            break
        except (OSError, subprocess.SubprocessError) as error:
            failures.append(name)
            lines.append("%-28s 0x%06x ERROR %s" % (name, offset, error))
            continue
        out = text(result.stdout)
        raw.append("$ %s\n%s%s" % (" ".join(argv), out, text(result.stderr)))
        values = re.findall(r"0x[0-9a-fA-F]+", out.strip().splitlines()[-1]) if out.strip() else []
        if result.returncode != 0 or not values:
            failures.append(name)
            lines.append("%-28s 0x%06x ERROR exit %d" % (name, offset, result.returncode))
            continue
        value = int(values[-1], 16)
        c.facts.setdefault("registers", {})[name] = value
        lines.append("%-28s 0x%06x 0x%08x" % (name, offset, value))
    source = "intel_reg read <offset> (%d registers)" % len(REGISTERS)
    if absent:
        c.add("intel_reg registers", tier, "absent", source, file="regs/intel_reg.txt",
              error=absent, remedy=REMEDY["intel_reg"])
        return
    c.write("regs/intel_reg.txt", ("\n".join(lines) + "\n").encode())
    c.write("regs/intel_reg.raw.txt", "\n".join(raw).encode())
    remedy = REMEDY["lockdown"] if c.facts.get("lockdown") not in (None, "none", "absent") \
        else REMEDY["intel_reg"]
    c.add("intel_reg registers", tier, "failed" if failures else "ok", source,
          file="regs/intel_reg.txt", failed=failures,
          error=("%d of %d reads failed" % (len(failures), len(REGISTERS))) if failures else None,
          remedy=remedy if failures else None)


def collect_logs(c, phase):
    """First, before anything else: drm.debug output can wrap the ring buffer."""
    c.command(["dmesg"], "cmd/dmesg.txt", BOOT if phase == "driver" else OPT,
              remedy=REMEDY["dmesg"])
    c.command(["journalctl", "-k", "-b", "0", "--no-pager", "-o", "short-monotonic"],
              "cmd/journal-kernel.txt")
    if phase == "driver":
        log = text(c.data.get("cmd/dmesg.txt")) + text(c.data.get("cmd/journal-kernel.txt"))
        c.check("probe-time display state in kernel log", BOOT,
                "setup_hw_state" in log, "cmd/dmesg.txt, cmd/journal-kernel.txt",
                error="no 'setup_hw_state' dump (drm.debug unset or ring buffer wrapped)",
                remedy=REMEDY["dmesg"])


def collect_commands(c, phase):
    driver = c.facts.get("driver") if c.facts.get("driver") in DRIVERS else "xe"
    c.command(["uname", "-a"], "cmd/uname.txt")
    c.command(["lspci", "-vvnn", "-xxx", "-s", c.pci.split(":", 1)[1]], "cmd/lspci-gpu.txt")
    if phase == "driver":
        c.command(["modetest", "-M", driver, "-c"], "cmd/modetest-c.txt")
        c.command(["modetest", "-M", driver, "-p"], "cmd/modetest-p.txt")
        c.command(["drm_info"], "cmd/drm_info.txt")
        if (c.output / "debugfs/i915_vbt").exists():
            c.command(["intel_vbt_decode", "--file", str(c.output / "debugfs/i915_vbt")],
                      "cmd/intel_vbt_decode.txt")
        for edid in sorted(c.output.glob("drm/*-eDP-*/edid")):
            c.command(["edid-decode", str(edid)],
                      "cmd/edid-decode-%s.txt" % edid.parent.name)


MODE_RE = re.compile(r'"([^"]*)": (\d+) (\d+) ((?:\d+ ){7}\d+) (0x[0-9a-f]+) (0x[0-9a-f]+)')


def parse_display_info(data):
    """Active CRTCs and the eDP connector's offered modes from i915_display_info."""
    crtcs, modes, current, in_modes = [], [], None, None
    for line in text(data).splitlines():
        header = re.match(r"\[CRTC:(\d+):([^\]]+)\]:", line)
        if header:
            current = {"id": int(header.group(1)), "name": header.group(2)}
            crtcs.append(current)
            in_modes = False
            continue
        if line.startswith("[") and not line.startswith("\t"):
            current, in_modes = None, None
        stripped = line.strip()
        if stripped in ("modes:", "fixed modes:"):
            in_modes = stripped[:-1]
            continue
        mode = MODE_RE.search(line)
        if in_modes and mode and line.startswith("\t\t"):
            modes.append((in_modes, mode.group(1), int(mode.group(2)), int(mode.group(3)),
                          mode.group(4)))
            continue
        if not line.startswith("\t\t"):
            in_modes = None
        if current is None:
            continue
        uapi = re.search(r"uapi: enable=(\w+), active=(\w+), mode=", line)
        if uapi and mode:
            current.update(active=uapi.group(2) == "yes", mode=mode.group(1),
                           refresh=int(mode.group(2)), clock=int(mode.group(3)),
                           timings=mode.group(4))
        link = re.search(r"port_clock=(\d+), lane_count=(\d+)", line)
        if link:
            current.update(port_clock=int(link.group(1)), lane_count=int(link.group(2)))
        bpp = re.search(r"bpp=(\d+)", line)
        if bpp and "pipe src" in line:
            current["pipe_bpp"] = int(bpp.group(1))
    return [x for x in crtcs if x.get("active")], modes


def check_refresh(c, expect):
    active, modes = parse_display_info(c.data.get("debugfs/i915_display_info"))
    c.facts["active_crtcs"], c.facts["offered_modes"] = active, modes
    if expect is None:
        return
    rates = [crtc.get("refresh") for crtc in active]
    c.check("active refresh %d Hz" % expect, BOOT, expect in rates,
            "debugfs/i915_display_info", error="active refresh is %s" % (rates or "unknown"),
            remedy=REMEDY["refresh"])


def hexbytes(data):
    return " ".join("%02x" % b for b in data)


def dpcd_summary(c):
    out = []
    caps = c.data.get("dpcd/00000-receiver-caps.bin", b"")
    if len(caps) >= 0x100:
        rates = [int.from_bytes(caps[i:i + 2], "little") for i in range(0x10, 0x20, 2)]
        out.append("DPCD rev 0x%02x max_link_rate 0x%02x max_lanes %d enhanced=%d tps3=%d "
                   "downspread=%d" % (caps[0], caps[1], caps[2] & 0x1f, caps[2] >> 7,
                                      (caps[2] >> 6) & 1, caps[3] & 1))
        out.append("eDP rate table (x200 kHz): %s" % [r for r in rates if r])
        out.append("PSR caps 0x070: %s  DSC 0x060: %s  FEC 0x090: %02x  ext-caps(0x00e bit7)=%d"
                   % (hexbytes(caps[0x70:0x72]), hexbytes(caps[0x60:0x70]), caps[0x90],
                      caps[0x0e] >> 7))
    link = c.data.get("dpcd/00100-link-config.bin", b"")
    if len(link) >= 0x30:
        out.append("link set: bw 0x%02x lanes 0x%02x downspread_ctrl 0x%02x link_rate_set "
                   "0x%02x fec_cfg 0x%02x" % (link[0], link[1], link[7], link[0x15], link[0x20]))
    status = c.data.get("dpcd/00200-sink-status.bin", b"")
    if status:
        out.append("sink status 0x200: " + hexbytes(status))
    for name, label in (("00300-source-oui", "source OUI"), ("00400-sink-oui", "sink OUI"),
                        ("00340-intel-hdr-backlight", "Intel HDR 0x340"),
                        ("00500-branch-oui", "branch OUI")):
        data = c.data.get("dpcd/%s.bin" % name, b"")
        if data:
            extra = ""
            if name.endswith("sink-oui") and len(data) >= 9:
                extra = " id=%r" % data[3:9].decode("ascii", errors="replace")
            out.append("%s: %s%s" % (label, hexbytes(data), extra))
    edp = c.data.get("dpcd/00700-edp.bin", b"")
    if len(edp) >= 0x33:
        out.append("eDP rev 0x%02x gen_cap1 0x%02x bl_adj_cap 0x%02x gen_cap2 0x%02x "
                   "gen_cap3 0x%02x" % (edp[0], edp[1], edp[2], edp[3], edp[4]))
        out.append("eDP backlight 0x720-0x732: " + hexbytes(edp[0x20:0x33]))
    return out


def summary_lines(c, report, label, phase):
    f = c.facts
    lines = ["BigSurf #42 display capture summary (schema %d)" % report["schema_version"],
             "label=%s phase=%s utc=%s" % (label, phase, report["timestamp_utc"]),
             "kernel=%s driver=%s pci=%s" % (
                 text(c.data.get("kernel/osrelease")).strip() or "?", f.get("driver"), c.pci),
             "drm.debug cmdline=%s now=%s log_buf_len=%s lockdown=%s" % (
                 f.get("drm_debug_cmdline"), f.get("drm_debug_now"), f.get("log_buf_len"),
                 f.get("lockdown")),
             "OpRegion ASLS=%s" % f.get("asls", "?"), ""]
    for crtc in f.get("active_crtcs", []):
        lines.append("active %s: mode %s @%sHz clock %s kHz timings %s port_clock=%s "
                     "lanes=%s pipe_bpp=%s" % (
                         crtc["name"], crtc.get("mode"), crtc.get("refresh"),
                         crtc.get("clock"), crtc.get("timings"), crtc.get("port_clock"),
                         crtc.get("lane_count"), crtc.get("pipe_bpp")))
    for mode in sorted(set(f.get("offered_modes", []))):
        lines.append("%s %s @%dHz clock %d timings %s" % mode)
    wanted = (("/i915_dsc_fec_support", 8), ("/i915_panel_timings", 6),
              ("debugfs/i915_edp_psr_status", 4), ("/i915_psr_status", 4),
              ("debugfs/i915_cdclk_info", 4), ("debugfs/i915_dmc_info", 8))
    for suffix, keep in wanted:
        for rel in sorted(r for r in c.data if r.startswith("debugfs/") and r.endswith(suffix)):
            body = text(c.data.get(rel)).strip().splitlines()[:keep]
            if body:
                lines.append("[%s]" % rel)
                lines += ["  " + x for x in body]
    for entry in c.entries:
        if entry.get("file", "").startswith("backlight/") and entry["status"] == "ok":
            lines.append("%s = %s" % (entry["file"], text(c.data.get(entry["file"])).strip()))
    lines += dpcd_summary(c)
    regs = f.get("registers", {})
    if regs:
        lines.append("registers: " + " ".join(
            "%s=0x%08x" % (n, regs[n]) for n in KEY_REGISTERS if n in regs))
        flags = []
        for port in "AB":
            v = regs.get("XELPDP_DP_AUX_CH_CTL_" + port)
            if v is not None:
                flags.append("AUX_%s.POWER_REQUEST=%d" % (port, v >> 19 & 1))
        for i in (0, 1):
            v = regs.get("PP_CONTROL_%d" % i)
            if v is not None:
                flags.append("PPS%d.FORCE_VDD=%d PPS%d.POWER_ON=%d" % (i, v >> 3 & 1, i, v & 1))
        for i in (1, 2):
            v = regs.get("BXT_BLC_PWM_CTL%d" % i)
            if v is not None:
                flags.append("PWM%d.ENABLE=%d" % (i, v >> 31))
        enabled = [n for n, v in regs.items() if n.startswith("DMC_EVT_CTL") and v >> 31]
        flags.append("DMC handlers enabled: %s" % (", ".join(enabled) or "none"))
        lines.append("decoded: " + " ".join(flags))
    log = text(c.data.get("cmd/dmesg.txt")) or text(c.data.get("cmd/journal-kernel.txt"))
    high = re.compile(r"VBT|backlight|with fb: size=|setup_hw_state|Panel type|PPS|"
                      r"panel power|DMC|initial plane|phys_base", re.I)
    low = re.compile(r"DPCD|link train|port clock|port_clock|lane count|cdclk|PSR|DSC", re.I)
    first = [x for x in log.splitlines() if high.search(x)]
    second = [x for x in log.splitlines() if low.search(x) and not high.search(x)]
    if first or second:
        lines.append("kernel log (%d+%d display lines; first 60 + 20 shown):" % (
            len(first), len(second)))
        lines += ["  " + x[:200] for x in first[:60] + second[:20]]
    lines.append("")
    missing = report["missing_required"]
    if missing:
        lines.append("REQUIRED items missing (%d):" % len(missing))
        lines += ["  - %s: %s%s" % (m["item"], m["error"],
                                     (" -> " + m["remedy"]) if m.get("remedy") else "")
                  for m in missing]
    else:
        lines.append("All required items captured.")
    return lines


def sha256(path):
    return hashlib.sha256(path.read_bytes()).hexdigest()


def collect(output, sys_root=Path("/sys"), reader=read_file, runner=None,
            dpcd_reader=read_dpcd, label=None, expect_refresh=None, phase="driver",
            root=None, pci=PCI):
    """Capture into a new directory. `root` defaults to the parent of `sys_root`."""
    output.mkdir(mode=0o700)  # Refuse existing directories and symlinks.
    root = Path(root) if root is not None else Path(sys_root).parent
    c = Capture(output, root, reader, runner, dpcd_reader, pci)
    collect_logs(c, phase)
    collect_kernel(c)
    device = collect_gpu(c, phase)
    if phase == "driver":
        panels = collect_drm(c, device)
        collect_debugfs(c, panels)
        collect_backlight(c)
        collect_dpcd(c, panels)
    collect_registers(c, BOOT)
    collect_commands(c, phase)
    check_refresh(c, expect_refresh)

    def failed(entry):
        return entry["status"] != "ok"

    missing = [e for e in c.entries if e["required"] and failed(e)]
    report = {"schema_version": 2, "pci": pci, "label": label or output.name,
              "phase": phase, "expect_refresh": expect_refresh,
              "timestamp_utc": datetime.now(timezone.utc).isoformat(),
              "kernel_release": text(c.data.get("kernel/osrelease")).strip()
              or platform.release(),
              "incomplete": any(e["tier"] == CORE for e in missing),
              "missing_required": [{"item": e["item"], "tier": e["tier"],
                                    "source": e["source"], "error": e.get("error") or e["status"],
                                    "remedy": e.get("remedy")} for e in missing],
              "facts": {k: v for k, v in c.facts.items() if k != "registers"},
              "limitations": [
                  "Snapshot is not atomic; keep the panel on and avoid mode changes during capture.",
                  "No register, AUX or PCI writes; DPCD reads are AUX native reads.",
                  "Plane/pipe registers show Linux's scanout; the firmware scanout is the "
                  "setup_hw_state/initial-plane readout in the kernel log (or --phase firmware).",
                  "EDID is not a dump of negotiated DPCD/link/backlight state.",
              ], "entries": c.entries}
    report["complete"] = not missing
    (output / "summary.txt").write_text("\n".join(summary_lines(c, report, report["label"],
                                                                phase)) + "\n")
    files = sorted(p for p in output.rglob("*") if p.is_file())
    report["files"] = {str(p.relative_to(output)): sha256(p) for p in files}
    for entry in c.entries:
        if entry.get("file") in report["files"]:
            entry["sha256"] = report["files"][entry["file"]]
    (output / "manifest.json").write_text(json.dumps(report, indent=2) + "\n")
    sums = sorted(p for p in output.rglob("*") if p.is_file())
    (output / "SHA256SUMS").write_text("".join(
        "%s  %s\n" % (sha256(p), p.relative_to(output)) for p in sums))
    return report


def main(argv=None):
    parser = argparse.ArgumentParser(description=__doc__,
                                     formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument("output", type=Path)
    parser.add_argument("--root", type=Path, default=Path("/"),
                        help="filesystem root to read (host tests); default /")
    parser.add_argument("--label", help="free-form label stored in the manifest")
    parser.add_argument("--expect-refresh", type=int, metavar="HZ",
                        help="require the active eDP mode to run at this refresh rate")
    parser.add_argument("--phase", choices=("driver", "firmware"), default="driver",
                        help="firmware: before xe/i915 loads (registers only)")
    args = parser.parse_args(argv)
    if args.root == Path("/") and (platform.system() != "Linux" or os.geteuid() != 0):
        parser.error("run as root on Linux (or pass --root for a synthetic tree)")
    os.umask(0o077)
    try:
        report = collect(args.output, args.root / "sys", runner=run_command,
                         label=args.label, expect_refresh=args.expect_refresh,
                         phase=args.phase, root=args.root)
    except OSError as error:
        parser.exit(2, str(error) + "\n")
    print("manifest: %s (sha256 %s)" % (args.output / "manifest.json",
                                        sha256(args.output / "manifest.json")))
    print("summary:  %s" % (args.output / "summary.txt"))
    if report["missing_required"]:
        print("\nREQUIRED items missing - fix before leaving Linux:")
        for m in report["missing_required"]:
            print("  - %s: %s" % (m["item"], m["error"]))
            if m.get("remedy"):
                print("      do: " + m["remedy"])
        return 1
    print("All required items captured.")
    return 0


if __name__ == "__main__":
    sys.exit(main())
