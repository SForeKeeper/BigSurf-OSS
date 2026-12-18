#!/usr/bin/env python3
"""Vendor the BigSurfXe upstream sources from refs/ into kexts/BigSurfXe.

populate: copy the Linux 6.14 xe file set, the drm-kmod DRM core, scheduler,
TTM and dma-buf subset, the FreeBSD LinuxKPI subset and the NullMoth xkpi shim
(d96eaca with NullMoth-Xe xkpi patches 0001-0050 applied to a temporary copy)
and the xe display set of build profile disp (select_display, #107) into kexts/BigSurfXe/{vendor,shim}/ unmodified, and write provenance.tsv,
NOTICE and LICENSES/.  Re-running it on the same pins changes nothing.

verify: T-PROV.  Every file under vendor/ and shim/ has exactly one
provenance row and vice versa; ref and commit match refs.lock; when refs/<ref>
is present its HEAD equals the commit and the upstream hash matches; pristine
rows are byte-identical; patched rows are reproduced by applying the patches
again in a temporary directory; the SPDX and license columns re-parse to the
recorded values; group counts match the plan.

refs/ is untrusted data.  Nothing in it is executed or imported: files are
read and copied, HEAD is read from the .git files, and patch files are fed to
the system `git apply` in a temporary directory outside every repository.
Run with `python3 -I`.  Each command prints a JSON list of
{"check", "pass", "details"} records; the exit status is 1 if any check fails.
"""
import argparse
import hashlib
import json
import os
import pathlib
import re
import shutil
import subprocess
import sys
import tempfile

ROOT = pathlib.Path(__file__).resolve().parent.parent
KEXT_REL = pathlib.PurePosixPath("kexts/BigSurfXe")

# --- Pins -------------------------------------------------------------------

LINUX = "linux-6.14"
DRMKMOD = "drm-kmod"
FREEBSD = "freebsd-src"
NULLMOTH = "nullmoth-gpuport"
NULLMOTH_XE = "nullmoth-xe"
SOURCE_REFS = (LINUX, DRMKMOD, FREEBSD, NULLMOTH)
REQUIRED_REFS = SOURCE_REFS + (NULLMOTH_XE,)

XKPI = "gpu-port/xkpi"                      # inside nullmoth-gpuport
PATCH_DIR = "NullMoth-Xe/patches/xkpi"      # inside nullmoth-xe
EXPECTED_PATCHES = 50


XE_DIR = "drivers/gpu/drm/xe"

# Makefile xe-y (lines 28-117) + SR-IOV VF block (125-130) minus xe_heci_gsc,
# xe_module, xe_trace{,_bo,_guc,_lrc}, xe_vsec.
XE_SOURCES = """
xe_bb xe_bo xe_bo_evict xe_devcoredump xe_device xe_device_sysfs xe_dma_buf xe_drm_client xe_exec xe_execlist
xe_exec_queue xe_force_wake xe_ggtt xe_gpu_scheduler xe_gsc xe_gsc_debugfs xe_gsc_proxy xe_gsc_submit xe_gt
xe_gt_ccs_mode xe_gt_clock xe_gt_freq xe_gt_idle xe_gt_mcr xe_gt_pagefault xe_gt_sysfs xe_gt_throttle
xe_gt_tlb_invalidation xe_gt_topology xe_guc xe_guc_ads xe_guc_capture xe_guc_ct xe_guc_db_mgr xe_guc_hwconfig
xe_guc_id_mgr xe_guc_klv_helpers xe_guc_log xe_guc_pc xe_guc_submit xe_hw_engine xe_hw_engine_class_sysfs
xe_hw_engine_group xe_hw_fence xe_huc xe_irq xe_lrc xe_migrate xe_mmio xe_mocs xe_oa xe_observation xe_pat xe_pci
xe_pcode xe_pm xe_preempt_fence xe_pt xe_pt_walk xe_query xe_range_fence xe_reg_sr xe_reg_whitelist xe_rtp
xe_ring_ops xe_sa xe_sched_job xe_step xe_sync xe_tile xe_tile_sysfs xe_ttm_sys_mgr xe_ttm_stolen_mgr
xe_ttm_vram_mgr xe_tuning xe_uc xe_uc_fw xe_vm xe_vram xe_vram_freq xe_wait_user_fence xe_wa xe_wopcm
xe_gt_sriov_vf xe_guc_relay xe_memirq xe_sriov xe_sriov_vf
""".split()
XE_MAKEFILE_EXCLUDED = ("xe_heci_gsc", "xe_module", "xe_trace", "xe_trace_bo", "xe_trace_guc",
                        "xe_trace_lrc", "xe_vsec")
XE_HEADER_EXCLUDE = re.compile(r"^(xe_trace.*|xe_vsec)\.h$")
XE_HEADER_SUBDIRS = ("regs", "abi", "instructions")
XE_EXTRA = (
    f"{XE_DIR}/xe_wa_oob.rules",
    f"{XE_DIR}/xe_gen_wa_oob.c",
    f"{XE_DIR}/display/xe_display.h",
    # Even without display support, regs/xe_reg_defs.h includes the compatibility
    # header, which in turn includes the i915 header.
    f"{XE_DIR}/compat-i915-headers/i915_reg_defs.h",
    "drivers/gpu/drm/i915/i915_reg_defs.h",
    "include/uapi/drm/xe_drm.h",
)
# Only these (ref, origin) pairs receive gpl_allowed=yes in provenance.tsv.
# preflight-xe.py checks that field for files in the compile closure.
GPL_ALLOWED = {
    (LINUX, f"{XE_DIR}/xe_pt_walk.c"), (LINUX, f"{XE_DIR}/xe_pt_walk.h"),
    (DRMKMOD, "include/drm/drm_format_helper.h"), (DRMKMOD, "include/drm/drm_gem_ttm_helper.h"),
}

DRM_DIR = "drivers/gpu/drm"
DRM_CORE = """
drm_atomic drm_atomic_uapi drm_auth drm_blend drm_bridge drm_cache drm_color_mgmt drm_connector drm_crtc
drm_displayid drm_drv drm_dumb_buffers drm_edid drm_eld drm_encoder drm_file drm_fourcc drm_framebuffer drm_gem
drm_ioctl drm_lease drm_managed drm_mm drm_mode_config drm_mode_object drm_modes drm_modeset_lock drm_plane
drm_prime drm_print drm_property drm_rect drm_syncobj drm_sysfs drm_vblank drm_vblank_work drm_vma_manager
""".split()
DRM_CONFIG_GATED = ["drm_pci", "drm_panel"]
DRM_FREEBSD = ["drm_sysctl_freebsd"]
DRM_HELPERS = ["drm_exec", "drm_gpuvm", "drm_buddy", "drm_suballoc"]
DRM_LOCAL_HEADERS = ["drm_crtc_internal.h", "drm_internal.h", "drm_crtc_helper_internal.h",
                     "drm_displayid_internal.h", "drm_trace_freebsd.h", "drm_os_freebsd.h"]
SCHED_SOURCES = ["sched_main", "sched_fence", "sched_entity"]
TTM_SOURCES = ["ttm_bo", "ttm_bo_util", "ttm_bo_vm", "ttm_execbuf_util", "ttm_module", "ttm_pool", "ttm_device",
               "ttm_sys_manager", "ttm_range_manager", "ttm_resource", "ttm_tt"]
DMABUF_SOURCES = ["dma-fence", "dma-fence-array", "dma-fence-chain", "dma-resv"]
DRM_WHOLE_DIRS = ("include", "linuxkpi/bsd/include")

# Only the disp profile compiles these sources. The common drm group in
# build-config.json excludes the KMS helpers so other profiles omit them (#107).
# Makefile xe-$(CONFIG_DRM_XE_DISPLAY) (lines 168-302) with CONFIG_ACPI=y, DEBUG_FS and DRM_FBDEV_EMULATION off,
# minus intel_display_trace (tracepoints; drm-kmod does not carry it).
XE_DISPLAY_SOURCES = """
intel_bo intel_fb_bo intel_fbdev_fb xe_display xe_display_misc xe_display_rps xe_display_wa xe_dsb_buffer
xe_fb_pin xe_hdcp_gsc xe_plane_initial xe_tdf ext/i915_irq ext/i915_utils
""".split()
I915_DISPLAY_SOURCES = """
icl_dsi intel_acpi intel_alpm intel_atomic intel_atomic_plane intel_audio intel_backlight intel_bios intel_bw
intel_cdclk intel_color intel_combo_phy intel_connector intel_crtc intel_crtc_state_dump intel_cursor intel_cx0_phy
intel_ddi intel_ddi_buf_trans intel_display intel_display_conversion intel_display_device intel_display_driver
intel_display_irq intel_display_params intel_display_power intel_display_power_map intel_display_power_well
intel_display_wa intel_dkl_phy intel_dmc intel_dmc_wl intel_dp intel_dp_aux intel_dp_aux_backlight intel_dp_hdcp
intel_dp_link_training intel_dp_mst intel_dp_test intel_dpll intel_dpll_mgr intel_dpt_common intel_drrs intel_dsb
intel_dsi intel_dsi_dcs_backlight intel_dsi_vbt intel_encoder intel_fb intel_fbc intel_fdi intel_fifo_underrun
intel_frontbuffer intel_global_state intel_gmbus intel_hdcp intel_hdcp_gsc_message intel_hdmi intel_hotplug
intel_hotplug_irq intel_hti intel_link_bw intel_lspcon intel_modeset_lock intel_modeset_setup intel_modeset_verify
intel_opregion intel_panel intel_pfit intel_pmdemand intel_pps intel_psr intel_qp_tables intel_quirks
intel_snps_phy intel_tc intel_vblank intel_vdsc intel_vga intel_vrr intel_wm skl_scaler skl_universal_plane
skl_watermark
""".split()
I915_DISPLAY_OFF = {"intel_display_trace": "excluded", "intel_display_debugfs": "DEBUG_FS",
                    "intel_display_debugfs_params": "DEBUG_FS", "intel_pipe_crc": "DEBUG_FS",
                    "intel_fbdev": "DRM_FBDEV_EMULATION"}
I915_SOC_SOURCES = ["intel_dram", "intel_pch", "intel_rom"]
# i915 headers outside display/ and soc/ that compat-i915-headers reach as "../../i915/<name>" (Linux 6.14 copy,
# next to the already vendored i915_reg_defs.h), plus what they include in turn.
I915_COMPAT_HEADERS = """
i915_irq.h i915_reg.h i915_utils.h intel_clock_gating.h intel_mchbar_regs.h intel_pci_config.h vlv_sideband_reg.h
soc/intel_dram.h soc/intel_gmch.h soc/intel_pch.h soc/intel_rom.h display/intel_display_reg_defs.h
""".split()
# drm_kms_helper-y (drm/Makefile:133-148) as drm-kmod carries it, minus drm_encoder_slave and drm_format_helper
# (no user in i915 display) and drm_kms_helper_common/drm_simple_kms_helper (absent in drm-kmod).
DRM_KMS_HELPERS = """
drm_atomic_helper drm_atomic_state_helper drm_crtc_helper drm_damage_helper drm_flip_work drm_gem_atomic_helper
drm_gem_framebuffer_helper drm_modeset_helper drm_plane_helper drm_probe_helper drm_self_refresh_helper
drm_mipi_dsi
""".split()
# The KMS bridge receives hotplug events through a DRM client (#107). It builds
# its own atomic states, but drm_client_init still calls drm_client_modeset_create.
DRM_CLIENT_SOURCES = ["drm_client", "drm_client_event", "drm_client_modeset"]
# drm_display_helper-y (display/Makefile) for DP, DSC and HDMI; HDCP is answered by nmx_drm_os.c, tunnel is #69.
DRM_DISPLAY_HELPERS = """
drm_display_helper_mod drm_dp_dual_mode_helper drm_dp_helper drm_dp_mst_topology drm_dsc_helper drm_hdmi_helper
drm_scdc_helper
""".split()
DRM_DISPLAY_HEADERS = ["drm_dp_helper_internal.h", "drm_dp_mst_topology_internal.h"]

LKPI_SRC = "sys/compat/linuxkpi/common/src"
LKPI_SOURCES = """
linux_acpi linux_domain linux_firmware linux_folio linux_hdmi linux_hrtimer linux_idr linux_interrupt linux_kmod
linux_kobject linux_kthread linux_lock linux_math linux_radix linux_seq_buf linux_seq_file linux_shmemfs
linux_shrinker linux_simple_attr linux_siphash linux_slab linux_tasklet linux_timesub linux_work linux_xarray
linuxkpi_hdmikmod linuxkpi_videokmod
""".split()
LKPI_FORKED = ["linux_schedule"]            # E-LKPI-1 is applied at build time
CK_SOURCES = ["sys/contrib/ck/src/ck_epoch.c"]
FREEBSD_WHOLE_DIRS = ("sys/compat/linuxkpi/common/include", "sys/compat/linuxkpi/dummy/include",
                      "sys/contrib/dev/acpica/include")

SHIM_WHOLE_DIRS = ("bsdcompat/include", "bsdcompat/src", "override/include")
SHIM_OVERRIDE_SRC_SKIP = {"nmx_fb_bridge.c", "nmx_intel_stolen.c"}
SHIM_OVERRIDE_XE = ("nmx_xe_compat.h", "nmx_xe_glue.c", "nmx_xe_heci_gsc.c", "nmx_xe_hmm.c", "nmx_xe_debug.c",
                    "nmx_xe_trace.h", "xe_trace.h", "xe_trace_bo.h", "xe_trace_guc.h", "xe_trace_lrc.h",
                    "xe_vsec.h", "tests/xe_test.h")
SHIM_XNU = ("nmx_pci.cpp", "nmx_dma.cpp", "nmx_vm.cpp", "nmx_mm.cpp", "nmx_devfs.cpp", "nmx_platform.cpp",
            "nmx_diag.cpp")

# T-PROV-EXCLUDED checks paths relative to the kext root, including the vendor/ or shim/ prefix.
FORBIDDEN = (
    re.compile(r"^vendor/linux-6\.14/drivers/gpu/drm/xe/(xe_trace[^/]*|xe_vsec[^/]*|tests/.*|xe_hmm\.c|"
               r"xe_module\.c|xe_heci_gsc\.c)$"),
    re.compile(r"(^|/)gplv2(/|$)"),
    re.compile(r"^shim/nullmoth/override/xe/(nmx_xe_pt_walk\.c|xe_pt_walk\.h|xe_res_cursor\.h|nmx_xe_module\.c)$"),
)

EXPECTED_COUNTS = {
    "xe-source": 88, "drm-core": 37, "drm-config-gated": 2, "drm-freebsd": 1, "drm-helper": 4,
    "drm-sched": 3, "drm-ttm": 11, "dma-buf": 4, "lkpi-source": 27, "lkpi-forked": 1, "ck": 1,
    "disp-xe-source": 14, "disp-i915-source": 87, "disp-kms-helper": 12, "disp-display-helper": 7,
    "disp-drm-client": 3,
}
DRM_SIDE_GROUPS = ("drm-core", "drm-config-gated", "drm-freebsd", "drm-helper", "drm-sched", "drm-ttm", "dma-buf")
EXPECTED_DRM_SIDE = 62

COLUMNS = ("path", "ref", "commit", "origin", "spdx", "license", "upstream_sha256", "vendored_sha256",
           "patched", "gpl_allowed", "note")
SPDX_WINDOW = 4096
FILE_MODE = 0o644

# --- SPDX expressions ---------------------------------------------------------

_SPDX_TOKEN = re.compile(r"\s*(\(|\)|[A-Za-z0-9.+\-]+)")
_ID_ALIASES = {
    "GPL-2.0": "GPL-2.0-only", "GPL-2.0+": "GPL-2.0-or-later", "GPL-1.0+": "GPL-1.0-or-later",
    "LGPL-2.0": "LGPL-2.0-only", "LGPL-2.0+": "LGPL-2.0-or-later", "LGPL-2.1": "LGPL-2.1-only",
    "LGPL-2.1+": "LGPL-2.1-or-later", "BSD-2-Clause-FreeBSD": "BSD-2-Clause", "BSD-2-Clause-NetBSD": "BSD-2-Clause",
}
GPL_EXCEPTIONS = {"Linux-syscall-note"}


class SpdxError(ValueError):
    pass


def spdx_parse(text):
    """Parse an SPDX license expression into a tree.

    Tree nodes: ("id", name), ("with", name, exception), ("and", [nodes]), ("or", [nodes]).
    AND binds tighter than OR; WITH binds tightest; operators are case-insensitive.
    Identifiers are normalized (GPL-2.0 -> GPL-2.0-only, GPL-2.0+ -> GPL-2.0-or-later).
    """
    tokens = []
    position = 0
    text = text.strip()
    while position < len(text):
        match = _SPDX_TOKEN.match(text, position)
        if not match:
            raise SpdxError(f"bad character in SPDX expression {text!r} at {position}")
        tokens.append(match.group(1))
        position = match.end()
        while position < len(text) and text[position].isspace():
            position += 1
    if not tokens:
        raise SpdxError("empty SPDX expression")
    index = 0

    def peek():
        return tokens[index] if index < len(tokens) else None

    def take():
        nonlocal index
        token = peek()
        if token is None:
            raise SpdxError(f"truncated SPDX expression {text!r}")
        index += 1
        return token

    def is_op(token, name):
        return token is not None and token.upper() == name

    def atom():
        token = take()
        if token == "(":
            node = expr()
            if take() != ")":
                raise SpdxError(f"unbalanced parenthesis in {text!r}")
            return node
        if token == ")" or token.upper() in ("AND", "OR", "WITH"):
            raise SpdxError(f"unexpected {token!r} in {text!r}")
        node = ("id", _ID_ALIASES.get(token, token))
        if is_op(peek(), "WITH"):
            take()
            exception = take()
            if exception in ("(", ")") or exception.upper() in ("AND", "OR", "WITH"):
                raise SpdxError(f"bad exception {exception!r} in {text!r}")
            node = ("with", node[1], exception)
        return node

    def conjunction():
        items = [atom()]
        while is_op(peek(), "AND"):
            take()
            items.append(atom())
        return items[0] if len(items) == 1 else ("and", items)

    def expr():
        items = [conjunction()]
        while is_op(peek(), "OR"):
            take()
            items.append(conjunction())
        return items[0] if len(items) == 1 else ("or", items)

    tree = expr()
    if index != len(tokens):
        raise SpdxError(f"trailing tokens in {text!r}: {tokens[index:]}")
    return tree


def spdx_format(tree, parent=None):
    kind = tree[0]
    if kind == "id":
        return tree[1]
    if kind == "with":
        return f"{tree[1]} WITH {tree[2]}"
    joined = f" {kind.upper()} ".join(spdx_format(item, kind) for item in tree[1])
    return f"({joined})" if parent is not None and parent != kind else joined


def spdx_options(tree):
    """Disjunctive normal form: a list of frozensets of terms; any one set satisfies the expression."""
    kind = tree[0]
    if kind == "id":
        return [frozenset([tree[1]])]
    if kind == "with":
        return [frozenset([f"{tree[1]} WITH {tree[2]}"])]
    if kind == "or":
        return [option for item in tree[1] for option in spdx_options(item)]
    options = [frozenset()]
    for item in tree[1]:
        options = [left | right for left in options for right in spdx_options(item)]
    return options


def _term_is_gpl(term):
    name, _, exception = term.partition(" WITH ")
    if exception in GPL_EXCEPTIONS:
        return False
    return name.startswith("GPL-")


def spdx_requires_gpl(text):
    """True when every way to satisfy the expression includes a GPL license (WITH Linux-syscall-note excepted)."""
    return all(any(_term_is_gpl(term) for term in option) for option in spdx_options(spdx_parse(text)))


def spdx_ids(text):
    return sorted({term.split(" WITH ")[0] for option in spdx_options(spdx_parse(text)) for term in option}
                  | {term.split(" WITH ")[1] for option in spdx_options(spdx_parse(text)) for term in option
                     if " WITH " in term})


_SPDX_LINE = re.compile(rb"SPDX-License-Identifier:[ \t]*([^\r\n]*)")


def find_spdx(data):
    """Return the raw SPDX expression from the first 4 KiB of `data`, or None.

    A match inside a string literal (a generator that prints an SPDX line, e.g. xe_gen_wa_oob.c) is skipped.
    """
    window = data[:SPDX_WINDOW]
    for match in _SPDX_LINE.finditer(window):
        line_start = window.rfind(b"\n", 0, match.start()) + 1
        if b'"' in window[line_start:match.start()]:
            continue
        raw = match.group(1).decode("utf-8", "replace")
        raw = raw.split("*/")[0].strip().rstrip("*").strip()
        if raw:
            return raw
    return None


# Notice texts recognised when a file has no SPDX line, first match wins.  Values are SPDX ids or expressions;
# "MIT-boilerplate" is the plan's name for the MIT permission text without an SPDX line.
_NOTICE_TEXTS = (
    (re.compile(rb"This is your license from Intel Corp"), "Intel-ACPI OR BSD-3-Clause OR GPL-2.0-only"),
    (re.compile(rb"Permission is hereby granted, free of charge"), "MIT-boilerplate"),
    (re.compile(rb"Permission to use, copy, modify, distribute, and sell"), "HPND-sell-variant"),
    (re.compile(rb"Permission to use, copy, modify, and/or distribute"), "ISC"),
    (re.compile(rb"Redistribution and use in source and binary forms(?s:.*)(Neither the name|endorse or promote)"),
     "BSD-3-Clause"),
    (re.compile(rb"Redistribution and use in source and binary forms"), "BSD-2-Clause"),
    (re.compile(rb"GNU General Public License"), "GPL-2.0-only"),
)
NOTICE_WINDOW = 8192
# Ids whose terms are the notice inside each file (no separate text in LICENSES/), or no assertion at all.
IN_FILE_IDS = {"HPND-sell-variant", "ISC", "Intel-ACPI", "NOASSERTION"}


def classify_license(ref, data):
    """Return (spdx column, normalized license column) for one file.

    The SPDX line wins.  Otherwise a recognised notice text is used; a file with neither is NOASSERTION
    (an empty file is "empty").  NullMoth files without SPDX are PolyForm-Noncommercial-1.0.0, combined with
    the notice they carry from a FreeBSD/MIT original.
    """
    raw = find_spdx(data)
    if raw is not None:
        return raw, spdx_format(spdx_parse(raw))
    head = data[:NOTICE_WINDOW]
    text = None
    if not data.strip():
        text = "empty"
    else:
        for pattern, value in _NOTICE_TEXTS:
            if pattern.search(head):
                text = value
                break
    if ref == NULLMOTH:
        if text in (None, "empty"):
            return "none", "PolyForm-Noncommercial-1.0.0"
        own = "MIT" if text == "MIT-boilerplate" else text
        if " OR " in own:
            own = f"({own})"
        return "none", f"{own} AND PolyForm-Noncommercial-1.0.0"
    return "none", text or "NOASSERTION"


def license_requires_gpl(value):
    if value in ("empty", "MIT-boilerplate"):
        return False
    return spdx_requires_gpl(value)


def license_ids(value):
    if value == "MIT-boilerplate":
        return ["MIT"]
    if value == "empty":
        return []
    return spdx_ids(value)


# --- refs.lock and refs -------------------------------------------------------

def read_lock(root):
    entries = {}
    for line in (root / "refs.lock").read_text().splitlines():
        if not line.strip() or line.startswith("#"):
            continue
        fields = line.split("\t")
        if len(fields) != 5:
            raise ValueError(f"refs.lock: expected 5 tab-separated fields: {line!r}")
        name, url, ref, commit, paths = fields
        entries[name] = {"url": url, "ref": ref, "commit": commit, "paths": paths}
    missing = [name for name in REQUIRED_REFS if name not in entries]
    if missing:
        raise ValueError(f"refs.lock lacks {missing}")
    return entries


def read_head(repo):
    """Resolve HEAD from the .git files without running git inside refs/."""
    git = repo / ".git"
    if git.is_file():
        pointer = git.read_text().strip()
        if not pointer.startswith("gitdir: "):
            raise ValueError(f"{git}: not a gitdir pointer")
        git = (repo / pointer[len("gitdir: "):]).resolve()
    head = (git / "HEAD").read_text().strip()
    if not head.startswith("ref: "):
        return head
    name = head[len("ref: "):]
    loose = git / name
    if loose.is_file():
        return loose.read_text().strip()
    packed = git / "packed-refs"
    if packed.is_file():
        for line in packed.read_text().splitlines():
            if line.endswith(" " + name):
                return line.split(" ", 1)[0]
    raise ValueError(f"{repo}: cannot resolve {name}")


def sha256_bytes(data):
    return hashlib.sha256(data).hexdigest()


def read_regular(path):
    """Read a regular file; refuse symlinks so nothing outside the ref is reached."""
    if path.is_symlink() or not path.is_file():
        raise ValueError(f"not a regular file: {path}")
    return path.read_bytes()


def _walk(base):
    """Sorted relative POSIX paths of every regular file under `base`; symlinks are an error."""
    found = []
    for directory, dirs, files in os.walk(base, followlinks=False):
        current = pathlib.Path(directory)
        for name in dirs:
            if (current / name).is_symlink():
                raise ValueError(f"symlinked directory: {current / name}")
        for name in files:
            path = current / name
            if path.is_symlink() or not path.is_file():
                raise ValueError(f"not a regular file: {path}")
            found.append(path.relative_to(base).as_posix())
    return sorted(found)


# --- Selection ------------------------------------------------------------------

def _entry(ref, origin, group):
    if ref == NULLMOTH:
        relative = origin[len(XKPI) + 1:]
        dest = f"shim/nullmoth/{relative}"
    else:
        dest = f"vendor/{ref}/{origin}"
    return {"path": dest, "ref": ref, "origin": origin, "group": group}


def select_upstream(root):
    """Entries for vendor/ (sorted by path).  Whole-directory groups are enumerated from refs/."""
    refs = root / "refs"
    entries = []
    linux_xe = refs / LINUX / XE_DIR
    for name in XE_SOURCES:
        entries.append(_entry(LINUX, f"{XE_DIR}/{name}.c", "xe-source"))
    for name in sorted(os.listdir(linux_xe)):
        if name.endswith(".h") and (linux_xe / name).is_file() and not XE_HEADER_EXCLUDE.match(name):
            entries.append(_entry(LINUX, f"{XE_DIR}/{name}", "xe-header"))
    for sub in XE_HEADER_SUBDIRS:
        for relative in _walk(linux_xe / sub):
            entries.append(_entry(LINUX, f"{XE_DIR}/{sub}/{relative}", "xe-header"))
    for origin in XE_EXTRA:
        entries.append(_entry(LINUX, origin, "xe-extra"))

    groups = (("drm-core", DRM_CORE, DRM_DIR), ("drm-config-gated", DRM_CONFIG_GATED, DRM_DIR),
              ("drm-freebsd", DRM_FREEBSD, DRM_DIR), ("drm-helper", DRM_HELPERS, DRM_DIR),
              ("drm-sched", SCHED_SOURCES, f"{DRM_DIR}/scheduler"), ("drm-ttm", TTM_SOURCES, f"{DRM_DIR}/ttm"),
              ("dma-buf", DMABUF_SOURCES, "drivers/dma-buf"))
    for group, names, base in groups:
        for name in names:
            entries.append(_entry(DRMKMOD, f"{base}/{name}.c", group))
    for name in DRM_LOCAL_HEADERS:
        entries.append(_entry(DRMKMOD, f"{DRM_DIR}/{name}", "drm-header"))
    for sub in ("scheduler", "ttm"):
        base = refs / DRMKMOD / DRM_DIR / sub
        for name in sorted(os.listdir(base)):
            if name.endswith(".h"):
                entries.append(_entry(DRMKMOD, f"{DRM_DIR}/{sub}/{name}", "drm-header"))
    for directory in DRM_WHOLE_DIRS:
        for relative in _walk(refs / DRMKMOD / directory):
            entries.append(_entry(DRMKMOD, f"{directory}/{relative}", "drm-include"))

    entries += select_display(root)

    for name in LKPI_SOURCES:
        entries.append(_entry(FREEBSD, f"{LKPI_SRC}/{name}.c", "lkpi-source"))
    for name in LKPI_FORKED:
        entries.append(_entry(FREEBSD, f"{LKPI_SRC}/{name}.c", "lkpi-forked"))
    for origin in CK_SOURCES:
        entries.append(_entry(FREEBSD, origin, "ck"))
    for directory in FREEBSD_WHOLE_DIRS:
        for relative in _walk(refs / FREEBSD / directory):
            entries.append(_entry(FREEBSD, f"{directory}/{relative}", "lkpi-include"))
    return entries


def select_shim(series_xkpi):
    """Entries for shim/nullmoth/, chosen from the post-series xkpi tree."""
    chosen = []
    for directory in SHIM_WHOLE_DIRS:
        chosen += [f"{directory}/{relative}" for relative in _walk(series_xkpi / directory)]
    chosen += [f"override/src/{name}" for name in _walk(series_xkpi / "override/src")
               if "/" not in name and name not in SHIM_OVERRIDE_SRC_SKIP]
    chosen += [f"override/xe/{name}" for name in SHIM_OVERRIDE_XE]
    chosen += [f"xnu/{name}" for name in SHIM_XNU]
    entries = []
    for relative in chosen:
        group = "shim-" + relative.split("/", 1)[0] if not relative.startswith("override/") \
            else "shim-override-" + relative.split("/")[1]
        entries.append(_entry(NULLMOTH, f"{XKPI}/{relative}", group))
    return entries


# --- NullMoth-Xe series -------------------------------------------------------

_PATCH_NAME = re.compile(r"^(\d{4})-.*\.patch$")
_DIFF_HEADER = re.compile(r"^diff --git a/(\S+) b/(\S+)$", re.M)


def list_patches(root):
    directory = root / "refs" / NULLMOTH_XE / PATCH_DIR
    patches = []
    for name in sorted(os.listdir(directory)):
        match = _PATCH_NAME.match(name)
        if match:
            patches.append((match.group(1), directory / name))
    numbers = [int(number) for number, _ in patches]
    if numbers != list(range(1, EXPECTED_PATCHES + 1)):
        raise ValueError(f"expected patches 0001-{EXPECTED_PATCHES:04d} in order, found {numbers}")
    return patches


def patch_targets(data):
    """Paths (relative to xkpi) a patch touches; refuses anything outside gpu-port/xkpi/."""
    targets = set()
    for left, right in _DIFF_HEADER.findall(data.decode("utf-8", "replace")):
        for path in (left, right):
            parts = pathlib.PurePosixPath(path).parts
            if ".." in parts or not path.startswith(XKPI + "/"):
                raise ValueError(f"patch path outside {XKPI}: {path}")
            targets.add(path[len(XKPI) + 1:])
    for line in data.decode("utf-8", "replace").splitlines():
        if line.startswith(("rename from", "copy from", "GIT binary patch")):
            raise ValueError(f"unsupported patch feature: {line}")
    return targets


def apply_series(root, scratch):
    """Copy d96eaca xkpi into `scratch` and apply the series with `git apply`.

    Returns (path of the post-series xkpi, {relative path: [patch numbers]}, [per-patch log]).
    The temporary tree is outside every git repository (GIT_CEILING_DIRECTORIES), so git acts as a plain
    patch program; nothing from the patches or the tree is run.
    """
    source = root / "refs" / NULLMOTH / XKPI
    tree = scratch / "tree"
    xkpi = tree / XKPI
    xkpi.parent.mkdir(parents=True)
    for relative in _walk(source):
        target = xkpi / relative
        target.parent.mkdir(parents=True, exist_ok=True)
        target.write_bytes(read_regular(source / relative))
    env = {key: value for key, value in os.environ.items() if not key.startswith("GIT_")}
    env["GIT_CEILING_DIRECTORIES"] = str(scratch.parent)
    env["GIT_CONFIG_NOSYSTEM"] = "1"
    env["GIT_CONFIG_GLOBAL"] = os.devnull
    touched = {}
    log = []
    for number, patch in list_patches(root):
        data = read_regular(patch)
        targets = patch_targets(data)
        staged = scratch / f"{number}.patch"
        staged.write_bytes(data)
        result = subprocess.run(["git", "apply", "--whitespace=nowarn", str(staged)], cwd=tree, env=env,
                                capture_output=True, text=True)
        if result.returncode != 0:
            raise RuntimeError(f"patch {patch.name} failed to apply: {result.stderr.strip()}")
        for target in targets:
            touched.setdefault(target, []).append(number)
        log.append({"patch": patch.name, "applied": True, "files": sorted(targets)})
    return xkpi, touched, log


# --- Row construction ------------------------------------------------------------

def build_rows(root, scratch):
    lock = read_lock(root)
    refs = root / "refs"
    for name in REQUIRED_REFS:
        head = read_head(refs / name)
        if head != lock[name]["commit"]:
            raise ValueError(f"refs/{name} HEAD {head} != refs.lock {lock[name]['commit']}")
    xkpi, touched, log = apply_series(root, scratch)
    entries = select_upstream(root) + select_shim(xkpi)
    rows = []
    contents = {}
    for entry in entries:
        ref = entry["ref"]
        upstream_path = refs / ref / entry["origin"]
        upstream = read_regular(upstream_path) if upstream_path.exists() or upstream_path.is_symlink() else None
        if ref == NULLMOTH:
            relative = entry["origin"][len(XKPI) + 1:]
            data = read_regular(xkpi / relative)
            patched = touched.get(relative, [])
        else:
            if upstream is None:
                raise ValueError(f"missing in refs/{ref}: {entry['origin']}")
            data = upstream
            patched = []
        spdx, license_value = classify_license(ref, data)
        rows.append({
            "path": entry["path"], "ref": ref, "commit": lock[ref]["commit"], "origin": entry["origin"],
            "spdx": spdx, "license": license_value,
            "upstream_sha256": sha256_bytes(upstream) if upstream is not None else "absent",
            "vendored_sha256": sha256_bytes(data),
            "patched": f"{NULLMOTH_XE}:{','.join(patched)}" if patched else "-",
            "gpl_allowed": "yes" if (ref, entry["origin"]) in GPL_ALLOWED else "-",
            "note": entry["group"],
        })
        contents[entry["path"]] = data
    rows.sort(key=lambda row: row["path"])
    paths = [row["path"] for row in rows]
    if len(paths) != len(set(paths)):
        raise ValueError("duplicate destination paths in the selection")
    return rows, contents, log, lock


def format_tsv(rows):
    lines = ["\t".join(COLUMNS)]
    for row in rows:
        values = [row[column] for column in COLUMNS]
        if any("\t" in value or "\n" in value for value in values):
            raise ValueError(f"tab or newline in provenance value for {row['path']}")
        lines.append("\t".join(values))
    return "\n".join(lines) + "\n"


def parse_tsv(text):
    lines = text.splitlines()
    if not lines or tuple(lines[0].split("\t")) != COLUMNS:
        raise ValueError("provenance.tsv header does not match the plan's columns")
    rows = []
    for number, line in enumerate(lines[1:], start=2):
        values = line.split("\t")
        if len(values) != len(COLUMNS):
            raise ValueError(f"provenance.tsv:{number}: expected {len(COLUMNS)} columns")
        rows.append(dict(zip(COLUMNS, values)))
    return rows


# --- NOTICE and LICENSES -------------------------------------------------------

LICENSE_SOURCES = {
    # output name: (ref, path)
    "GPL-2.0": (LINUX, "LICENSES/preferred/GPL-2.0"),
    "MIT": (LINUX, "LICENSES/preferred/MIT"),
    "BSD-2-Clause": (LINUX, "LICENSES/preferred/BSD-2-Clause"),
    "BSD-3-Clause": (LINUX, "LICENSES/preferred/BSD-3-Clause"),
    "Linux-syscall-note": (LINUX, "LICENSES/exceptions/Linux-syscall-note"),
    "Linux-COPYING": (LINUX, "COPYING"),
    "PolyForm-Noncommercial-1.0.0": (NULLMOTH, "LICENSE"),
    "FreeBSD-COPYRIGHT": (FREEBSD, "COPYRIGHT"),
    "NullMoth-Xe-LICENSE": (NULLMOTH_XE, "LICENSE"),
}
# SPDX id (after normalization) -> LICENSES/ file that holds its text.
LICENSE_TEXT_FOR_ID = {
    "GPL-2.0-only": "GPL-2.0", "GPL-2.0-or-later": "GPL-2.0", "MIT": "MIT", "BSD-2-Clause": "BSD-2-Clause",
    "BSD-3-Clause": "BSD-3-Clause", "Linux-syscall-note": "Linux-syscall-note",
    "PolyForm-Noncommercial-1.0.0": "PolyForm-Noncommercial-1.0.0",
}


def build_licenses(root):
    files = {}
    for name, (ref, path) in sorted(LICENSE_SOURCES.items()):
        files[name] = read_regular(root / "refs" / ref / path)
    return files


def build_notice(root, lock):
    license_text = read_regular(root / "refs" / NULLMOTH / "LICENSE").decode()
    required = [line for line in license_text.splitlines()
                if line.startswith("Required Notice:")]
    if not required:
        raise ValueError("refs/nullmoth-gpuport/LICENSE has no 'Required Notice:' line")

    def pin(name):
        return f"{lock[name]['url']} {lock[name]['ref']} {lock[name]['commit']}"

    sections = [
        "BigSurfXe third-party notices",
        "",
        "kexts/BigSurfXe/vendor/ and kexts/BigSurfXe/shim/ hold unmodified copies of the upstream files",
        "listed in provenance.tsv (one row per file: source, commit, original path, SPDX expression and",
        "license). Every copy keeps its upstream copyright and license header. Generated by",
        "tools/vendor-xe.py; do not edit by hand. License texts are in LICENSES/.",
        "",
        "NullMoth xkpi shim (shim/nullmoth/)",
        f"  Source: {pin(NULLMOTH)} (gpu-port/xkpi)",
        "  License: PolyForm Noncommercial 1.0.0 (LICENSES/PolyForm-Noncommercial-1.0.0) for NullMoth's",
        "  own files; files carrying an SPDX line or a FreeBSD/MIT notice keep that license as well.",
        *[f"  {line}" for line in required],
        "",
        "NullMoth-Xe patch series (applied to shim/nullmoth/ before vendoring)",
        f"  Source: {pin(NULLMOTH_XE)} ({PATCH_DIR}/0001-{EXPECTED_PATCHES:04d})",
        "  Copyright (c) 2026 VedCloud. Changes to a third-party component stay under that component's",
        "  license (LICENSES/NullMoth-Xe-LICENSE, sections 1 and 4).",
        "  Lost-wakeup fix credited to VedCloud.",
        "",
        "Linux 6.14 (vendor/linux-6.14/)",
        f"  Source: {pin(LINUX)}",
        "  License: per-file SPDX (MIT, GPL-2.0-only OR MIT, GPL-2.0-only for xe_pt_walk.c/.h);",
        "  LICENSES/GPL-2.0, LICENSES/MIT, LICENSES/Linux-syscall-note, LICENSES/Linux-COPYING.",
        "  Copyright Intel Corporation and the Linux kernel authors.",
        "",
        "drm-kmod (vendor/drm-kmod/)",
        f"  Source: {pin(DRMKMOD)}",
        "  License: per-file SPDX or notice text (MIT, BSD-2-Clause, GPL-2.0 OR MIT); LICENSES/MIT,",
        "  LICENSES/BSD-2-Clause, LICENSES/GPL-2.0. Copyright the Linux DRM authors and the FreeBSD Project.",
        "",
        "FreeBSD (vendor/freebsd-src/)",
        f"  Source: {pin(FREEBSD)}",
        "  License: LICENSES/FreeBSD-COPYRIGHT and per-file notices (BSD-2-Clause; ACPICA headers",
        "  BSD-3-Clause OR GPL-2.0; Concurrency Kit BSD-2-Clause).",
        "",
        "Intel graphics firmware",
        "  Not committed. The build embeds refs/linux-firmware xe/lnl_guc_70.bin under",
        "  kexts/BigSurfXe/firmware/LICENSE.xe (see firmware/firmware.lock).",
        "",
    ]
    return "\n".join(sections).encode()


# --- populate / verify ------------------------------------------------------------

def select_display(root):
    """xe display entries (profile disp): xe/display + compat-i915-headers from Linux 6.14, i915 display/soc and
    the KMS and display helpers from drm-kmod (PLAN-xe-display.md 1.2)."""
    refs = root / "refs"
    entries = []
    xe_display = f"{XE_DIR}/display"
    for name in XE_DISPLAY_SOURCES:
        entries.append(_entry(LINUX, f"{xe_display}/{name}.c", "disp-xe-source"))
    for relative in _walk(refs / LINUX / xe_display):
        if relative.endswith(".h") and relative != "xe_display.h":           # xe_display.h: XE_EXTRA
            entries.append(_entry(LINUX, f"{xe_display}/{relative}", "disp-xe-header"))
    compat = f"{XE_DIR}/compat-i915-headers"
    for relative in _walk(refs / LINUX / compat):
        if relative != "i915_reg_defs.h":                                     # XE_EXTRA
            entries.append(_entry(LINUX, f"{compat}/{relative}", "disp-xe-header"))
    for name in I915_COMPAT_HEADERS:
        entries.append(_entry(LINUX, f"{DRM_DIR}/i915/{name}", "disp-i915-compat-header"))

    i915 = f"{DRM_DIR}/i915"
    for name in I915_DISPLAY_SOURCES:
        entries.append(_entry(DRMKMOD, f"{i915}/display/{name}.c", "disp-i915-source"))
    for name in I915_SOC_SOURCES:
        entries.append(_entry(DRMKMOD, f"{i915}/soc/{name}.c", "disp-i915-source"))
    for sub in ("display", "soc"):
        for name in sorted(os.listdir(refs / DRMKMOD / i915 / sub)):
            if name.endswith(".h") and (refs / DRMKMOD / i915 / sub / name).is_file():
                entries.append(_entry(DRMKMOD, f"{i915}/{sub}/{name}", "disp-i915-header"))

    for name in DRM_KMS_HELPERS:
        entries.append(_entry(DRMKMOD, f"{DRM_DIR}/{name}.c", "disp-kms-helper"))
    for name in DRM_CLIENT_SOURCES:
        entries.append(_entry(DRMKMOD, f"{DRM_DIR}/{name}.c", "disp-drm-client"))
    for name in DRM_DISPLAY_HELPERS:
        entries.append(_entry(DRMKMOD, f"{DRM_DIR}/display/{name}.c", "disp-display-helper"))
    for name in DRM_DISPLAY_HEADERS:
        entries.append(_entry(DRMKMOD, f"{DRM_DIR}/display/{name}", "disp-display-helper-header"))
    return entries


def _sync_tree(base, wanted):
    """Make `base` hold exactly `wanted` ({relative path: bytes}); untouched files keep their mtime."""
    base.mkdir(parents=True, exist_ok=True)
    existing = set(_walk(base))
    for relative in sorted(existing - set(wanted)):
        (base / relative).unlink()
    for relative, data in sorted(wanted.items()):
        target = base / relative
        if relative in existing and target.read_bytes() == data:
            if (target.stat().st_mode & 0o777) != FILE_MODE:
                target.chmod(FILE_MODE)
            continue
        target.parent.mkdir(parents=True, exist_ok=True)
        temporary = target.with_name(target.name + ".vendor-xe.tmp")
        temporary.write_bytes(data)
        temporary.chmod(FILE_MODE)
        temporary.replace(target)
    for directory, _, _ in os.walk(base, topdown=False):      # children before parents
        current = pathlib.Path(directory)
        if current != base and not any(current.iterdir()):
            current.rmdir()


def _write_if_changed(path, data):
    if path.is_file() and path.read_bytes() == data:
        return
    path.parent.mkdir(parents=True, exist_ok=True)
    path.write_bytes(data)
    path.chmod(FILE_MODE)


def populate(root=ROOT):
    root = pathlib.Path(root)
    kext = root / KEXT_REL
    with tempfile.TemporaryDirectory(prefix="vendor-xe-") as temporary:
        scratch = pathlib.Path(temporary) / "work"
        scratch.mkdir()
        rows, contents, log, lock = build_rows(root, scratch)
        vendor = {path[len("vendor/"):]: data for path, data in contents.items() if path.startswith("vendor/")}
        shim = {path[len("shim/"):]: data for path, data in contents.items() if path.startswith("shim/")}
        _sync_tree(kext / "vendor", vendor)
        _sync_tree(kext / "shim", shim)
        _write_if_changed(kext / "provenance.tsv", format_tsv(rows).encode())
        _write_if_changed(kext / "NOTICE", build_notice(root, lock))
        _sync_tree(kext / "LICENSES", build_licenses(root))
    return [
        {"check": "X1-POPULATE", "pass": True,
         "details": {"rows": len(rows), "vendor": len(vendor), "shim": len(shim), "groups": group_counts(rows)}},
        {"check": "X1-SERIES", "pass": len(log) == EXPECTED_PATCHES,
         "details": {"applied": len(log), "outside_selection": _patches_outside(log, rows)}},
    ]


def _patches_outside(log, rows):
    shim = {row["origin"][len(XKPI) + 1:] for row in rows if row["ref"] == NULLMOTH}
    return [entry["patch"] for entry in log if not any(target in shim for target in entry["files"])]


def group_counts(rows):
    counts = {}
    for row in rows:
        counts[row["note"]] = counts.get(row["note"], 0) + 1
    return dict(sorted(counts.items()))


def verify(root=ROOT):
    """T-PROV.  Returns check records; raises only when provenance.tsv cannot be read at all."""
    root = pathlib.Path(root)
    kext = root / KEXT_REL
    results = []

    def record(check, ok, details):
        results.append({"check": check, "pass": bool(ok), "details": details})

    rows = parse_tsv((kext / "provenance.tsv").read_text())
    lock = read_lock(root)
    by_path = {row["path"]: row for row in rows}
    on_disk = {f"vendor/{p}" for p in _walk(kext / "vendor")} | {f"shim/{p}" for p in _walk(kext / "shim")}

    # Rows <-> files, order, duplicates.
    problems = []
    if len(by_path) != len(rows):
        problems.append("duplicate rows")
    if [row["path"] for row in rows] != sorted(row["path"] for row in rows):
        problems.append("rows not sorted by path")
    problems += [f"file without row: {p}" for p in sorted(on_disk - set(by_path))]
    problems += [f"row without file: {p}" for p in sorted(set(by_path) - on_disk)]
    record("T-PROV-ROWS", not problems, {"rows": len(rows), "files": len(on_disk), "problems": problems[:50]})

    # Excluded files.
    forbidden = sorted(p for p in on_disk if any(pattern.search(p) for pattern in FORBIDDEN))
    record("T-PROV-EXCLUDED", not forbidden, {"forbidden": forbidden})

    # Source identity: ref/commit vs refs.lock, destination vs origin, refs HEAD.
    problems = []
    heads = {}
    for row in rows:
        ref = row["ref"]
        if ref not in SOURCE_REFS or ref not in lock:
            problems.append(f"{row['path']}: unknown ref {ref}")
            continue
        if row["commit"] != lock[ref]["commit"]:
            problems.append(f"{row['path']}: commit {row['commit']} != refs.lock {lock[ref]['commit']}")
        expected = _entry(ref, row["origin"], row["note"])["path"] if (
            ref != NULLMOTH or row["origin"].startswith(XKPI + "/")) else None
        if expected != row["path"]:
            problems.append(f"{row['path']}: origin {row['origin']} maps to {expected}")
        if row["patched"] != "-" and not row["patched"].startswith(NULLMOTH_XE + ":"):
            problems.append(f"{row['path']}: bad patched value {row['patched']}")
        if row["patched"] != "-" and ref != NULLMOTH:
            problems.append(f"{row['path']}: patched row outside the shim")
    refs_present = all((root / "refs" / name / ".git").exists() for name in REQUIRED_REFS)
    if refs_present:
        for name in REQUIRED_REFS:
            heads[name] = read_head(root / "refs" / name)
            if heads[name] != lock[name]["commit"]:
                problems.append(f"refs/{name} HEAD {heads[name]} != refs.lock {lock[name]['commit']}")
    record("T-PROV-SOURCE", not problems, {"refs_present": refs_present, "problems": problems[:50]})

    # Content: vendored hash, pristine equality, upstream hash.
    problems = []
    for row in rows:
        path = kext / row["path"]
        if not path.is_file():
            continue
        actual = sha256_bytes(read_regular(path))
        if actual != row["vendored_sha256"]:
            problems.append(f"{row['path']}: vendored hash {actual} != {row['vendored_sha256']}")
        if row["patched"] == "-" and row["vendored_sha256"] != row["upstream_sha256"]:
            problems.append(f"{row['path']}: pristine row differs from upstream")
        if (path.stat().st_mode & 0o777) != FILE_MODE:
            problems.append(f"{row['path']}: mode {oct(path.stat().st_mode & 0o777)}")
        if refs_present:
            upstream = root / "refs" / row["ref"] / row["origin"]
            if row["upstream_sha256"] == "absent":
                if upstream.exists():
                    problems.append(f"{row['path']}: recorded absent but present upstream")
                elif row["patched"] == "-":
                    problems.append(f"{row['path']}: absent upstream and not patched")
            elif not upstream.is_file() or sha256_bytes(read_regular(upstream)) != row["upstream_sha256"]:
                problems.append(f"{row['path']}: upstream hash mismatch for {row['ref']}:{row['origin']}")
    record("T-PROV-CONTENT", not problems, {"problems": problems[:50]})

    # License columns re-parse; GPL-only content only where allowed.
    problems = []
    gpl_rows = []
    unasserted = []
    ids = set()
    for row in rows:
        path = kext / row["path"]
        if not path.is_file():
            continue
        try:
            spdx, license_value = classify_license(row["ref"], read_regular(path))
            needs_gpl = license_requires_gpl(row["license"])
            ids.update(license_ids(row["license"]))
        except SpdxError as error:
            problems.append(f"{row['path']}: {error}")
            continue
        if (spdx, license_value) != (row["spdx"], row["license"]):
            problems.append(f"{row['path']}: license columns {row['spdx']!r}/{row['license']!r} "
                            f"re-parse as {spdx!r}/{license_value!r}")
        allowed = (row["ref"], row["origin"]) in GPL_ALLOWED
        if (row["gpl_allowed"] == "yes") != allowed:
            problems.append(f"{row['path']}: gpl_allowed={row['gpl_allowed']}")
        if row["license"] == "NOASSERTION":
            unasserted.append(row["path"])
        if needs_gpl:
            gpl_rows.append(row["path"])
            if row["ref"] == LINUX and row["path"].startswith(f"vendor/{LINUX}/{XE_DIR}/") and not allowed:
                problems.append(f"{row['path']}: GPL-only xe file not in the allowed list")
    present = {(row["ref"], row["origin"]) for row in rows}
    problems += [f"allowed GPL file not vendored: {ref}:{origin}" for ref, origin in sorted(GPL_ALLOWED - present)]
    licenses_dir = kext / "LICENSES"
    missing_texts = sorted(i for i in ids - IN_FILE_IDS if LICENSE_TEXT_FOR_ID.get(i) is None
                           or not (licenses_dir / LICENSE_TEXT_FOR_ID[i]).is_file())
    problems += [f"no license text for {i}" for i in missing_texts]
    record("T-PROV-SPDX", not problems, {
        "license_ids": sorted(ids), "problems": problems[:50],
        # Informational: GPL-only headers under whole-directory imports; T-GPL decides on the .d closure.
        "gpl_required_files": gpl_rows, "noassertion_files": len(unasserted)})

    # Group counts and the hard-coded name lists.
    counts = group_counts(rows)
    problems = [f"{group}: {counts.get(group, 0)} != {want}" for group, want in EXPECTED_COUNTS.items()
                if counts.get(group, 0) != want]
    drm_side = sum(counts.get(group, 0) for group in DRM_SIDE_GROUPS)
    if drm_side != EXPECTED_DRM_SIDE:
        problems.append(f"DRM-side sources {drm_side} != {EXPECTED_DRM_SIDE}")
    if refs_present:
        problems += _check_makefile(root)
    record("T-PROV-COUNTS", not problems, {"groups": counts, "drm_side_sources": drm_side, "problems": problems})

    # Patched rows reproduce, and the whole selection matches a fresh selection from refs/.
    if refs_present:
        try:
            with tempfile.TemporaryDirectory(prefix="vendor-xe-verify-") as temporary:
                scratch = pathlib.Path(temporary) / "work"
                scratch.mkdir()
                fresh, _, log, _ = build_rows(root, scratch)
            fresh_by_path = {row["path"]: row for row in fresh}
            problems = [f"selection lacks {p}" for p in sorted(set(fresh_by_path) - set(by_path))]
            problems += [f"not in selection {p}" for p in sorted(set(by_path) - set(fresh_by_path))]
            problems += [f"{p}: {column} {by_path[p][column]!r} != {fresh_by_path[p][column]!r}"
                         for p in sorted(set(by_path) & set(fresh_by_path)) for column in COLUMNS
                         if by_path[p][column] != fresh_by_path[p][column]]
            patched = sum(1 for row in rows if row["patched"] != "-")
            record("T-PROV-REPRODUCE", not problems,
                   {"patches_applied": len(log), "patched_rows": patched, "problems": problems[:50]})
            notice_ok = (kext / "NOTICE").is_file() and (kext / "NOTICE").read_bytes() == build_notice(root, lock)
            wanted = build_licenses(root)
            texts_ok = set(_walk(licenses_dir)) == set(wanted) and all(
                (licenses_dir / name).read_bytes() == data for name, data in wanted.items())
            record("T-PROV-NOTICE", notice_ok and texts_ok, {"notice": notice_ok, "licenses": texts_ok})
        except (ValueError, RuntimeError, OSError) as error:
            record("T-PROV-REPRODUCE", False, {"error": str(error)})
    else:
        record("T-PROV-REPRODUCE", True, {"skipped": "refs/ not present; hashes checked against provenance only"})
    return results


def _check_makefile(root):
    """The 88 xe names equal Makefile xe-y + VF block minus the excluded objects."""
    text = (root / "refs" / LINUX / XE_DIR / "Makefile").read_text().replace("\\\n", " ")
    names = []
    for line in text.splitlines():
        if line.startswith("xe-y +="):
            names += re.findall(r"(?:^|\s)(xe_\w+)\.o\b", line)
    expected = sorted(set(names) - set(XE_MAKEFILE_EXCLUDED))
    problems = []
    if expected != sorted(XE_SOURCES):
        problems.append(f"Makefile xe-y minus exclusions differs: extra {sorted(set(expected) - set(XE_SOURCES))}, "
                        f"missing {sorted(set(XE_SOURCES) - set(expected))}")
    # xe-$(CONFIG_DRM_XE_DISPLAY) objects: display/ and display/ext/ (xe), i915-display/ and i915-soc/ (shared).
    display = {"display": set(), "i915-display": set(), "i915-soc": set()}
    for line in text.splitlines():
        if re.match(r"\s*xe-\$\(CONFIG_DRM_XE_DISPLAY\)\s*\+=", line):
            for directory, name in re.findall(r"(display(?:/ext)?|i915-display|i915-soc)/(\w+)\.o\b", line):
                key = "display" if directory.startswith("display") else directory
                display[key].add("ext/" + name if directory == "display/ext" else name)
    wanted = {"display": set(XE_DISPLAY_SOURCES), "i915-display": set(I915_DISPLAY_SOURCES) | set(I915_DISPLAY_OFF),
              "i915-soc": set(I915_SOC_SOURCES)}
    for key, names in display.items():
        if names != wanted[key]:
            problems.append(f"Makefile {key} objects differ: extra {sorted(names - wanted[key])}, "
                            f"missing {sorted(wanted[key] - names)}")
    return problems


def main(argv=None):
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument("command", choices=("populate", "verify"))
    parser.add_argument("--root", type=pathlib.Path, default=ROOT, help="repository root (default: this checkout)")
    args = parser.parse_args(argv)
    results = populate(args.root) if args.command == "populate" else verify(args.root)
    print(json.dumps(results, indent=2, sort_keys=True))
    return 0 if all(item["pass"] for item in results) else 1


if __name__ == "__main__":
    sys.exit(main())
