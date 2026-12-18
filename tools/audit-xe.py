#!/usr/bin/env python3
"""BigSurfXe link, KPI, shadow, Info.plist, ABI and evidence audits.

Offline only: reads the 25G241 KDK, the pinned MacKernelSDK and build outputs with
xcrun nm/otool/dwarfdump/clang and never loads, signs, installs or runs a kext.
Run with python3 -I. tools/build-xe.py loads it with runpy and calls
audit_candidate (T-KPI, T-ALLOW, T-SHADOW, T-PLIST, T-CLOSURE), audit_abi
(T-ABI, T-ABI-COVER, UUID) and audit_evidence (T-FORK-OBJ, T-FW, T-UAPI-ABI). Each returns a
list of {"check", "pass", "details"} and raises ValueError on a fatal input error
(missing or unpinned KDK file, malformed table).
"""
import argparse
import ast
from datetime import datetime, timezone
import hashlib
import json
import os
from pathlib import Path
import plistlib
import re
import runpy
import struct
import subprocess
import sys

ROOT = Path(__file__).resolve().parents[1]
XE = ROOT / 'kexts/BigSurfXe'
DEFAULT_KDK = ROOT / 'build/kdk-25G241-expanded/KDK.pkg/Payload'
DEFAULT_DEPS = ROOT / 'build/typecover-deps'
DEFAULT_ALLOW = XE / 'kpi-allow.txt'
DEFAULT_ABI = XE / 'tests/abi'
DEVELOPER_DIR = '/Applications/Xcode.app/Contents/Developer'
TARGET = 'macOS 26.7.1 25G241 RELEASE_X86_64'

# All profiles must declare the same OSBundleLibraries versions. See BOOT_KC_LIBRARIES below.
LIBRARIES = {
    'com.apple.iokit.IOPCIFamily': '2.9',
    'com.apple.kpi.bsd': '8.0.0',
    'com.apple.kpi.iokit': '8.0.0',
    'com.apple.kpi.libkern': '8.0.0',
    'com.apple.kpi.mach': '8.0.0',
    'com.apple.kpi.unsupported': '8.0.0',
}
PLUGINS = 'System/Library/Extensions/System.kext/PlugIns'
# KPI symbolsets: their undefined/indirect names are the exports, so nm -gj
# (not -gUj) lists them (tools/preflight-display.py:72-75).
SYMBOLSETS = {
    'com.apple.kpi.bsd': PLUGINS + '/BSDKernel.kext/BSDKernel',
    'com.apple.kpi.iokit': PLUGINS + '/IOKit.kext/IOKit',
    'com.apple.kpi.libkern': PLUGINS + '/Libkern.kext/Libkern',
    'com.apple.kpi.mach': PLUGINS + '/Mach.kext/Mach',
    'com.apple.kpi.unsupported': PLUGINS + '/Unsupported.kext/Unsupported',
}
# OpenCore links BigSurfXe in the Boot KC. Its kernel stub for a missing family
# provides symbols without vtables, so inheriting from a class such as
# IOGraphicsFamily's IOAccelerator can prevent injection during vtable patching.
BOOT_KC_LIBRARIES = frozenset(SYMBOLSETS) | {'com.apple.iokit.IOPCIFamily'}
# The target profile maps these families under uapi_libraries for the KDK export
# scan. A candidate must import none of their symbols.
NOT_IN_BOOT_KC = ('com.apple.iokit.IOGraphicsFamily',)
# Real family binaries export their defined globals (nm -gUj).
FAMILIES = {
    'com.apple.iokit.IOGraphicsFamily': 'System/Library/Extensions/IOGraphicsFamily.kext/IOGraphicsFamily',
    'com.apple.iokit.IOPCIFamily': 'System/Library/Extensions/IOPCIFamily.kext/Contents/MacOS/IOPCIFamily',
}
PRIVATE = 'com.apple.kpi.private'
KERNEL = 'System/Library/Kernels/kernel'
FORBIDDEN_UNDEFINED = {'_PE_current_console', '_PE_state'}
# kmod glue every kext defines (WTL shadow_check.py:19). libkmod.a
# definitions are added from the pinned MacKernelSDK at run time.
KMOD_GLUE = {'_kmod_info', '__realmain', '__antimain', '__kext_apple_cc', '__start', '__stop'}

INFO_ORDER = ['CFBundleDevelopmentRegion', 'CFBundleExecutable', 'CFBundleIdentifier',
              'CFBundleInfoDictionaryVersion', 'CFBundleName', 'CFBundlePackageType',
              'CFBundleShortVersionString', 'CFBundleVersion', 'OSBundleCompatibleVersion',
              'IOKitPersonalities', 'OSBundleLibraries', 'OSBundleRequired']
INFO_VALUES = {
    'CFBundleDevelopmentRegion': 'English', 'CFBundleExecutable': 'BigSurfXe',
    'CFBundleIdentifier': 'org.bigsurf.BigSurfXe', 'CFBundleInfoDictionaryVersion': '6.0',
    'CFBundleName': 'BigSurfXe', 'CFBundlePackageType': 'KEXT',
    'CFBundleShortVersionString': '0.1.0', 'CFBundleVersion': '0.1.0',
    'OSBundleCompatibleVersion': '0.1.0', 'OSBundleRequired': 'Root',
}
PERSONALITY = {'CFBundleIdentifier': 'org.bigsurf.BigSurfXe', 'IOClass': 'BigSurfXe',
               'IOMatchCategory': 'BigSurfXe', 'IOProviderClass': 'IOResources',
               'IOResourceMatch': 'IOKit'}
PCI_KEYS = {'IOPCIMatch', 'IOPCIPrimaryMatch', 'IOPCISecondaryMatch', 'IOPCIClassMatch'}
PCI_VALUES = {'IOPCIDevice'}

# T-FORK-OBJ checks compiled evidence for each fork edit. Rules with edit=None check the build as a whole.
FORK_OBJ = [
    # LinuxKPI's devm_ioremap_wc is an inline over devm_memremap/linuxkpi_devm_memremap
    # (linux/io.h:529-535), so the mapping call shows up under those names.
    {'id': 'stolen-no-ioremap', 'edit': 'E-STOLEN-2', 'object': 'xe_ttm_stolen_mgr.o',
     'kind': 'undefined-absent',
     'pattern': r'^_(_?ioremap|devm_ioremap|devm_memremap|linuxkpi_devm_memremap)'},
    # Linux 6.14 lists xe/lnl_gsc_104.bin. Require the GuC name too, so an empty
    # firmware table cannot pass the GSC exclusion check (#112).
    {'id': 'uc-fw-no-gsc', 'edit': 'E-FW-GSC', 'object': 'xe_uc_fw.o', 'kind': 'strings',
     'present': ['xe/lnl_guc_70.bin'], 'absent': ['xe/lnl_gsc']},
    # E-FLR-1 makes xe_driver_flr_disabled() constant true, so the FLR trigger path and
    # its message are dead code in xe_device.o; E-FLR-2 replaces the BIOS message.
    {'id': 'flr-trigger-gone', 'edit': 'E-FLR-1', 'object': 'xe_device.o', 'kind': 'strings',
     'present': [], 'absent': ['Triggering Driver-FLR']},
    {'id': 'flr-message', 'edit': 'E-FLR-2', 'object': 'xe_device.o', 'kind': 'strings',
     'present': ['BigSurf: driver FLR suppressed'], 'absent': ['BIOS Disabled Driver-FLR']},
    {'id': 'guc-pc-no-c6-enable', 'edit': 'E-PC-2', 'object': 'xe_guc_pc.o',
     'kind': 'no-call', 'symbol': '_xe_guc_pc_start', 'callee': '_xe_gt_idle_enable_c6'},
    {'id': 'no-aperture-helpers', 'edit': None, 'object': None,
     'kind': 'symbol-absent', 'symbol': '_aperture_remove_conflicting_pci_devices'},
    {'id': 'ggtt-reserve', 'edit': 'E-GGTT-1', 'object': 'xe_ggtt.o',
     'kind': 'undefined-present', 'symbol': '_bsxe_ggtt_reserve'},
    {'id': 'ggtt-assert', 'edit': 'E-GGTT-2', 'object': 'xe_ggtt.o',
     'kind': 'undefined-present', 'symbol': '_bsxe_ggtt_assert_reserved'},
    {'id': 'pci-drmn', 'edit': 'E-NMX-6', 'object': 'xe_pci.o',
     'kind': 'strings', 'present': ['drmn'], 'absent': []},
    {'id': 'pat-precheck', 'edit': 'E-PAT-1', 'object': 'xe_gt.o',
     'kind': 'undefined-present', 'symbol': '_bsxe_pat_precheck'},
    {'id': 'pat-verify', 'edit': 'E-PAT-1', 'object': 'xe_gt.o',
     'kind': 'undefined-present', 'symbol': '_bsxe_pat_verify'},
    {'id': 'device-gate', 'edit': 'G2', 'object': 'xe_device.o',
     'kind': 'undefined-present', 'symbol': '_bsxe_gate'},
    {'id': 'device-no-register', 'edit': 'E-DRM-1', 'object': 'xe_device.o',
     'kind': 'undefined-absent', 'pattern': r'^_drm_dev_register$'},
    # b1 stage-1 hang on the Surface (2026-11-04): NullMoth's kthread_add returns no struct thread, so the
    # LinuxKPI kthread_run macro (linux_kthread_setup_and_run(NULL, ...)) faults; the self-test port must use
    # kthread_add directly. No glue object may reference the LinuxKPI thread starter.
    {'id': 'selftest-no-kthread-run', 'edit': None, 'object': 'bsxe_port_kern.o',
     'kind': 'undefined-absent', 'pattern': r'^_linux_kthread_setup_and_run$'},
    {'id': 'device-flr-count', 'edit': 'E-FLR-3', 'object': 'xe_device.o',
     'kind': 'undefined-present', 'symbol': '_bsxe_flr_suppressed'},
    {'id': 'gt-idle-powergate', 'edit': 'E-PG-1', 'object': 'xe_gt_idle.o',
     'kind': 'undefined-present', 'symbol': '_bsxe_powergate_enabled'},
    # The shim mappers and LinuxKPI PCI attach/detach paths must call the checks
    # inside the named functions. An import elsewhere in the object is insufficient.
    {'id': 'map-phys-bar2-check', 'edit': 'E-SHIM-BAR2-MAP-1', 'object': 'nmx_vm.o',
     'kind': 'calls', 'symbol': '_nmx_xnu_map_phys', 'callee': '_bsxe_map_phys_check'},
    {'id': 'map-pages-bar2-check', 'edit': 'E-SHIM-BAR2-MAP-2', 'object': 'nmx_vm.o',
     'kind': 'calls', 'symbol': '_nmx_xnu_map_pages', 'callee': '_bsxe_map_phys_check'},
    {'id': 'pci-attach-devres-unwind', 'edit': 'E-LKPI-DEVRES-1', 'object': 'linux_pci.o',
     'kind': 'calls', 'symbol': '_linux_pci_attach_device', 'callee': '_bsxe_devres_unwind'},
    {'id': 'pci-detach-devres-unwind', 'edit': 'E-LKPI-DEVRES-2', 'object': 'linux_pci.o',
     'kind': 'calls', 'symbol': '_linux_pci_detach_device', 'callee': '_bsxe_devres_unwind'},
    # NullMoth's kthread_add returns no struct thread for the LinuxKPI kthread_run
    # starter. Check each input object so the display vblank worker's exception
    # cannot hide a second caller in the combined object.
    {'id': 'no-kthread-run-anywhere', 'edit': None, 'object': '*', 'kind': 'undefined-absent-objects',
     'pattern': r'^_linux_kthread_setup_and_run$', 'allow': ['drm_vblank_work.o', 'BigSurfXe_all.o']},
    # BigSurf supplies its own user client. NullMoth's nmx_xnu_uc_* helpers in
    # d0/d1 are devfs entry points, separate from NMXDRMUserClient (xnu/nmx_drmuc.cpp).
    {'id': 'no-nmx-drmuc', 'edit': None, 'object': None, 'kind': 'symbol-pattern-absent',
     'pattern': r'(?i)drmuc|NMXDRM'},
    # Both d2 and disp replace the vendored devfs glue with the BigSurf transport.
    {'id': 'uapi-devfs-d2-only', 'edit': None, 'object': 'bsxe_devfs.o', 'kind': 'object-profile',
     'present_in': ['d2']},
    {'id': 'nmx-devfs-d0-d1-only', 'edit': None, 'object': 'nmx_devfs.o', 'kind': 'object-profile',
     'present_in': ['d0', 'd1']},
    # bsxe_sx_uapi_register registers the DRM device in the stage body, outside xe probe.
    {'id': 'uapi-register-d2', 'edit': None, 'object': 'bsxe_stage_xe.o', 'kind': 'undefined-present',
     'symbol': '_drm_dev_register', 'profiles': ['d2']},
    {'id': 'crit-stats-d2', 'edit': 'E-D2-CRIT', 'object': 'nmx_kernel.o', 'kind': 'defined-present',
     'symbol': '_nmx_crit_stats', 'profiles': ['d2']},
    {'id': 'proc-records-d2', 'edit': 'E-D2-THREC', 'object': 'nmx_kernel.o', 'kind': 'defined-present',
     'symbol': '_nmx_proc_records', 'profiles': ['d2']},
    *[{'id': 'uapi-unit-d2-only.' + obj, 'edit': None, 'object': obj, 'kind': 'object-profile', 'present_in': ['d2']}
      for obj in ('UapiGate.o', 'OpenTable.o', 'UapiFilter.o', 'bsxe_uapi.o', 'bsxe_uapi_lkpi.o')],
    # The transport uses task references for identity, rejects 32-bit callers, restricts DEBUG_DUMP
    # to root and checks both the mapping and page ownership before granting access.
    *[{'id': 'uapi-devfs-imports.' + sym[1:], 'edit': None, 'object': 'bsxe_devfs.o', 'kind': 'undefined-present',
       'symbol': sym, 'profiles': ['d2']}
      for sym in ('_task_reference', '_task_deallocate', '_proc_is64bit', '_kauth_cred_issuser', '_bsxe_map_phys_check',
                  '_bsxe_page_owned', '_bsxe_uapi_commands_fill', '_devfs_make_node_clone', '_devfs_remove')],
    {'id': 'page-owned-d2', 'edit': 'E-D2-PAGEOWN', 'object': 'nmx_page.o', 'kind': 'defined-present',
     'symbol': '_bsxe_page_owned', 'profiles': ['d2']},
    {'id': 'cdev-ref-close-waits-d2', 'edit': 'E-D2-CDEV-REF', 'object': 'nmx_linux_cdev.o', 'kind': 'strings',
     'present': ['nmxcls'], 'absent': [], 'profiles': ['d2']},
    {'id': 'ttm-pages-live-d2', 'edit': 'E-D2-CNT-TTM', 'object': 'ttm_tt.o', 'kind': 'defined-present',
     'symbol': '_bsxe_ttm_pages_live', 'profiles': ['d2']},
    *[{'id': 'counter-d2.' + sym[1:], 'edit': edit, 'object': obj, 'kind': 'undefined-present', 'symbol': sym,
       'profiles': ['d2']}
      for edit, obj, sym in (
          ('E-D2-CNT-BO', 'xe_bo.o', '_bsxe_cnt_bo'), ('E-D2-CNT-VM', 'xe_vm.o', '_bsxe_cnt_vm'),
          ('E-D2-CNT-EXECQ', 'xe_exec_queue.o', '_bsxe_cnt_execq'),
          ('E-D2-CNT-DEV', 'xe_device.o', '_bsxe_cnt_xe_file'), ('E-D2-CNT-DEV', 'xe_device.o', '_bsxe_cnt_wedged'),
          ('E-D2-CNT-JOB', 'xe_sched_job.o', '_bsxe_cnt_job_submitted'),
          ('E-D2-CNT-GUC', 'xe_guc_submit.o', '_bsxe_cnt_job_done'),
          ('E-D2-CNT-GUC', 'xe_guc_submit.o', '_bsxe_cnt_job_timeout'),
          ('E-D2-CNT-GT', 'xe_gt.o', '_bsxe_cnt_gt_reset'),
          ('E-D2-CNT-SYNCOBJ', 'drm_syncobj.o', '_bsxe_cnt_syncobj'))],
    # Sandboxed callers reach the render node through an IOService adapter. It checks group
    # membership and ABI and uses the transport's gated open, ioctl and close entry points.
    # StageCore prepares the adapter when the userspace window opens.
    *[{'id': 'uapi-unit-d2-only.' + obj, 'edit': None, 'object': obj, 'kind': 'object-profile', 'present_in': ['d2']}
      for obj in ('DrmClientCore.o', 'BigSurfXeAccel.o')],
    *[{'id': 'accel-imports.' + sym[1:], 'edit': None, 'object': 'BigSurfXeAccel.o', 'kind': 'undefined-present',
       'symbol': sym, 'profiles': ['d2']}
      for sym in ('_nmx_xnu_uc_open', '_nmx_xnu_uc_ioctl', '_nmx_xnu_uc_close', '_kauth_cred_ismember_gid',
                  '_proc_is64bit', '__ZN9IOService10gMetaClassE')],
    {'id': 'accel-prepare-d2', 'edit': None, 'object': 'StageCore.o', 'kind': 'undefined-present',
     'symbol': '__ZN4bsxe16uapiAccelPrepareEv', 'profiles': ['d2']},
    {'id': 'no-accel-d0-d1', 'edit': None, 'object': '*', 'kind': 'undefined-absent-objects',
     'pattern': r'^__ZN(13IOAccelerator|12IOUserClient|4bsxe16uapiAccelPrepare)', 'allow': ['BigSurfXe_all.o'],
     'profiles': ['d0', 'd1']},
    # d0/d1 compile the vendored text: no object refers to a D2 hook (every E-D2-* line is under #if BSXE_UAPI).
    {'id': 'no-uapi-hooks-d0-d1', 'edit': None, 'object': '*', 'kind': 'undefined-absent-objects',
     'pattern': r'^_(bsxe_cnt_|bsxe_page_owned$|bsxe_ttm_pages_live$|bsxe_uapi_|nmx_crit_stats$|nmx_proc_records$)',
     'allow': ['BigSurfXe_all.o'], 'profiles': ['d0', 'd1']},
    # Only disp links xe display (#107). T-CONFIG-OFF and T-FORK check the stage-2 boot argument
    # and pre-check gate separately from these link checks (#47).
    {'id': 'display-linked-disp', 'edit': None, 'object': 'intel_display_driver.o', 'kind': 'defined-present',
     'symbol': '_intel_display_driver_probe', 'profiles': ['disp']},
    {'id': 'no-display-code', 'edit': None, 'object': None, 'kind': 'symbol-absent',
     'symbol': '_intel_display_driver_probe', 'profiles': ['d0', 'd1', 'd2'], 'except_profiles': ['disp']},
    # The KMS bridge calls intel_backlight directly (#107). Its entry points must link
    # in disp without registering a Linux backlight class device.
    *[{'id': 'backlight-entry-disp.' + sym[1:], 'edit': None, 'object': 'intel_backlight.o',
       'kind': 'defined-present', 'symbol': sym, 'profiles': ['disp']}
      for sym in ('_intel_backlight_setup', '_intel_backlight_set_acpi')],
    {'id': 'no-backlight-class-disp', 'edit': None, 'object': 'intel_backlight.o', 'kind': 'undefined-absent',
     'pattern': r'^_(linux_)?backlight_device_register$', 'profiles': ['disp']},
    {'id': 'iopoll-no-timevaladd', 'edit': 'E-LKPI-IOPOLL', 'object': '*', 'kind': 'undefined-absent-objects',
     'pattern': r'^_timevaladd$', 'allow': []},
]
STAGE_PROFILES = ('d0', 'd1', 'd2', 'disp')
# The disp profile extends d2 with xe display (#107). Listing d2 in either
# 'profiles' or 'present_in' includes disp. Use 'except_profiles' to skip
# an inherited 'profiles' rule, such as the ban on display probe imports.
PROFILE_BASE = {'disp': 'd2'}


def profile_matches(profile, names):
    """A rule listing `names` applies to `profile` itself or to the profile it extends."""
    return profile in names or PROFILE_BASE.get(profile) in names
FW_TABLE_SYMBOL = '_bsxe_fw_embedded'
FW_ENTRY = struct.Struct('<QQQ32s')   # {name, data, size, sha256[32]}


def check(name, ok, **details):
    return {'check': name, 'pass': bool(ok), 'details': details}


_DIGESTS = {}


def digest(path):
    path = Path(path)
    key = (str(path.resolve()), path.stat().st_mtime_ns, path.stat().st_size)
    if key not in _DIGESTS:
        hasher = hashlib.sha256()
        with path.open('rb') as stream:
            for block in iter(lambda: stream.read(1024 * 1024), b''):
                hasher.update(block)
        _DIGESTS[key] = hasher.hexdigest()
    return _DIGESTS[key]


def tool_env(env=None):
    env = dict(env if env is not None else os.environ)
    env.setdefault('DEVELOPER_DIR', DEVELOPER_DIR)
    env.pop('SDKROOT', None)
    return env


def run(argv, env, **kwargs):
    return subprocess.run([str(a) for a in argv], env=env, check=True, capture_output=True,
                          text=True, **kwargs).stdout


def pinned(kdk, profile, relative):
    """Return kdk/relative after checking it against the profile's SHA-256 pin."""
    expected = profile.get('kdk_files', {}).get(relative)
    if expected is None:
        raise ValueError('KDK file not pinned in target profile: ' + relative)
    path = Path(kdk) / relative
    if not path.is_file():
        raise ValueError('pinned KDK file missing: ' + str(path))
    if digest(path) != expected:
        raise ValueError('KDK file hash mismatch: ' + relative)
    return path


# ---------------------------------------------------------------- symbols

def nm_names(binary, flags, env):
    return set(run(['xcrun', 'nm', '-arch', 'x86_64', flags, binary], env).split())


def nm_table(binary, env):
    """Parse `nm -m`: {'defined': {name: scope}, 'undefined': set}.

    scope is 'external', 'private' (private external, including ld -r's
    "non-external (was a private external)") or 'local'."""
    defined, undefined = {}, set()
    for line in run(['xcrun', 'nm', '-arch', 'x86_64', '-m', binary], env).splitlines():
        line = line.strip()
        if not line or line.endswith(':'):
            continue
        name = line.split()[-1]
        if '(undefined)' in line:
            if '(dynamically looked up)' in line:
                name = line.split()[-4]
            undefined.add(name)
            continue
        if '(was a private external)' in line or ' private external ' in line:
            scope = 'private'
        elif ' non-external ' in line:
            scope = 'local'
        elif ' external ' in line:
            scope = 'external'
        else:
            continue
        defined[name] = scope
    return {'defined': defined, 'undefined': undefined}


def library_path(profile, library):
    """The KDK path of a library: the D3 `libraries` map, then `uapi_libraries` (NOT_IN_BOOT_KC, for T-BOOTKC)."""
    relative = profile.get('libraries', {}).get(library)
    if relative is None:
        relative = profile.get('uapi_libraries', {}).get(library)
    return relative


def library_exports(kdk, profile, library, env):
    relative = library_path(profile, library)
    if relative is None:
        raise ValueError('library not in target profile: ' + library)
    if library in SYMBOLSETS and relative != SYMBOLSETS[library]:
        raise ValueError('unexpected KPI symbolset path: ' + library)
    path = pinned(kdk, profile, relative)
    symbolset = relative.startswith(PLUGINS + '/')
    return nm_names(path, '-gj' if symbolset else '-gUj', env)


def shadow_sets(kdk, profile):
    """Every KPI symbolset any kext could bind to, plus the declared libraries.

    profile['shadow_sets'] pins them when present (proposed for X8); otherwise the
    whole System.kext/PlugIns tree is enumerated and reported as unpinned."""
    if 'shadow_sets' in profile:
        return dict(profile['shadow_sets']), True
    found = {}
    plugins = Path(kdk) / PLUGINS
    for kext in sorted(plugins.glob('*.kext')):
        binary = kext / kext.stem
        if binary.is_file():
            found[kext.stem] = PLUGINS + '/' + kext.name + '/' + kext.stem
    return found, False


def libkmod_symbols(deps, env):
    libkmod = Path(deps) / 'MacKernelSDK/Library/x86_64/libkmod.a'
    if not libkmod.is_file():
        return set(), None
    table = nm_table(libkmod, env)
    return {n for n, s in table['defined'].items() if s != 'local'}, libkmod


def load_allow(path):
    """kpi-allow.txt: symbol<TAB>library<TAB>reason; '#' comments; Mach-O names."""
    entries = {}
    for number, raw in enumerate(Path(path).read_text().splitlines(), 1):
        line = raw.rstrip('\n')
        if not line.strip() or line.lstrip().startswith('#'):
            continue
        fields = line.split('\t')
        if len(fields) != 3 or not all(f.strip() for f in fields):
            raise ValueError(f'{path}:{number}: expected symbol<TAB>library<TAB>reason')
        symbol, library, reason = (f.strip() for f in fields)
        if not symbol.startswith('_'):
            raise ValueError(f'{path}:{number}: symbol must be the Mach-O name: {symbol}')
        if library not in LIBRARIES:
            raise ValueError(f'{path}:{number}: library not declared by BigSurfXe: {library}')
        if symbol in entries:
            raise ValueError(f'{path}:{number}: duplicate entry {symbol}')
        entries[symbol] = {'library': library, 'reason': reason, 'line': number}
    return entries


# ---------------------------------------------------------------- versions

_STAGES = {'d': 1, 'a': 3, 'b': 5, 'f': 7, 'fc': 7, None: 9}


def kext_version(text):
    """OSKext version ordering key: MMMM[.mm[.rr]][(d|a|b|f|fc)nnn]."""
    match = re.fullmatch(r'(\d{1,4})(?:\.(\d{1,2}))?(?:\.(\d{1,2}))?(?:(fc|d|a|b|f)(\d{1,3}))?', text)
    if not match:
        raise ValueError('not an OSKext version: ' + text)
    major, minor, rev, stage, num = match.groups()
    return (int(major), int(minor or 0), int(rev or 0), _STAGES[stage], int(num or 0))


def bundle_info(kdk, relative):
    binary = Path(kdk) / relative
    for candidate in (binary.parent / 'Info.plist', binary.parent.parent / 'Info.plist'):
        if candidate.is_file():
            return plistlib.loads(candidate.read_bytes()), candidate
    raise ValueError('no Info.plist next to ' + relative)


# ---------------------------------------------------------------- Info.plist

def plist_problems(info):
    problems = []
    keys = list(info)
    if keys != INFO_ORDER:
        problems.append({'keys': keys, 'expected': INFO_ORDER})
    for key, value in INFO_VALUES.items():
        if info.get(key) != value:
            problems.append({'key': key, 'value': info.get(key), 'expected': value})
    personalities = info.get('IOKitPersonalities')
    if not isinstance(personalities, dict) or list(personalities) != ['BigSurfXe']:
        problems.append({'key': 'IOKitPersonalities', 'names': list(personalities or {}),
                         'expected': ['BigSurfXe']})
    elif personalities['BigSurfXe'] != PERSONALITY:
        problems.append({'key': 'IOKitPersonalities.BigSurfXe',
                         'value': personalities['BigSurfXe'], 'expected': PERSONALITY})
    if info.get('OSBundleLibraries') != LIBRARIES:
        problems.append({'key': 'OSBundleLibraries', 'value': info.get('OSBundleLibraries'),
                         'expected': LIBRARIES})

    def walk(node, where):
        if isinstance(node, dict):
            for key, value in node.items():
                if key in PCI_KEYS:
                    problems.append({'pci_key': where + key})
                walk(value, where + key + '.')
        elif isinstance(node, list):
            for index, value in enumerate(node):
                walk(value, f'{where}{index}.')
        elif isinstance(node, str) and node in PCI_VALUES:
            problems.append({'pci_value': where.rstrip('.'), 'value': node})
    walk(info, '')
    return problems


def audit_plist(bundle):
    plist = Path(bundle) / 'Contents/Info.plist'
    info = plistlib.loads(plist.read_bytes())
    problems = plist_problems(info)
    binary = Path(bundle) / 'Contents/MacOS' / str(info.get('CFBundleExecutable', ''))
    if not binary.is_file():
        problems.append({'missing_executable': str(binary)})
    return check('T-PLIST', not problems, plist=str(plist), sha256=digest(plist),
                 problems=problems), info, binary


# ---------------------------------------------------------------- candidate

def audit_candidate(bundle, all_object, kdk, profile, env, *, c_objects=None, objects=None,
                    allow_path=DEFAULT_ALLOW, deps=DEFAULT_DEPS):
    """T-PLIST, T-KPI, T-ALLOW, T-SHADOW, T-CLOSURE for one candidate bundle.

    all_object is the `ld -r` object (BigSurfXe_all.o) the final link consumed;
    c_objects lists the C translation units' objects (T-ALLOW); objects lists every
    object that went into all_object (T-CLOSURE, report only)."""
    env = tool_env(env)
    results = []
    plist_result, info, binary = audit_plist(bundle)
    results.append(plist_result)
    if not binary.is_file():
        raise ValueError('candidate executable missing: ' + str(binary))
    run(['xcrun', 'lipo', binary, '-verify_arch', 'x86_64'], env)

    declared = dict(info.get('OSBundleLibraries') or {})
    exports = {}
    for library in sorted(set(declared) | set(LIBRARIES)):
        if library in LIBRARIES:
            exports[library] = library_exports(kdk, profile, library, env)
    every_export = set().union(*exports.values()) if exports else set()
    declared_exports = set().union(*(exports[lib] for lib in declared if lib in exports)) \
        if declared else set()

    binary_table = nm_table(binary, env)
    unresolved = binary_table['undefined']
    missing = sorted(unresolved - declared_exports)
    forbidden = sorted(unresolved & FORBIDDEN_UNDEFINED)
    private_only = []
    sets, sets_pinned = shadow_sets(kdk, profile)
    private_rel = sets.get('Private')
    if private_rel and missing:
        private_path = Path(kdk) / private_rel
        if private_path.is_file():
            private = nm_names(private_path, '-gj', env)
            private_only = sorted(set(missing) & private)
    undeclared = sorted(set(declared) - set(LIBRARIES))
    results.append(check('T-KPI', not missing and not forbidden and not undeclared,
                         binary=str(binary), binary_sha256=digest(binary),
                         undefined=len(unresolved), exports_checked=len(declared_exports),
                         missing=missing, forbidden=forbidden, private_only=private_only,
                         undeclared_libraries=undeclared))

    # T-BOOTKC: every declared library is in the Boot KC and no import resolves to a family outside it.
    outside = sorted(set(declared) - BOOT_KC_LIBRARIES)
    foreign, unchecked = {}, []
    for library in NOT_IN_BOOT_KC:
        if library_path(profile, library) is None:
            unchecked.append(library)
            continue
        hits = sorted(unresolved & library_exports(kdk, profile, library, env))
        if hits:
            foreign[library] = hits
    results.append(check('T-BOOTKC', not outside and not foreign and not unchecked,
                         declared_outside_boot_kc=outside, imports_from_non_boot_kc=foreign,
                         unmapped_non_boot_kc=unchecked))

    allow = load_allow(allow_path)
    allow_problems = []
    for symbol, entry in sorted(allow.items()):
        if symbol not in exports.get(entry['library'], set()):
            allow_problems.append({'entry': symbol, 'library': entry['library'],
                                   'problem': 'not exported by the named library'})
    if c_objects is None:
        results.append(check('T-ALLOW', False, problem='C object list not supplied',
                             allow_entries=len(allow), entry_problems=allow_problems))
    else:
        from_c = {}
        for obj in c_objects:
            for name in nm_table(obj, env)['undefined'] & unresolved:
                from_c.setdefault(name, []).append(str(obj))
        unlisted = sorted(n for n in from_c if n not in allow)
        wrong_library = sorted(n for n in from_c if n in allow and n not in exports.get(
            allow[n]['library'], set()))
        results.append(check('T-ALLOW', not unlisted and not allow_problems,
                             c_objects=len(list(c_objects)), c_undefined=len(from_c),
                             unlisted={n: from_c[n][:3] for n in unlisted},
                             wrong_library=wrong_library, entry_problems=allow_problems,
                             unused_entries=sorted(set(allow) - set(from_c)),
                             allow_sha256=digest(allow_path)))

    # T-SHADOW: defined globals of the ld -r object, private externals included.
    shadow_exports = {}
    for name, relative in sets.items():
        path = Path(kdk) / relative
        if sets_pinned:
            path = pinned(kdk, {'kdk_files': profile.get('kdk_files', {})}, relative)
        for symbol in nm_names(path, '-gj', env):
            shadow_exports.setdefault(symbol, set()).add(name)
    for library, names in exports.items():
        for symbol in names:
            shadow_exports.setdefault(symbol, set()).add(library)
    kmod, libkmod = libkmod_symbols(deps, env)
    allowed = KMOD_GLUE | kmod
    combined = nm_table(all_object, env)
    globals_ = {n for n, s in combined['defined'].items() if s != 'local'}
    hits = sorted((globals_ & set(shadow_exports)) - allowed)
    final_globals = {n for n, s in binary_table['defined'].items() if s != 'local'}
    final_hits = sorted((final_globals & set(shadow_exports)) - allowed)
    kernel_overlap = []
    kernel_path = Path(kdk) / KERNEL
    if KERNEL in profile.get('kdk_files', {}) and kernel_path.is_file():
        kernel_globals = nm_names(pinned(kdk, profile, KERNEL), '-gUj', env)
        kernel_overlap = sorted((globals_ & kernel_globals) - set(shadow_exports) - allowed)
    results.append(check('T-SHADOW', not hits and not final_hits, object=str(all_object),
                         object_sha256=digest(all_object), defined_globals=len(globals_),
                         shadowed={n: sorted(shadow_exports[n]) for n in hits},
                         shadowed_in_binary={n: sorted(shadow_exports[n]) for n in final_hits},
                         shadow_sets=sorted(sets), shadow_sets_pinned=sets_pinned,
                         export_names=len(shadow_exports), kmod_allowed=sorted(allowed),
                         libkmod=str(libkmod) if libkmod else None,
                         kernel_only_overlap_info=kernel_overlap))

    # T-METACLASS: the final binary must define the OSMetaClass of the personality's
    # IOClass, so a build that dropped the service unit cannot pass.
    ioclasses = sorted({p.get('IOClass') for p in (info.get('IOKitPersonalities') or {}).values()
                        if isinstance(p, dict) and p.get('IOClass')})
    meta_missing = {}
    for name in ioclasses:
        need = [f'__ZN{len(name)}{name}9metaClassE', f'__ZN{len(name)}{name}10gMetaClassE']
        absent = [n for n in need if n not in binary_table['defined']]
        if absent:
            meta_missing[name] = absent
    results.append(check('T-METACLASS', bool(ioclasses) and not meta_missing, ioclasses=ioclasses,
                         missing=meta_missing))

    if objects is None:
        results.append(check('T-CLOSURE', True, report_only=True, problem='object list not supplied'))
    else:
        tables = {str(o): nm_table(o, env) for o in objects}
        referenced = set().union(*(t['undefined'] for t in tables.values())) if tables else set()
        unreferenced = sorted(o for o, t in tables.items()
                              if not ({n for n, s in t['defined'].items() if s != 'local'} & referenced))
        results.append(check('T-CLOSURE', True, report_only=True, objects=len(tables),
                             unreferenced=unreferenced))
    return results


# ---------------------------------------------------------------- derivation

def derive_kpi(kdk, deps, profile, env, *, allow_path=DEFAULT_ALLOW, display_profile=None):
    """Dry-run the export derivation: per library counts, version window, allow-list."""
    env = tool_env(env)
    record = {'target': TARGET, 'kdk': str(kdk), 'libraries': {}, 'checks': []}
    exports = {}
    for library, requested in sorted(LIBRARIES.items()):
        names = library_exports(kdk, profile, library, env)
        exports[library] = names
        relative = library_path(profile, library)
        info, plist = bundle_info(kdk, relative)
        version, compat = info.get('CFBundleVersion'), info.get('OSBundleCompatibleVersion')
        ok = (info.get('CFBundleIdentifier') == library and version and compat and
              kext_version(compat) <= kext_version(requested) <= kext_version(version))
        symbolset = library in SYMBOLSETS
        defined = nm_names(Path(kdk) / relative, '-gUj', env) if symbolset else names
        record['libraries'][library] = {
            'path': relative, 'sha256': digest(Path(kdk) / relative), 'kind':
            'symbolset' if symbolset else 'family', 'exports': len(names),
            'symbolset_defined': len(defined) if symbolset else None,
            'requested': requested, 'CFBundleVersion': version,
            'OSBundleCompatibleVersion': compat, 'info_plist': str(plist)}
        record['checks'].append(check('T-KPI-VERSION.' + library, ok, requested=requested,
                                      version=version, compatible=compat))
    union = set().union(*exports.values())
    record['declared_export_union'] = len(union)
    sets, sets_pinned = shadow_sets(kdk, profile)
    shadow = {}
    for name, relative in sets.items():
        shadow[name] = {'path': relative, 'sha256': digest(Path(kdk) / relative),
                        'exports': len(nm_names(Path(kdk) / relative, '-gj', env))}
    record['shadow_sets'] = shadow
    record['shadow_sets_pinned'] = sets_pinned
    all_shadow = set(union)
    for relative in (v['path'] for v in shadow.values()):
        all_shadow |= nm_names(Path(kdk) / relative, '-gj', env)
    record['shadow_export_union'] = len(all_shadow)
    if (Path(kdk) / KERNEL).is_file():
        record['kernel_defined_globals_info'] = len(nm_names(Path(kdk) / KERNEL, '-gUj', env))
    kmod, libkmod = libkmod_symbols(deps, env)
    record['libkmod'] = {'path': str(libkmod) if libkmod else None,
                         'sha256': digest(libkmod) if libkmod else None,
                         'defined_globals': sorted(kmod)}
    if display_profile:
        shared = {k: v for k, v in display_profile.get('kdk_files', {}).items()
                  if k in profile.get('kdk_files', {})}
        differ = sorted(k for k, v in shared.items() if profile['kdk_files'][k] != v)
        record['checks'].append(check('T-KPI-PROFILE-CROSS', not differ, shared=len(shared),
                                      differ=differ))
    allow = load_allow(allow_path)
    by_library = {}
    problems = []
    for symbol, entry in sorted(allow.items()):
        by_library[entry['library']] = by_library.get(entry['library'], 0) + 1
        if symbol not in exports[entry['library']]:
            others = sorted(lib for lib, names in exports.items() if symbol in names)
            problems.append({'entry': symbol, 'library': entry['library'], 'exported_by': others})
    record['allow'] = {'path': str(allow_path), 'sha256': digest(allow_path),
                       'entries': len(allow), 'by_library': by_library}
    record['checks'].append(check('T-ALLOW-ENTRIES', not problems, entries=len(allow),
                                  problems=problems))
    return record


def provisional_profile(kdk, files):
    """Hash KDK files into a profile-shaped dict for dry runs before X8's profile exists."""
    return {'schema': 1, 'target': TARGET, 'provisional': True,
            'kdk_files': {rel: digest(Path(kdk) / rel) for rel in sorted(files)
                          if (Path(kdk) / rel).is_file()},
            'libraries': {lib: SYMBOLSETS.get(lib) or FAMILIES[lib] for lib in LIBRARIES}}


# ---------------------------------------------------------------- ABI

def kernel_cxx_flags(sdk_headers, env):
    """Kext C++ flags (tools/test-display.py:96-107 with gnu++17, PLAN.md D26)."""
    isysroot = run(['xcrun', '--sdk', 'macosx', '--show-sdk-path'], env).strip()
    return ['-target', 'x86_64-apple-macos11.0', '-isysroot', isysroot,
            '-std=gnu++17', '-fno-rtti', '-mkernel', '-fapple-kext', '-mno-red-zone',
            '-mcmodel=kernel', '-mno-sse', '-mno-sse2', '-mno-mmx', '-msoft-float',
            '-fno-vectorize', '-fno-slp-vectorize', '-O2', '-fvisibility=hidden',
            '-fno-common', '-fno-exceptions', '-fno-builtin', '-fno-asynchronous-unwind-tables',
            '-fno-stack-protector', '-nostdlib', '-nostdinc', '-Wall', '-Wextra',
            '-Wno-unused-parameter', '-Wno-deprecated-declarations', '-Wno-deprecated-register',
            '-Wno-stdlibcxx-not-found', '-DKERNEL', '-D_KERNEL', '-I', str(sdk_headers)]


def member_pointers(assembly, prefix):
    """{name: encoded first word} for `_<prefix><name>:` data followed by .quad."""
    found = {}
    pattern = re.compile(r'^_' + re.escape(prefix) + r'(\w+):[^\n]*\n(?:\s*##[^\n]*\n)*\s*\.quad\s+(\S+)',
                         re.MULTILINE)
    for name, value in pattern.findall(assembly):
        found[name] = int(value) if re.fullmatch(r'\d+', value) else value
    return found


def ast_json(source, flags, env):
    out = run(['xcrun', 'clang++', *flags, '-fsyntax-only', '-Xclang', '-ast-dump=json', source], env)
    return json.loads(out)


def _walk_ast(root):
    """Yield (node, current_file, parent_record) in serialization order.

    The JSON dumper writes a location's "file" only when it changes, so the last
    seen "file" (outside "includedFrom") is the file of every later location."""
    state = {'file': None}

    def visit_loc(loc):
        if not isinstance(loc, dict):
            return
        for key in ('spellingLoc', 'expansionLoc'):
            if key in loc:
                visit_loc(loc[key])
        if 'file' in loc:
            state['file'] = loc['file']

    def visit(node, record):
        if not isinstance(node, dict):
            return
        if 'loc' in node:
            visit_loc(node['loc'])
        if 'range' in node:
            visit_loc(node['range'].get('begin'))
            begin_file = state['file']
            visit_loc(node['range'].get('end'))
        else:
            begin_file = state['file']
        yield node, begin_file, record
        child_record = record
        if node.get('kind') in ('CXXRecordDecl', 'ClassTemplateSpecializationDecl') and node.get('name'):
            child_record = (node['name'], begin_file)
        for child in node.get('inner', []):
            yield from visit(child, child_record)

    yield from visit(root, None)


def ast_methods(tree):
    """{decl id: {name, mangled, class, class_file, virtual, override, type, file}} for every CXXMethodDecl."""
    methods = {}
    for node, file, record in _walk_ast(tree):
        if node.get('kind') not in ('CXXMethodDecl', 'CXXDestructorDecl'):
            continue
        override = any(child.get('kind') in ('OverrideAttr', 'FinalAttr') for child in node.get('inner', []))
        virtual = bool(node.get('virtual')) or override
        mangled = node.get('mangledName', '')
        qual = node.get('type', {})
        methods[node['id']] = {'name': node.get('name'), 'virtual': virtual, 'override': override,
                               'destructor': node.get('kind') == 'CXXDestructorDecl',
                               'type': qual.get('desugaredQualType') or qual.get('qualType'),
                               'linkage': mangled[1:] if mangled.startswith('__') else mangled,
                               'class': record[0] if record else None,
                               'class_file': record[1] if record else None, 'file': file}
    return methods


def virtual_calls(tree, sdk_headers):
    """Linkage names of SDK-class virtual methods called from non-SDK code."""
    sdk = str(Path(sdk_headers).resolve())
    methods = ast_methods(tree)
    called = {}
    for node, file, _ in _walk_ast(tree):
        if node.get('kind') != 'CXXMemberCallExpr' or not file:
            continue
        if str(Path(file).resolve()).startswith(sdk):
            continue
        callee = next((c for c in node.get('inner', []) if c.get('kind') == 'MemberExpr'), None)
        if not callee:
            continue
        method = methods.get(callee.get('referencedMemberDecl'))
        if not method or not method['virtual'] or not method['class_file']:
            continue
        if not str(Path(method['class_file']).resolve()).startswith(sdk):
            continue
        called.setdefault(method['linkage'], {'class': method['class'], 'method': method['name'],
                                              'sites': 0})['sites'] += 1
    return called


def sdk_overrides(tree, sdk_headers):
    """SDK virtuals that non-SDK classes override, as {linkage: {class, method, overriders: [class]}}.

    The JSON AST does not link an override to the method it overrides, so an override `name(type)` with
    OverrideAttr in a non-SDK class is matched to every SDK virtual of the same name and (desugared) type declared
    in one of that class's ancestors (CXXRecordDecl bases, transitively); each of those linkages is reported
    (T-ABI-OVERRIDE wants at least one probed). Destructors (slots 0/1 of every
    vtable) and the OSDeclare*Structors getMetaClass (slot 7) are left out. An override matching no SDK virtual is
    an override of the kext's own interface and is not reported."""
    sdk = str(Path(sdk_headers).resolve())
    in_sdk = lambda f: bool(f) and str(Path(f).resolve()).startswith(sdk)
    methods = ast_methods(tree)
    bases = {}
    for node, _, _ in _walk_ast(tree):
        if node.get('kind') == 'CXXRecordDecl' and node.get('name') and node.get('bases'):
            bases.setdefault(node['name'], set()).update(
                b.get('type', {}).get('qualType', '').split('::')[-1].replace('class ', '').replace('struct ', '')
                for b in node['bases'])

    def ancestors(name):
        seen, todo = set(), list(bases.get(name, ()))
        while todo:
            base = todo.pop()
            if base not in seen:
                seen.add(base)
                todo.extend(bases.get(base, ()))
        return seen

    by_signature = {}
    for m in methods.values():
        if m['virtual'] and not m['destructor'] and in_sdk(m['class_file']):
            by_signature.setdefault((m['name'], m['type']), set()).add((m['linkage'], m['class']))
    found = {}
    for m in methods.values():
        # m['class'] is None for an out-of-line definition; its in-class declaration is the one counted
        if (not m['override'] or m['destructor'] or m['name'] == 'getMetaClass' or m['class'] is None
                or in_sdk(m['class_file'])):
            continue
        above = ancestors(m['class'])
        candidates = {(l, c) for l, c in by_signature.get((m['name'], m['type']), ()) if c in above}
        if not candidates:
            continue
        key = tuple(sorted(l for l, _ in candidates))
        row = found.setdefault(key, {'method': m['name'], 'type': m['type'],
                                     'sdk': sorted(f'{c}::{l}' for l, c in candidates), 'overriders': []})
        if m['class'] not in row['overriders']:
            row['overriders'].append(m['class'])
    return found


def vtable_entries(assembly, symbol):
    """Number of .quad words of the vtable labelled `symbol:` in clang -S output (None when absent)."""
    match = re.search(r'^' + re.escape(symbol) + r':[^\n]*\n((?:\s*(?:\.quad[^\n]*|##[^\n]*)?\n)*)', assembly,
                      re.MULTILINE)
    if not match:
        return None
    return sum(1 for line in match.group(1).splitlines() if line.strip().startswith('.quad'))


def symbol_span(binary, symbol, env):
    """Bytes from `symbol` to the next symbol of its section in the x86_64 slice (nm -n -m), or to the section's
    end when it is the last one there; None when the symbol is absent."""
    rows = []
    for line in run(['xcrun', 'nm', '-arch', 'x86_64', '-n', '-m', binary], env).splitlines():
        parts = line.split()
        if len(parts) < 3 or not re.fullmatch(r'[0-9a-f]{8,16}', parts[0]) or not parts[1].startswith('('):
            continue
        rows.append((int(parts[0], 16), parts[1], parts[-1]))
    for index, (address, section, name) in enumerate(rows):
        if name != symbol:
            continue
        for later, later_section, _ in rows[index + 1:]:
            if later > address and later_section == section:
                return later - address
            if later > address:
                break
        segment, _, sect = section.strip('()').partition(',')
        for seg, sec, addr, size, _ in MachO(binary).sections:
            if seg == segment and sec == sect and addr <= address < addr + size:
                return addr + size - address
        return None
    return None


def probe_constants(assembly, prefix):
    """{name: value} for `_<prefix><name>` data words: .quad initialisers and zero-filled (value 0) ones."""
    found = member_pointers(assembly, prefix)
    for name in re.findall(r'^\s*\.zerofill\s+[^,]+,[^,]+,_' + re.escape(prefix) + r'(\w+),', assembly, re.MULTILINE):
        found.setdefault(name, 0)
    return found


def dwarf_struct(dwarf, name, env):
    """(byte_size, {member: offset}) of struct `name` from DWARF (first definition with members)."""
    dump = run(['xcrun', 'dwarfdump', '--arch=x86_64', '--name=' + name, '--show-children', dwarf], env)
    for block in re.split(r'(?m)^(?=0x[0-9a-f]+: DW_TAG_)', dump):
        if not re.match(r'0x[0-9a-f]+: DW_TAG_(structure|class)_type', block):
            continue
        size = re.search(r'DW_AT_byte_size\s+\((0x[0-9a-f]+)\)', block)
        members = {}
        for member in re.split(r'(?m)^\s*0x[0-9a-f]+:\s+DW_TAG_', block):
            if not member.startswith('member'):
                continue
            mname = re.search(r'DW_AT_name\s+\("([^"]+)"\)', member)
            offset = re.search(r'DW_AT_data_member_location\s+\((0x[0-9a-f]+)\)', member)
            if mname and offset:
                members[mname.group(1)] = int(offset.group(1), 16)
        if size and members:
            return int(size.group(1), 16), members
    return None, {}


def probe_linkages(tree, prefix):
    """{entry: linkage} for `<prefix><entry>` VarDecls initialised with &Class::method."""
    methods = ast_methods(tree)
    result = {}
    for node, _, _ in _walk_ast(tree):
        if node.get('kind') != 'VarDecl' or not str(node.get('name', '')).startswith(prefix):
            continue
        stack = list(node.get('inner', []))
        while stack:
            child = stack.pop(0)
            ref = child.get('referencedDecl') if isinstance(child, dict) else None
            if ref and ref.get('id') in methods:
                result[node['name'][len(prefix):]] = methods[ref['id']]['linkage']
                break
            stack.extend(child.get('inner', []) if isinstance(child, dict) else [])
    return result


def dwarf_slots(dwarf, classes, env):
    """{class: {linkage: set(slot)}} from DW_AT_vtable_elem_location in DWARF."""
    found = {}
    for cls in sorted(classes):
        dump = run(['xcrun', 'dwarfdump', '--arch=x86_64', '--name=' + cls, '--show-children', dwarf], env)
        table = found.setdefault(cls, {})
        for block in re.split(r'(?m)^\s*0x[0-9a-f]+:\s+DW_TAG_', dump):
            if not block.startswith('subprogram'):
                continue
            slot = re.search(r'DW_AT_vtable_elem_location[^\n]*DW_OP_constu\s+(0x[0-9a-f]+|\d+)', block)
            linkage = re.search(r'DW_AT_linkage_name\s+\("([^"]+)"\)', block)
            if slot and linkage:
                table.setdefault(linkage.group(1), set()).add(int(slot.group(1), 0))
    return found


def dwarf_uuid(path, env):
    text = run(['xcrun', 'dwarfdump', '--uuid', path], env)
    match = re.search(r'UUID: ([0-9A-Fa-f-]+) \(x86_64\)', text)
    return match.group(1).upper() if match else None


def load_abi_table(abi_dir):
    table = json.loads((Path(abi_dir) / 'slots.json').read_text())
    if table.get('schema') != 1 or not isinstance(table.get('entries'), list):
        raise ValueError('slots.json: unsupported schema')
    names = [e['name'] for e in table['entries']]
    if len(names) != len(set(names)):
        raise ValueError('slots.json: duplicate entry names')
    for entry in table['entries']:
        if entry.get('dwarf') not in table.get('dwarf', {}):
            raise ValueError('slots.json: unknown dwarf key for ' + entry['name'])
    return table


def gpu_slots(path=ROOT / 'tools/test-display.py'):
    """GPU_SLOTS literal from tools/test-display.py, parsed with ast (never imported)."""
    tree = ast.parse(Path(path).read_text())
    for node in tree.body:
        if isinstance(node, ast.Assign) and any(getattr(t, 'id', None) == 'GPU_SLOTS' for t in node.targets):
            return ast.literal_eval(node.value)
    raise ValueError('GPU_SLOTS not found in ' + str(path))


def audit_abi(root, kdk, profile, env, sdk, *, flags=None, cxx_units=None, abi_dir=None,
              output=None, gpu_reference=ROOT / 'tools/test-display.py'):
    """T-ABI (probe slot == slots.json == KDK DWARF), UUID pairing, T-ABI-COVER.

    root is the kext source root (kexts/BigSurfXe); sdk is the MacKernelSDK
    directory (its Headers/ is on the include path); cxx_units are the kext's C++
    sources, compiled -fsyntax-only with the same flags for T-ABI-COVER."""
    env = tool_env(env)
    abi_dir = Path(abi_dir) if abi_dir else Path(root) / 'tests/abi'
    table = load_abi_table(abi_dir)
    headers = Path(sdk) / 'Headers'
    flags = list(flags) if flags is not None else kernel_cxx_flags(headers, env)
    probe = abi_dir / table.get('probe', 'AbiProbe.cpp')
    prefix = table.get('prefix', 'xe_slot_')
    results = []

    asm_text = run(['xcrun', 'clang++', *flags, '-S', probe, '-o', '-'], env)
    if output:
        Path(output).write_text(asm_text)
    encoded = member_pointers(asm_text, prefix)
    probe_tree = ast_json(probe, flags, env)
    linkages = probe_linkages(probe_tree, prefix)
    dwarfs = {key: pinned(kdk, profile, rel) for key, rel in table['dwarf'].items()}
    by_dwarf = {}
    for entry in table['entries']:
        by_dwarf.setdefault(entry['dwarf'], set()).add(entry['class'])
    observed = {key: dwarf_slots(dwarfs[key], classes, env) for key, classes in by_dwarf.items()}

    mismatches, rows = [], []
    for entry in table['entries']:
        value = encoded.get(entry['name'])
        compiler = (value - 1) // 8 if isinstance(value, int) and value % 8 == 1 else None
        release = sorted(observed[entry['dwarf']].get(entry['class'], {}).get(entry['linkage'], set()))
        probe_linkage = linkages.get(entry['name'])
        row = {'name': entry['name'], 'expected': entry['slot'], 'compiler': compiler,
               'member_pointer': value, 'dwarf': release, 'linkage': entry['linkage'],
               'probe_linkage': probe_linkage}
        rows.append(row)
        if compiler != entry['slot'] or release != [entry['slot']] or probe_linkage != entry['linkage']:
            mismatches.append(row)
    unlisted = sorted(set(encoded) - {e['name'] for e in table['entries']})
    results.append(check('T-ABI', not mismatches and not unlisted, probe=str(probe),
                         probe_sha256=digest(probe), table_sha256=digest(abi_dir / 'slots.json'),
                         entries=len(rows), mismatches=mismatches, probe_entries_not_in_table=unlisted))

    # T-ABI-VTABLE: a probe subclass's vtable, compiled from the pinned MacKernelSDK headers, has
    # exactly as many entries as the 25G241 superclass vtable (its symbol's span to the next symbol / 8).
    vrows, vbad = [], []
    for entry in table.get('vtables', []):
        name = entry['probe_class']
        compiled = vtable_entries(asm_text, f'__ZTV{len(name)}{name}')
        span = symbol_span(pinned(kdk, profile, entry['binary']), entry['symbol'], env)
        release = span // 8 if span is not None and span % 8 == 0 else None
        row = {'probe_class': name, 'superclass': entry['superclass'], 'symbol': entry['symbol'],
               'expected': entry['entries'], 'compiled': compiled, 'release': release, 'span_bytes': span}
        vrows.append(row)
        if compiled != entry['entries'] or release != entry['entries']:
            vbad.append(row)
    if table.get('vtables'):
        results.append(check('T-ABI-VTABLE', not vbad, vtables=vrows, mismatches=vbad))

    # T-ABI-STRUCT: offsetof/sizeof in the probe (xe_off_<struct>_<field>, _size) == table == KDK DWARF.
    offsets = probe_constants(asm_text, 'xe_off_')
    srows, sbad = [], []
    for entry in table.get('structs', []):
        size, members = dwarf_struct(dwarfs[entry['dwarf']], entry['struct'], env)
        for field, expected in [('_size', entry['size'])] + sorted(entry['fields'].items()):
            compiled = offsets.get(f"{entry['struct']}_{field}")
            release = size if field == '_size' else members.get(field)
            row = {'struct': entry['struct'], 'field': field, 'expected': expected, 'compiled': compiled,
                   'dwarf': release}
            srows.append(row)
            if compiled != expected or release != expected:
                sbad.append(row)
    if table.get('structs'):
        results.append(check('T-ABI-STRUCT', not sbad, fields=len(srows), mismatches=sbad))

    if gpu_reference and Path(gpu_reference).is_file():
        reference = gpu_slots(gpu_reference)
        shared = {e['gpu_slot']: e for e in table['entries'] if e.get('gpu_slot')}
        differ = {name: {'gpu': reference.get(name), 'xe': e['slot']}
                  for name, e in shared.items() if reference.get(name) != e['slot']}
        results.append(check('T-ABI-GPU-SHARED', not differ and bool(shared), shared=len(shared),
                             differ=differ, reference=str(gpu_reference)))

    for binary_rel, dwarf_rel in table.get('uuid_pairs', []):
        a = dwarf_uuid(pinned(kdk, profile, binary_rel), env)
        b = dwarf_uuid(pinned(kdk, profile, dwarf_rel), env)
        results.append(check('UUID.' + Path(binary_rel).name, bool(a) and a == b,
                             binary=binary_rel, binary_uuid=a, dwarf=dwarf_rel, dwarf_uuid=b))

    if not cxx_units:
        results.append(check('T-ABI-COVER', False, problem='no C++ units supplied'))
    else:
        known = {e['linkage'] for e in table['entries']}
        uncovered, per_unit = {}, {}
        overrides_uncovered, overrides_seen = {}, {}
        for unit in cxx_units:
            tree = ast_json(unit, flags, env)
            for key, row in sdk_overrides(tree, headers).items():
                overrides_seen.setdefault(key, row)
                if not set(key) & known:
                    entry = overrides_uncovered.setdefault(key, dict(row, units=[]))
                    entry['units'].append(str(unit))
            calls = virtual_calls(tree, headers)
            per_unit[str(unit)] = len(calls)
            for linkage, info in calls.items():
                if linkage not in known:
                    row = uncovered.setdefault(linkage, dict(info, units=[]))
                    row['units'].append(str(unit))
                    if info['class'] in table.get('forbidden_classes', {}):
                        row['forbidden'] = table['forbidden_classes'][info['class']]
        results.append(check('T-ABI-COVER', not uncovered, units=per_unit, uncovered=uncovered))
        # T-ABI-OVERRIDE: every SDK virtual a kext class overrides is probed too, since the override
        # sits in the slot the SDK header gives it.
        results.append(check('T-ABI-OVERRIDE', not overrides_uncovered, overrides=len(overrides_seen),
                             checked=sorted(r['sdk'][0] for r in overrides_seen.values()),
                             uncovered=list(overrides_uncovered.values())))
    return results


# ---------------------------------------------------------------- Mach-O

class MachO:
    """Minimal thin/fat x86_64 Mach-O reader: segments, sections, symtab."""

    def __init__(self, path):
        data = Path(path).read_bytes()
        magic = struct.unpack_from('>I', data, 0)[0]
        if magic in (0xCAFEBABE, 0xCAFEBABF):
            wide = magic == 0xCAFEBABF
            count = struct.unpack_from('>I', data, 4)[0]
            for index in range(count):
                if wide:
                    cpu, _, offset, size, _, _ = struct.unpack_from('>iiQQII', data, 8 + index * 32)
                else:
                    cpu, _, offset, size, _ = struct.unpack_from('>iiIII', data, 8 + index * 20)
                if cpu == 0x01000007:
                    data = data[offset:offset + size]
                    break
            else:
                raise ValueError('no x86_64 slice: ' + str(path))
        magic, cpu, _, filetype, ncmds, _, _, _ = struct.unpack_from('<IiiIIIII', data, 0)
        if magic != 0xFEEDFACF or cpu != 0x01000007:
            raise ValueError('not an x86_64 Mach-O: ' + str(path))
        self.data, self.filetype = data, filetype
        self.segments, self.sections, self.symbols, self.commands = [], [], {}, []
        offset = 32
        for _ in range(ncmds):
            cmd, size = struct.unpack_from('<II', data, offset)
            self.commands.append(cmd)
            if cmd == 0x19:
                name, vmaddr, vmsize, fileoff, filesize, _, _, nsects, _ = struct.unpack_from(
                    '<16sQQQQiiII', data, offset + 8)
                self.segments.append((name.rstrip(b'\0').decode(), vmaddr, vmsize, fileoff, filesize))
                for index in range(nsects):
                    sect, seg, addr, ssize, soff = struct.unpack_from(
                        '<16s16sQQI', data, offset + 72 + index * 80)
                    self.sections.append((seg.rstrip(b'\0').decode(), sect.rstrip(b'\0').decode(),
                                          addr, ssize, soff))
            elif cmd == 0x2:
                symoff, nsyms, stroff, _ = struct.unpack_from('<IIII', data, offset + 8)
                for index in range(nsyms):
                    strx, ntype, _, _, value = struct.unpack_from('<IBBHQ', data, symoff + index * 16)
                    if ntype & 0xe0 or (ntype & 0x0e) != 0x0e:   # stabs or not N_SECT
                        continue
                    end = data.index(b'\0', stroff + strx)
                    self.symbols[data[stroff + strx:end].decode()] = value
            offset += size

    def file_offset(self, vmaddr, length=1):
        for seg, sect, addr, size, off in self.sections:
            if addr <= vmaddr and vmaddr + length <= addr + size:
                if off == 0:
                    raise ValueError(f'address {vmaddr:#x} is in zero-fill {seg},{sect}')
                return off + (vmaddr - addr)
        raise ValueError(f'address {vmaddr:#x}+{length} not in any section')

    def read(self, vmaddr, length):
        start = self.file_offset(vmaddr, length)
        return self.data[start:start + length]

    def cstring(self, vmaddr):
        start = self.file_offset(vmaddr)
        return self.data[start:self.data.index(b'\0', start)].decode()


def load_firmware_lock(lock):
    lines = [l for l in Path(lock).read_text().splitlines() if l.strip() and not l.startswith('#')]
    header = lines[0].split('\t')
    need = {'name', 'size', 'sha256', 'path'}
    if not need <= set(header):
        raise ValueError('firmware.lock header lacks ' + ', '.join(sorted(need - set(header))))
    rows = [dict(zip(header, l.split('\t'))) for l in lines[1:]]
    for row in rows:
        if len(row) != len(header):
            raise ValueError('firmware.lock: malformed row')
    return rows


def firmware_table(binary):
    image = MachO(binary)
    if 0x80000034 in image.commands:
        raise ValueError('chained fixups present; T-FW reads classic -static kext pointers only')
    if FW_TABLE_SYMBOL not in image.symbols:
        raise ValueError(FW_TABLE_SYMBOL + ' not defined in ' + str(binary))
    address = image.symbols[FW_TABLE_SYMBOL]
    entries = []
    for index in range(64):
        name_ptr, data_ptr, size, sha = FW_ENTRY.unpack(image.read(address + index * FW_ENTRY.size,
                                                                    FW_ENTRY.size))
        if name_ptr == 0:
            if data_ptr or size or any(sha):
                raise ValueError('firmware table terminator is not all zero')
            return entries
        blob = image.read(data_ptr, size)
        entries.append({'name': image.cstring(name_ptr), 'size': size, 'table_sha256': sha.hex(),
                        'embedded_sha256': hashlib.sha256(blob).hexdigest()})
    raise ValueError('firmware table has no terminator within 64 entries')


def edit_ids(edits_py):
    """Edit ids of kexts/BigSurfXe/fork_edits.py, loaded as tools/fork-xe.py does
    (runpy with Edit/Cut supplied; both carry the id first)."""
    record = lambda *fields, **named: (named.get('id', fields[0] if fields else None),)
    try:
        data = runpy.run_path(str(edits_py), init_globals={'Edit': record, 'Cut': record})
    except Exception as error:   # data file written by another chunk: report, do not crash
        raise ValueError(f'cannot load {edits_py}: {error}') from error
    ids = set()
    for edit in data.get('EDITS', []):
        if isinstance(edit, dict):
            ids.add(edit.get('id'))
        elif hasattr(edit, 'id'):
            ids.add(edit.id)
        elif isinstance(edit, (tuple, list)) and edit:
            ids.add(edit[0])
    if not ids:
        raise ValueError('no EDITS ids in ' + str(edits_py))
    return ids


def find_objects(work):
    found = {}
    for path in sorted(Path(work).rglob('*.o')):
        found.setdefault(path.name, []).append(path)
    return found


def strings_of(path, env):
    return run(['xcrun', 'strings', '-a', path], env)


def build_stage_profile(work, default='d1'):
    """The stage profile of a finished build (its build.json), else `default` (build-config stage_profile_default)."""
    record = Path(work) / 'build.json'
    if record.is_file():
        try:
            return json.loads(record.read_text()).get('stage_profile') or default
        except (OSError, ValueError):
            return default
    return default


def audit_evidence(work, bundle, edits_py, lock, *, all_object=None, refs_root=ROOT / 'refs/linux-firmware',
                   env=None, rules=FORK_OBJ, stage_profile=None):
    """T-FORK-OBJ (object evidence for fork edits) and T-FW (embedded firmware).

    stage_profile: the build's profile (d0/d1/d2/disp); None reads <work>/build.json, else d1. Rules carrying
    'profiles' are evaluated only for those profiles (the others record them as skipped)."""
    env = tool_env(env)
    profile = stage_profile or build_stage_profile(work)
    if profile not in STAGE_PROFILES:
        raise ValueError(f'unknown stage profile {profile!r}')
    info = plistlib.loads((Path(bundle) / 'Contents/Info.plist').read_bytes())
    binary = Path(bundle) / 'Contents/MacOS' / info['CFBundleExecutable']
    objects = find_objects(work)
    known = edit_ids(edits_py) if edits_py else None
    tables = {}

    def table(path):
        if str(path) not in tables:
            tables[str(path)] = nm_table(path, env)
        return tables[str(path)]

    rows = []
    for rule in rules:
        row = {'id': rule['id'], 'edit': rule['edit'], 'kind': rule['kind']}
        if known is not None and rule['edit'] and rule['edit'] not in known:
            row.update(ok=False, problem='edit id not in fork_edits.py')
            rows.append(row)
            continue
        if 'profiles' in rule and (not profile_matches(profile, rule['profiles'])
                                   or profile in rule.get('except_profiles', ())):
            row.update(ok=True, skipped=f'profile {profile} (rule applies to {",".join(rule["profiles"])})')
            rows.append(row)
            continue
        if rule['kind'] == 'object-profile':
            matches = objects.get(rule['object'], [])
            want = 1 if profile_matches(profile, rule['present_in']) else 0
            row.update(ok=len(matches) == want, objects=[str(m) for m in matches], profile=profile,
                       want=want)
            rows.append(row)
            continue
        if rule['kind'] == 'undefined-absent-objects':
            paths = [p for name, found in sorted(objects.items()) if name not in rule.get('allow', ())
                     for p in found]
            bad = []
            for start in range(0, len(paths), 200):   # one nm per batch of objects
                chunk = paths[start:start + 200]
                current = str(chunk[0]) if len(chunk) == 1 else None
                for line in run(['xcrun', 'nm', '-arch', 'x86_64', '-u', *chunk], env).splitlines():
                    line = line.strip()
                    if not line:
                        continue
                    if line.endswith(':') and len(chunk) > 1:
                        current = line[:-1]
                        continue
                    if re.search(rule['pattern'], line.split()[-1]):
                        bad.append(f'{current}: {line.split()[-1]}')
            row.update(ok=bool(paths) and not bad, found=sorted(set(bad)), objects_checked=len(paths))
            rows.append(row)
            continue
        if rule['object']:
            matches = objects.get(rule['object'], [])
            if len(matches) != 1:
                row.update(ok=False, problem=f'{len(matches)} objects named {rule["object"]}')
                rows.append(row)
                continue
            targets = [matches[0]]
        else:
            targets = [binary] + ([Path(all_object)] if all_object else [])
        row['targets'] = [str(t) for t in targets]
        kind = rule['kind']
        if kind == 'undefined-present':
            ok = all(rule['symbol'] in table(t)['undefined'] for t in targets)
        elif kind == 'undefined-absent':
            bad = sorted(n for t in targets for n in table(t)['undefined'] if re.search(rule['pattern'], n))
            ok, row['found'] = not bad, bad
        elif kind == 'strings':
            text = ''.join(strings_of(t, env) for t in targets)
            missing = [w for w in rule['present'] if w not in text]
            found = [w for w in rule['absent'] if w in text]
            ok = not missing and not found
            row.update(missing=missing, found=found)
        elif kind == 'symbol-absent':
            bad = [str(t) for t in targets if rule['symbol'] in table(t)['undefined'] or
                   rule['symbol'] in table(t)['defined']]
            ok, row['found'] = not bad, bad
        elif kind == 'symbol-pattern-absent':
            bad = sorted({n for t in targets for n in set(table(t)['undefined']) | set(table(t)['defined'])
                          if re.search(rule['pattern'], n)})
            ok, row['found'] = not bad, bad
        elif kind == 'defined-present':
            ok = all(rule['symbol'] in table(t)['defined'] for t in targets)
        elif kind in ('no-call', 'calls'):
            # The callee's relocation inside the symbol's own disassembly; a call from
            # another function in the same object does not count either way.
            text = run(['xcrun', 'llvm-objdump', '--no-show-raw-insn', '-r',
                        '--disassemble-symbols=' + rule['symbol'], targets[0]], env)
            body = re.split(r'<' + re.escape(rule['symbol']) + r'>:\n', text, maxsplit=1)
            if len(body) != 2 or not body[1].strip():
                ok, row['problem'] = False, 'symbol not disassembled'
            else:
                referenced = re.search(r'\b' + re.escape(rule['callee']) + r'\b', body[1]) is not None
                ok = referenced if kind == 'calls' else not referenced
        else:
            raise ValueError('unknown T-FORK-OBJ rule kind ' + kind)
        row['ok'] = bool(ok)
        rows.append(row)
    results = [check('T-FORK-OBJ', all(r['ok'] for r in rows), rules=rows, stage_profile=profile,
                     edits_checked=sorted({r['edit'] for r in rows if r['edit'] and not r.get('skipped')}),
                     edits_py=str(edits_py) if edits_py else None)]
    if profile_matches(profile, ('d2',)):
        lkpi = objects.get(UAPI_ABI_OBJECT, [])
        if len(lkpi) != 1:
            results.append(check('T-UAPI-ABI', False, problem=f'{len(lkpi)} objects named {UAPI_ABI_OBJECT}'))
        else:
            try:
                results.append(audit_uapi_abi(lkpi[0], env=env))
            except (OSError, ValueError, KeyError, subprocess.CalledProcessError) as error:
                results.append(check('T-UAPI-ABI', False, object=str(lkpi[0]),
                                     problem=f'{type(error).__name__}: {error}'))
    else:
        results.append(check('T-UAPI-ABI', True, skipped=f'profile {profile} (the uAPI exists only in d2)'))

    lock_rows = load_firmware_lock(lock)
    problems = []
    try:
        embedded = firmware_table(binary)
    except ValueError as error:
        embedded = []
        problems.append({'problem': str(error)})
    by_name = {e['name']: e for e in embedded}
    for row in lock_rows:
        entry = by_name.get(row['name'])
        if not entry:
            problems.append({'name': row['name'], 'problem': 'not embedded'})
            continue
        if entry['size'] != int(row['size']) or entry['embedded_sha256'] != row['sha256'] \
                or entry['table_sha256'] != row['sha256']:
            problems.append({'name': row['name'], 'lock': row, 'embedded': entry})
        source = Path(refs_root) / row['path'] if refs_root else None
        if source and source.is_file() and digest(source) != row['sha256']:
            problems.append({'name': row['name'], 'problem': 'refs file hash differs', 'path': str(source)})
        entry['refs_checked'] = bool(source and source.is_file())
    extra = sorted(set(by_name) - {r['name'] for r in lock_rows})
    if extra:
        problems.append({'unlocked_entries': extra})
    results.append(check('T-FW', not problems and bool(lock_rows), lock=str(lock), lock_sha256=digest(lock),
                         embedded=embedded, problems=problems))
    return results


# ---------------------------------------------------------------- evidence

# ---------------------------------------------------------------- T-UAPI-ABI
#
# The kernel side of the uAPI ABI table is bsxe_uapi_abi_values[] in the d2 object bsxe_uapi_lkpi.o (compiled with
# the kernel include set: bsdcompat + drm-kmod uapi, -mkernel): entry 0 is the count, then one value per
# BSXE_UAPI_ABI_TABLE entry. The userland side is kexts/BigSurfXe/tests/uapi/abi_user.c compiled against the macOS
# SDK and userspace/BigSurfXe/include and run natively on the host architecture first (the table holds LP64 sizes and
# BSD command words, which the ABI probe shows equal on arm64 and x86_64, avoiding Rosetta AOT translation of newly built
# binaries on Apple Silicon). The userspace probe (userspace/BigSurfXe/tests/abi_probe.c) is run too, and every key it
# reports must carry the same value.
UAPI_ABI_OBJECT = 'bsxe_uapi_lkpi.o'
UAPI_ABI_SYMBOL = '_bsxe_uapi_abi_values'
UAPI_ABI_USER = XE / 'tests/uapi/abi_user.c'
UAPI_ABI_T1_PROBE = ROOT / 'userspace/BigSurfXe/tests/abi_probe.c'


def object_symbol_bytes(obj, symbol, length, env):
    """`length` bytes of a defined symbol's initial value in a Mach-O object (nm -m for its section and address,
    otool -X -s for the section bytes)."""
    seg_sect = address = None
    for line in run(['xcrun', 'nm', '-m', obj], env).splitlines():
        m = re.match(r'^([0-9a-f]+) \((\w+),(\w+)\) .* (\S+)$', line.strip())
        if m and m.group(4) == symbol:
            address, seg_sect = int(m.group(1), 16), (m.group(2), m.group(3))
            break
    if address is None:
        raise ValueError(f'{symbol} not defined in {obj}')
    data = {}
    for line in run(['xcrun', 'otool', '-X', '-s', *seg_sect, obj], env).splitlines():
        parts = line.split()
        if len(parts) < 2 or not re.fullmatch(r'[0-9a-f]+', parts[0]):
            continue
        base = int(parts[0], 16)
        for i, byte in enumerate(parts[1:]):
            data[base + i] = int(byte, 16)
    try:
        return bytes(data[address + i] for i in range(length))
    except KeyError:
        raise ValueError(f'{symbol}: section {seg_sect} shorter than {length} bytes') from None


def kernel_uapi_abi(obj, env):
    head = object_symbol_bytes(obj, UAPI_ABI_SYMBOL, 8, env)
    count = struct.unpack('<Q', head)[0]
    if not 0 < count < 4096:
        raise ValueError(f'{UAPI_ABI_SYMBOL} count {count}')
    raw = object_symbol_bytes(obj, UAPI_ABI_SYMBOL, 8 * (count + 1), env)
    return list(struct.unpack('<%dQ' % count, raw[8:]))


def run_userland_probe(source, workdir, env, arches=(None, 'x86_64')):
    """Compiles a probe printing one JSON line and runs it; the first architecture that builds and runs wins
    (None = the host's). Returns (arch, parsed JSON)."""
    problems = []
    for arch in arches:
        exe = Path(workdir) / (Path(source).stem + '-' + (arch or 'host'))
        argv = ['xcrun', 'clang', '-std=gnu11', '-Wall', '-Wextra', '-Werror', '-O0']
        argv += ['-arch', arch] if arch else []
        result = subprocess.run(argv + [str(source), '-o', str(exe)], env=env, capture_output=True, text=True)
        if result.returncode:
            problems.append(f'{arch or "host"}: compile: {result.stderr[-500:]}')
            continue
        prefix = ['arch', '-' + arch] if arch and arch != os.uname().machine else []
        result = subprocess.run(prefix + [str(exe)], env=env, capture_output=True, text=True)
        if result.returncode:
            problems.append(f'{arch or "host"}: run exit {result.returncode}: {result.stderr[-300:]}')
            continue
        return arch or os.uname().machine, json.loads(result.stdout)
    raise ValueError('; '.join(problems))


def audit_uapi_abi(obj, *, env=None, user_source=UAPI_ABI_USER, t1_probe=UAPI_ABI_T1_PROBE):
    """T-UAPI-ABI: the kernel's uAPI table (d2 object) equals the userland compile of the same list, and T1's
    probe agrees with it on every key it reports."""
    import tempfile
    env = tool_env(env)
    kernel = kernel_uapi_abi(obj, env)
    with tempfile.TemporaryDirectory(prefix='bsxe-uapi-abi-') as tmp:
        arch, user = run_userland_probe(user_source, tmp, env)
        probe_arch, probe = (None, None)
        if t1_probe and Path(t1_probe).is_file():
            probe_arch, probe = run_userland_probe(t1_probe, tmp, env)
    names = [e[0] for e in user['entries']]
    values = [e[1] for e in user['entries']]
    differ = [{'name': n, 'kernel': k, 'user': u} for n, k, u in zip(names, kernel, values) if k != u]
    t1_differ, t1_missing = [], []
    table = dict(zip(names, kernel))
    if probe is not None:
        for key, value in sorted({**probe.get('sizes', {}), **probe.get('cmds', {})}.items()):
            if key not in table:
                t1_missing.append(key)
            elif table[key] != value:
                t1_differ.append({'name': key, 'kernel': table[key], 't1': value})
    ok = (len(kernel) == len(values) == user['count'] and not differ and not t1_differ and not t1_missing)
    return check('T-UAPI-ABI', ok, object=str(obj), object_sha256=digest(obj), entries=len(kernel),
                 user_entries=len(values), user_arch=arch, differ=differ, t1_probe=str(t1_probe) if probe else None,
                 t1_arch=probe_arch, t1_keys=len(probe.get('sizes', {})) + len(probe.get('cmds', {})) if probe else 0,
                 t1_differ=t1_differ, t1_missing=t1_missing)


def evidence_record(kind, results, inputs, extra=None):
    """Evidence format: one JSON object per audit run.

    schema 1; tool + tool_sha256; kind (derive|candidate|abi|evidence); created (UTC);
    target; inputs {path: sha256}; checks [{check, pass, details}]; pass (all checks);
    hardware_qualified and installation_performed are always false (offline audit)."""
    record = {
        'schema': 1, 'tool': 'tools/audit-xe.py', 'tool_sha256': digest(Path(__file__)),
        'kind': kind, 'created': datetime.now(timezone.utc).strftime('%Y-%m-%dT%H:%M:%SZ'),
        'target': TARGET,
        'inputs': {str(p): digest(p) for p in inputs if p and Path(p).is_file()},
        'checks': results, 'pass': all(r['pass'] for r in results),
        'hardware_qualified': False, 'installation_performed': False,
    }
    if extra:
        record.update(extra)
    return record


def write_new(path, record):
    path = Path(path)
    if path.exists():
        raise ValueError('refusing to overwrite ' + str(path))
    path.parent.mkdir(parents=True, exist_ok=True)
    path.write_text(json.dumps(record, indent=2, sort_keys=False) + '\n')


def load_profile(path, kdk):
    if path:
        return json.loads(Path(path).read_text()), str(path)
    candidate = XE / 'target-profile.json'
    if candidate.is_file():
        return json.loads(candidate.read_text()), str(candidate)
    files = set(SYMBOLSETS.values()) | set(FAMILIES.values()) | {
        KERNEL, 'System/Library/Kernels/kernel.dSYM/Contents/Resources/DWARF/kernel',
        'System/Library/Extensions/IOPCIFamily.kext.dSYM/Contents/Resources/DWARF/IOPCIFamily',
        'System/Library/Extensions/IOGraphicsFamily.kext.dSYM/Contents/Resources/DWARF/IOGraphicsFamily'}
    return provisional_profile(kdk, files), 'provisional (hashed now; X8 target-profile.json absent)'


def main():
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument('--kdk', type=Path, default=DEFAULT_KDK)
    parser.add_argument('--deps', type=Path, default=DEFAULT_DEPS)
    parser.add_argument('--profile', type=Path)
    parser.add_argument('--output', type=Path, help='write the evidence record to this new file')
    sub = parser.add_subparsers(dest='command', required=True)
    sub.add_parser('derive', help='dry-run KPI export derivation and allow-list validation')
    cand = sub.add_parser('candidate', help='T-PLIST/T-KPI/T-ALLOW/T-SHADOW/T-CLOSURE')
    cand.add_argument('--bundle', type=Path, required=True)
    cand.add_argument('--all-object', type=Path, required=True)
    cand.add_argument('--c-objects', type=Path, help='file listing C objects, one per line')
    cand.add_argument('--objects', type=Path, help='file listing all objects, one per line')
    abi = sub.add_parser('abi', help='T-ABI/UUID/T-ABI-COVER')
    abi.add_argument('--root', type=Path, default=XE)
    abi.add_argument('--cxx-unit', type=Path, action='append', default=[])
    evid = sub.add_parser('evidence', help='T-FORK-OBJ/T-FW')
    evid.add_argument('--work', type=Path, required=True)
    evid.add_argument('--bundle', type=Path, required=True)
    evid.add_argument('--edits', type=Path, default=XE / 'fork_edits.py')
    evid.add_argument('--lock', type=Path, default=XE / 'firmware/firmware.lock')
    evid.add_argument('--all-object', type=Path)
    evid.add_argument('--stage-profile', choices=STAGE_PROFILES,
                      help='the build\'s stage profile (default: <work>/build.json, else d1)')
    args = parser.parse_args()
    env = tool_env()
    try:
        profile, profile_source = load_profile(args.profile, args.kdk)
        extra = {'profile': profile_source}
        if args.command == 'derive':
            display = ROOT / 'drivers/Display/target-profile.json'
            record = derive_kpi(args.kdk, args.deps, profile, env,
                                display_profile=json.loads(display.read_text()) if display.is_file() else None)
            results = record.pop('checks')
            extra['derivation'] = record
            inputs = [DEFAULT_ALLOW]
        elif args.command == 'candidate':
            listing = lambda p: [Path(l) for l in p.read_text().split()] if p else None
            results = audit_candidate(args.bundle, args.all_object, args.kdk, profile, env,
                                      c_objects=listing(args.c_objects), objects=listing(args.objects),
                                      deps=args.deps)
            inputs = [args.all_object, DEFAULT_ALLOW]
        elif args.command == 'abi':
            results = audit_abi(args.root, args.kdk, profile, env, args.deps / 'MacKernelSDK',
                                cxx_units=args.cxx_unit)
            inputs = [args.root / 'tests/abi/slots.json', args.root / 'tests/abi/AbiProbe.cpp', *args.cxx_unit]
        else:
            results = audit_evidence(args.work, args.bundle, args.edits if args.edits.is_file() else None,
                                     args.lock, all_object=args.all_object, env=env,
                                     stage_profile=args.stage_profile)
            inputs = [args.lock, args.edits]
        record = evidence_record(args.command, results, inputs, extra)
        if args.output:
            write_new(args.output, record)
    except (OSError, ValueError, KeyError, subprocess.CalledProcessError) as error:
        detail = getattr(error, 'stderr', None)
        parser.exit(2, f'{error}\n{detail or ""}')
    print(json.dumps(record, indent=2))
    return 0 if record['pass'] else 1


if __name__ == '__main__':
    sys.exit(main())
