"""Tests for tools/fork-xe.py and the BigSurfXe edit table. Run: python3 -I tools/tests/test_fork_xe.py

Synthetic fixtures are built in temporary directories. The table tests read refs/ (and, once vendored,
kexts/BigSurfXe/vendor and shim) as data only; nothing from them is imported or run.
"""

import importlib.util
import json
import os
import re
import shutil
import stat
import subprocess
import sys
import tempfile
import textwrap
import unittest
from pathlib import Path

ROOT = Path(__file__).resolve().parents[2]
TOOL = ROOT / 'tools/fork-xe.py'
EDITS = ROOT / 'kexts/BigSurfXe/fork_edits.py'
REFS = ROOT / 'refs'
KEXT = ROOT / 'kexts/BigSurfXe'

spec = importlib.util.spec_from_file_location('fork_xe', TOOL)
fx = importlib.util.module_from_spec(spec)
spec.loader.exec_module(fx)

# PLAN.md section 5: 18 BigSurf (5.1) plus E-STOLEN-3 (REVIEW-1 R3-F3), 10 NullMoth (5.2), 4 NullMoth-Xe (5.3) plus the coordinator's E-NMX-41 and
# E-NMX-27U/E-NMX-27R (REVIEW-1 R3-F5),
# 1 shim cut (5.4) plus the coordinator's E-NM-ACPI (addendum A31) and A39's E-LKPI-DEVRES-0/1/2 and E-SHIM-BAR2-MAP-1/2,
# A51's E-NMX-TQEXIT/E-NMX-DETACH-B/-P and X11R3's E-NMX-TQBUSY (A50/A51) and E-NMX-RCUPR (A47),
# and Lane D D2 K0's E-D2-CRIT/E-D2-THREC (profile d2 only, #if BSXE_UAPI),
# and K2's 15 (section 5.2 transport and 5.4 uAPI limits and E-D2-CNT-* counters; d2 only, #if BSXE_UAPI),
# and A57's kobject parent reference, sysfs oid reset and devres unwind entry log (#97 stage 6 panic),
# and HW2-WC-HANG's E-NMX-ZERO-FLUSH (pool page zeroing writes a non-write-back page out of the cache, #98),
# and XE-LOG-ROUTING's E-LKPI-KMSG-DEV/-PR (LinuxKPI notice-and-above messages also reach the kext log ring, #98)
# and E-NMX-KMSG-PV (NullMoth's device_printf expands %pV through glue/xe/bsxe_printf.c, #98)
# and HW6-CRIT's E-NMX-SRCU-NOPIN (an SRCU reader is not an interrupts-off critical section, #98)
# and HW-MALLOC-DEFERRED's E-D2-CNT-SA-H/E-D2-CNT-SA (suballocs and suballoc-fences counters, d2 only, #98),
# and E-NMX-FICTITIOUS (user-page pin unwind, #99); K2's E-D2-USERPTR (OD9) is gone: D3 WindowServer binds userptrs.
D2_K2_SHIM_IDS = ['E-D2-CDEV-REF', 'E-D2-NODEMODE', 'E-D2-PAGEOWN']
D2_K2_XE_IDS = ['E-D2-BINDFLAGS', 'E-D2-VMFLAGS', 'E-D2-CNT-VM', 'E-D2-CNT-BO', 'E-D2-CNT-EXECQ',
                'E-D2-CNT-DEV', 'E-D2-CNT-JOB', 'E-D2-CNT-GUC', 'E-D2-CNT-GT', 'E-D2-TDR']
D2_K2_DRM_IDS = ['E-D2-CNT-SYNCOBJ', 'E-D2-CNT-TTM']
SA_HEADER = 'vendor/drm-kmod/include/drm/drm_suballoc.h'
SA_PATHS = {'E-D2-CNT-SA-H': SA_HEADER, 'E-D2-CNT-SA': 'vendor/drm-kmod/drivers/gpu/drm/drm_suballoc.c'}
A57_PATHS = {
    'E-LKPI-KOBJ-REF': 'vendor/freebsd-src/sys/compat/linuxkpi/common/src/linux_kobject.c',
    'E-LKPI-SYSFS-OID': 'vendor/freebsd-src/sys/compat/linuxkpi/common/include/linux/sysfs.h',
    'E-LKPI-UNWIND-LOG': 'shim/nullmoth/override/src/linux_devres.c',
}
A57_IDS = list(A57_PATHS)
ZERO_FLUSH_PATH = 'shim/nullmoth/bsdcompat/src/nmx_page.c'
# #107 xe display S0b: LinuxKPI headers whose first user is the display code (applied in every profile).
DISPLAY_LKPI_PATHS = {'E-LKPI-IOSYS': 'vendor/freebsd-src/sys/compat/linuxkpi/common/include/linux/iosys-map.h',
                      'E-LKPI-IOPOLL': 'vendor/freebsd-src/sys/compat/linuxkpi/common/include/linux/iopoll.h',
                      # #974 timestamps originate in the shared DRM core.
                      'E-DISP-VBL-CAPTURE-DRM': 'vendor/drm-kmod/drivers/gpu/drm/drm_vblank.c',
                      'E-DISP-VBL-CAPTURE-STATE': 'vendor/drm-kmod/include/drm/drm_vblank.h',
                      'E-DISP-VBL-CAPTURE-CRTC': 'vendor/drm-kmod/include/drm/drm_crtc.h',
                      'E-DISP-VBL-CAPTURE-HELPER': 'vendor/drm-kmod/include/drm/drm_modeset_helper_vtables.h',
                      'E-DISP-VBL-CAPTURE-INTEL': 'vendor/drm-kmod/drivers/gpu/drm/i915/display/intel_vblank.c',
                      'E-DISP-VBL-CAPTURE-INTEL-H': 'vendor/drm-kmod/drivers/gpu/drm/i915/display/intel_vblank.h',
                      # i915 display, compiled in profile disp only
                      'E-DISP-EVADE': 'vendor/drm-kmod/drivers/gpu/drm/i915/display/intel_crtc.c',
                      'E-DISP-PARAMS': 'vendor/drm-kmod/drivers/gpu/drm/i915/display/intel_display_params.h',
                      # #839 VRR7: the bridge's floor, the push counter and upstream's display-20 VRR fixes
                      **{i: 'vendor/drm-kmod/drivers/gpu/drm/i915/display/intel_vrr.c' for i in ('E-DISP-VRR-FLOOR', 'E-DISP-VRR-PUSH', 'E-DISP-VRR-ADL',
                                                 'E-DISP-VRR-CTL', 'E-DISP-VRR-ASSDP', 'E-DISP-VRR-JOINER')},
                      'E-DISP-VRR-ASSDP-REG': 'vendor/drm-kmod/drivers/gpu/drm/i915/display/intel_vrr_regs.h',
                      'E-DISP-BLKIND-PWM': 'vendor/drm-kmod/drivers/gpu/drm/i915/display/intel_backlight.c',
                      'E-DISP-BLKIND-AUX': 'vendor/drm-kmod/drivers/gpu/drm/i915/display/intel_dp_aux_backlight.c',
                      'E-DISP-DC6-ALLOWED': 'vendor/drm-kmod/drivers/gpu/drm/i915/display/intel_display_power_well.c',
                      'E-DISP-STEP': 'vendor/linux-6.14/drivers/gpu/drm/xe/display/xe_display.c',
                      'E-DISP-COMMIT': 'vendor/drm-kmod/drivers/gpu/drm/i915/display/intel_display.c',
                      'E-KMS-MARK': 'vendor/drm-kmod/drivers/gpu/drm/i915/display/intel_display.c',
                      'E-KMS-TAIL': 'vendor/drm-kmod/drivers/gpu/drm/i915/display/intel_display.c',
                      'E-DISP-DSBPOOL': 'vendor/drm-kmod/drivers/gpu/drm/i915/display/intel_dsb.c',
                      'E-DISP-DSBPOOL-FREE': 'vendor/drm-kmod/drivers/gpu/drm/i915/display/intel_crtc.c',
                      'E-DISP-LRR': 'vendor/drm-kmod/drivers/gpu/drm/i915/display/intel_panel.c',
                      'E-KMS-EXTRA-MODES': 'vendor/drm-kmod/drivers/gpu/drm/i915/display/intel_dp.c',
                      'E-DISP-VSC-RANGE': 'vendor/drm-kmod/drivers/gpu/drm/i915/display/intel_dp.c',
                      'E-DISP-FASTSET': 'vendor/drm-kmod/drivers/gpu/drm/i915/display/intel_display.c',
                      'E-DISP-FECRETRY': 'vendor/drm-kmod/drivers/gpu/drm/i915/display/intel_ddi.c',
                      'E-DISP-LTCLEAR': 'vendor/drm-kmod/drivers/gpu/drm/i915/display/intel_dp_link_training.c',
                      'E-DISP-HPDBLOCK-CORE': 'vendor/drm-kmod/drivers/gpu/drm/i915/display/intel_display_core.h',
                      'E-DISP-HPDBLOCK': 'vendor/drm-kmod/drivers/gpu/drm/i915/display/intel_hotplug.c',
                      'E-DISP-HPDBLOCK-H': 'vendor/drm-kmod/drivers/gpu/drm/i915/display/intel_hotplug.h',
                      'E-DISP-HPDSTAMP-CORE': 'vendor/drm-kmod/drivers/gpu/drm/i915/display/intel_display_core.h',
                      'E-DISP-HPDSTAMP': 'vendor/drm-kmod/drivers/gpu/drm/i915/display/intel_hotplug.c',
                      'E-DISP-HPDBLOCK-LT': 'vendor/drm-kmod/drivers/gpu/drm/i915/display/intel_dp_link_training.c',
                      'E-DISP-LUTLOADED': 'vendor/drm-kmod/drivers/gpu/drm/i915/display/intel_color.c',
                      'E-DISP-DRRS-COUNT': 'vendor/drm-kmod/drivers/gpu/drm/i915/display/intel_drrs.c'}
KMSG_PATHS = {
    'E-LKPI-KMSG-DEV': 'vendor/freebsd-src/sys/compat/linuxkpi/common/include/linux/device.h',
    'E-LKPI-KMSG-PR': 'vendor/freebsd-src/sys/compat/linuxkpi/common/include/linux/kernel.h',
    'E-NMX-KMSG-PV': 'shim/nullmoth/bsdcompat/src/nmx_bus.c',
}
# file of each K2 id (one id per file)
D2_K2_PATHS = {
    'E-D2-CDEV-REF': 'shim/nullmoth/override/src/nmx_linux_cdev.c',
    'E-D2-NODEMODE': 'shim/nullmoth/override/src/nmx_drm_os.c',
    'E-D2-PAGEOWN': 'shim/nullmoth/bsdcompat/src/nmx_page.c',
    'E-D2-BINDFLAGS': 'vendor/linux-6.14/drivers/gpu/drm/xe/xe_vm.c',
    'E-D2-VMFLAGS': 'vendor/linux-6.14/drivers/gpu/drm/xe/xe_vm.c',
    'E-D2-CNT-VM': 'vendor/linux-6.14/drivers/gpu/drm/xe/xe_vm.c',
    'E-D2-CNT-BO': 'vendor/linux-6.14/drivers/gpu/drm/xe/xe_bo.c',
    'E-D2-CNT-EXECQ': 'vendor/linux-6.14/drivers/gpu/drm/xe/xe_exec_queue.c',
    'E-D2-CNT-DEV': 'vendor/linux-6.14/drivers/gpu/drm/xe/xe_device.c',
    'E-D2-CNT-JOB': 'vendor/linux-6.14/drivers/gpu/drm/xe/xe_sched_job.c',
    'E-D2-CNT-GUC': 'vendor/linux-6.14/drivers/gpu/drm/xe/xe_guc_submit.c',
    'E-D2-CNT-GT': 'vendor/linux-6.14/drivers/gpu/drm/xe/xe_gt.c',
    'E-D2-TDR': 'vendor/linux-6.14/drivers/gpu/drm/xe/xe_guc_submit.c',
    'E-D2-CNT-SYNCOBJ': 'vendor/drm-kmod/drivers/gpu/drm/drm_syncobj.c',
    'E-D2-CNT-TTM': 'vendor/drm-kmod/drivers/gpu/drm/ttm/ttm_tt.c',
    # the one-line BSXE_D2_ONLY form in a drm unit (drm_suballoc.h defines the macro there, test_d2_sa_header)
    'E-D2-CNT-SA': SA_PATHS['E-D2-CNT-SA'],
}
# #100 panic 2026-11-13: the shim's own spin locks are taken with interrupts off (one id per file)
SPINIRQ_PATHS = {'E-NMX-SPINIRQ-THR': 'shim/nullmoth/bsdcompat/src/nmx_kernel.c',
                 'E-NMX-SPINIRQ-BIG': 'shim/nullmoth/bsdcompat/src/nmx_malloc.c',
                 'E-NMX-SPINIRQ-PG': 'shim/nullmoth/bsdcompat/src/nmx_page.c',
                 'E-NMX-SPINIRQ-CC': 'shim/nullmoth/bsdcompat/src/nmx_task.c',
                 'E-NMX-SPINIRQ-SQ': 'shim/nullmoth/bsdcompat/src/nmx_sleep.c'}
# #676 ownership instruments: the page accounting in the shim, its uses in xe and TTM's pool
OWN_PATHS = {'E-NMX-OWN-PAGE': 'shim/nullmoth/bsdcompat/include/vm/vm_page.h',
             'E-LKPI-LIST-SORT': 'shim/nullmoth/override/src/linux_compat.c',
             'E-NMX-OWN': 'shim/nullmoth/bsdcompat/src/nmx_page.c',
             'E-TTM-OWN': 'vendor/drm-kmod/drivers/gpu/drm/ttm/ttm_pool.c',
             # #1066 TTM's pool capped at 1 GiB, its pages and trims counted
             'E-TTM-POOL-BOUND': 'vendor/drm-kmod/drivers/gpu/drm/ttm/ttm_pool.c',
             'E-NMX-PAGECACHE': 'shim/nullmoth/bsdcompat/src/nmx_malloc.c',
             'E-NMX-RUNCACHE': 'shim/nullmoth/bsdcompat/src/nmx_page.c',
             'E-NMX-VMAP-CHECK': 'shim/nullmoth/bsdcompat/src/nmx_page.c',
             'E-NMX-VMAP-FOREIGN': 'shim/nullmoth/xnu/nmx_vm.cpp',
             # #741 stall readout
             'E-NMX-LOCKTIME': 'shim/nullmoth/bsdcompat/src/nmx_lock.c',
             'E-NMX-LOCKTIME-MTX': 'shim/nullmoth/bsdcompat/include/sys/_mutex.h',
             'E-NMX-LOCKTIME-SX': 'shim/nullmoth/bsdcompat/include/sys/sx.h',
             'E-NMX-VMTIME': 'shim/nullmoth/xnu/nmx_vm.cpp',
             # #864 R5a: the shim's qsort prototype for linux/sort.h
             'E-NMX-QSORT': 'shim/nullmoth/bsdcompat/include/sys/libkern.h'}
# #880: the BO call times by cause (glue/xe/bsxe_wait.c) outside xe, and the pool pattern's non-temporal stores
WAIT_PATHS = {'E-BO-WAIT-MMAP': 'shim/nullmoth/override/src/nmx_linux_cdev.c',
              'E-BO-WAIT-POOL': 'shim/nullmoth/bsdcompat/src/nmx_page.c',
              'E-BO-WAIT-FAULT': 'vendor/drm-kmod/drivers/gpu/drm/ttm/ttm_bo_vm.c',
              'E-NMX-OWN-NT': 'shim/nullmoth/bsdcompat/src/nmx_page.c'}
# #1044: the GEM release span of a DRM file close (debug.bigsurfxe_slow_close); the VM close span is an xe edit
CLOSE_PHASE_PATHS = {'E-CLOSE-PHASE-GEM': 'vendor/drm-kmod/drivers/gpu/drm/drm_file.c'}
# #1045: who wakes a GPU job's waiter and the vblank worker's priority (irq_work on the interrupt thread, sched_set_fifo)
WAKE_PATHS = {'E-NMX-FIFO-PRI': 'shim/nullmoth/bsdcompat/src/nmx_kernel.c',
              'E-LKPI-IRQWORK-HERE': 'vendor/freebsd-src/sys/compat/linuxkpi/common/include/linux/irq_work.h'}
# #948 H2.2a: the S4 drain's fake signal for a Wait in flight (d2 only, #if BSXE_UAPI)
S4_ABORT_PATHS = {'E-S4-WAITABORT': 'shim/nullmoth/bsdcompat/src/nmx_kernel.c',
                  'E-S4-WAITABORT-WAKE': 'shim/nullmoth/override/src/linux_current.c'}
# NullMoth's sleep mutex, sx and rwlock hold their xnu lock by value (Linux code frees them without a destroy)
LOCKVAL_PATHS = {'E-NMX-LOCKVAL': 'shim/nullmoth/bsdcompat/src/nmx_lock.c',
                 'E-NMX-LOCKVAL-LOCKH': 'shim/nullmoth/bsdcompat/include/sys/lock.h',
                 'E-NMX-LOCKVAL-MTX': 'shim/nullmoth/bsdcompat/include/sys/_mutex.h',
                 'E-NMX-LOCKVAL-MUTEXH': 'shim/nullmoth/bsdcompat/include/sys/mutex.h',
                 'E-NMX-LOCKVAL-SX': 'shim/nullmoth/bsdcompat/include/sys/sx.h',
                 'E-NMX-LOCKVAL-RW': 'shim/nullmoth/bsdcompat/include/sys/rwlock.h'}
SHIM_IDS = {'E-SHIM-FW', 'E-NM-ACPI', 'E-NMX-41', 'E-NMX-27U', 'E-LKPI-DEVRES-0', 'E-LKPI-DEVRES-1',
            'E-LKPI-DEVRES-2', 'E-SHIM-BAR2-MAP-1', 'E-SHIM-BAR2-MAP-2', 'E-NMX-TQEXIT', 'E-NMX-DETACH-B',
            'E-NMX-DETACH-P', 'E-NMX-TQBUSY', 'E-NMX-RCUPR', 'E-NMX-KUNMAP-MASK', 'E-D2-CRIT', 'E-D2-THREC', 'E-LKPI-UNWIND-LOG', 'E-NMX-ZERO-FLUSH', 'E-NMX-KMSG-PV',
            'E-NMX-SRCU-NOPIN', 'E-NMX-FICTITIOUS', 'E-NMX-USERPTR-QUIESCE', 'E-NMX-STALE-RELEASE',
            'E-NMX-STALE-CLASS', 'E-NMX-STALE-VMAP', 'E-NMX-STALE-PHYS', 'E-NMX-KMEM-FOREIGN',
            'E-NMX-USERPTR-RO', 'E-NMX-USERPTR-RUNS', 'E-NMX-USERPTR-STATS', 'E-NMX-OWN-PAGE', 'E-NMX-OWN', 'E-NMX-VMAP-CHECK', 'E-NMX-VMAP-FOREIGN',
            'E-NMX-RUNCACHE', 'E-NMX-LOCKTIME', 'E-NMX-LOCKTIME-MTX', 'E-NMX-LOCKTIME-SX',
            'E-NMX-VMTIME', 'E-NMX-QSORT', 'E-BO-WAIT-MMAP', 'E-BO-WAIT-POOL',
            'E-NMX-OWN-NT', 'E-NMX-CRIT-THREAD', 'E-NMX-PIN', 'E-NMX-CURTHREAD-CPU', 'E-NMX-FIFO-PRI',
            'E-NMX-REGTABLE', 'E-NMX-UNPIN-BATCH', 'E-NMX-BUDDY', 'E-NMX-BUDDY-LKPI', 'E-NMX-BUDDY-PORT'} \
    | set(D2_K2_SHIM_IDS) | set(SPINIRQ_PATHS) | set(S4_ABORT_PATHS) | set(LOCKVAL_PATHS)
# D2 ids whose every added line is under #if BSXE_UAPI (profile d2): d0/d1 compile the vendored text.
D2_IDS = {'E-D2-CRIT', 'E-D2-THREC', 'E-S4-WAITABORT'} | set(D2_K2_PATHS) | set(SA_PATHS)
# shim files whose pristine text is also in refs (NullMoth d96eaca, untouched by NullMoth-Xe 0001-0050); the
# vendored override/xe/nmx_xe_debug.c comes from NullMoth-Xe 0027 and override/src/linux_rcu.c is generated by NullMoth-Xe's fork_linux_rcu.py and has no refs counterpart
# override/src/linux_pci.c is also d96eaca text; xnu/nmx_vm.cpp is NullMoth-Xe 0012 text
PRESERIES_SHIM_IDS = {'E-SHIM-FW', 'E-NM-ACPI', 'E-LKPI-DEVRES-0', 'E-LKPI-DEVRES-1', 'E-LKPI-DEVRES-2'}

# Fixture: two files, an insert edit, a replace edit with count 2, a two-anchor id and a cut.
FIX_A = 'int a(void)\n{\n\treturn 1;\n}\n\nint b(void)\n{\n\tfoo();\n\tfoo();\n\treturn 2;\n}\n'
FIX_B = 'static int keep;\n/* ---- cut from */\nint gone(void) { return 0; }\n/* ---- to */\nint stay;\n'
FIX_EDITS = textwrap.dedent('''\
    EDITS = [
        Edit("E-T-1", "vendor/x/a.c", "\\treturn 1;\\n", "\\t/* BigSurf E-T-1: one */\\n\\treturn 1;\\n", 1, "one", "t"),
        Edit("E-T-2", "vendor/x/a.c", "\\tfoo();\\n", "\\tbar(); /* BigSurf E-T-2: two */\\n", 2, "two", "t"),
        Edit("E-T-3", "vendor/x/a.c", "int a(void)\\n", "int a(void) /* BigSurf E-T-3: first */\\n", 1, "r", "t"),
        Edit("E-T-3", "vendor/x/a.c", "\\treturn 2;\\n", "\\treturn 3; /* BigSurf E-T-3: second */\\n", 1, "r", "t"),
        Cut("E-T-4", "shim/y/b.c", "/* ---- cut from */\\n", "/* ---- to */\\n", "/* BigSurf E-T-4: cut */\\n", "c", "t"),
    ]
''')


def table_row(**kw):
    row = dict(id='E-T-1', path='vendor/x/a.c', old='\\treturn 1;\\n', new='/* BigSurf E-T-1: x */', count=1)
    row.update(kw)
    return ('Edit(%(id)r, %(path)r, "%(old)s", %(new)r, %(count)r, "r", "s")' % row)


def snapshot(root):
    out = {}
    for p in sorted(Path(root).rglob('*')):
        if p.is_file():
            out[str(p.relative_to(root))] = p.read_bytes()
    return out


class Fixture(unittest.TestCase):
    def setUp(self):
        self.tmp = Path(tempfile.mkdtemp(prefix='fork-xe-test-'))
        self.addCleanup(shutil.rmtree, self.tmp)
        self.work = self.tmp / 'work'
        (self.work / 'vendor/x').mkdir(parents=True)
        (self.work / 'shim/y').mkdir(parents=True)
        (self.work / 'vendor/x/a.c').write_text(FIX_A)
        (self.work / 'shim/y/b.c').write_text(FIX_B)
        os.chmod(self.work / 'vendor/x/a.c', 0o640)
        self.edits = self.tmp / 'edits.py'
        self.edits.write_text(FIX_EDITS)

    def write_edits(self, body):
        p = self.tmp / ('edits-%d.py' % len(list(self.tmp.glob('edits-*.py'))))
        p.write_text(body)
        return p


class EngineTests(Fixture):
    def test_apply_rewrites_and_reports(self):
        res = fx.apply(self.edits, self.work)
        self.assertEqual([r['details']['id'] for r in res], ['E-T-1', 'E-T-2', 'E-T-3', 'E-T-4'])
        self.assertTrue(all(r['pass'] and r['check'] == 'T-FORK' for r in res))
        a = (self.work / 'vendor/x/a.c').read_text()
        self.assertEqual(a, 'int a(void) /* BigSurf E-T-3: first */\n{\n\t/* BigSurf E-T-1: one */\n\treturn 1;\n}\n\n'
                            'int b(void)\n{\n\tbar(); /* BigSurf E-T-2: two */\n\tbar(); /* BigSurf E-T-2: two */\n'
                            '\treturn 3; /* BigSurf E-T-3: second */\n}\n')
        self.assertEqual((self.work / 'shim/y/b.c').read_text(),
                         'static int keep;\n/* BigSurf E-T-4: cut */\n/* ---- to */\nint stay;\n')
        t3 = res[2]['details']['anchors']
        self.assertEqual([(x['count'], x['line']) for x in t3], [(1, 1), (1, 11)])
        self.assertEqual(res[1]['details']['anchors'][0]['count'], 2)
        self.assertEqual(res[3]['details']['anchors'][0]['removed_lines'], 2)
        # atomic rewrite leaves no temporary file and keeps the mode
        self.assertEqual(list(self.work.rglob('*.fork-xe-tmp')), [])
        self.assertEqual(stat.S_IMODE((self.work / 'vendor/x/a.c').stat().st_mode), 0o640)

    def test_markers_present_after_apply(self):
        fx.apply(self.edits, self.work)
        text = (self.work / 'vendor/x/a.c').read_text() + (self.work / 'shim/y/b.c').read_text()
        for eid in ('E-T-1', 'E-T-2', 'E-T-3', 'E-T-4'):
            self.assertIn('/* BigSurf %s:' % eid, text)

    def test_check_passes_after_apply_and_fails_before(self):
        before = fx.check(self.edits, self.work)
        self.assertFalse(any(r['pass'] for r in before))
        fx.apply(self.edits, self.work)
        after = fx.check(self.edits, self.work)
        self.assertTrue(all(r['pass'] for r in after), after)

    def test_check_is_read_only_and_detects_tampering(self):
        fx.apply(self.edits, self.work)
        p = self.work / 'vendor/x/a.c'
        p.write_text(p.read_text().replace('\tbar(); /* BigSurf E-T-2: two */\n', '\tfoo();\n', 1))
        snap = snapshot(self.work)
        res = {r['details']['id']: r for r in fx.check(self.edits, self.work)}
        self.assertEqual(snapshot(self.work), snap)
        self.assertFalse(res['E-T-2']['pass'])
        self.assertEqual(res['E-T-2']['details']['anchors'][0]['new'], 1)
        self.assertEqual(res['E-T-2']['details']['anchors'][0]['old'], 1)
        self.assertTrue(res['E-T-1']['pass'] and res['E-T-4']['pass'])

    def test_check_reports_missing_file(self):
        (self.work / 'shim/y/b.c').unlink()
        res = {r['details']['id']: r for r in fx.check(self.edits, self.work)}
        self.assertFalse(res['E-T-4']['pass'])
        self.assertIn('no such file', res['E-T-4']['details']['error'])

    def test_second_apply_fails_cleanly(self):
        fx.apply(self.edits, self.work)
        snap = snapshot(self.work)
        with self.assertRaises(fx.ForkError):
            fx.apply(self.edits, self.work)
        self.assertEqual(snapshot(self.work), snap)

    def test_insert_edit_second_apply_is_refused_not_doubled(self):
        # E-T-1's old text survives inside its new text, so only the presence pre-check stops a re-apply
        only = self.write_edits('EDITS = [Edit("E-T-1", "vendor/x/a.c", "\\treturn 1;\\n", '
                                '"\\t/* BigSurf E-T-1: one */\\n\\treturn 1;\\n", 1, "one", "t")]\n')
        fx.apply(only, self.work)
        with self.assertRaisesRegex(fx.ForkError, r'E-T-1: vendor/x/a.c: already applied'):
            fx.apply(only, self.work)
        self.assertEqual((self.work / 'vendor/x/a.c').read_text().count('BigSurf E-T-1'), 1)

    def test_count_mismatch_names_id_path_count_and_writes_nothing(self):
        for count, got in ((1, 2), (3, 2)):
            body = FIX_EDITS.replace(
                '"\\tbar(); /* BigSurf E-T-2: two */\\n", 2,', '"\\tbar(); /* BigSurf E-T-2: two */\\n", %d,' % count)
            edits = self.write_edits(body)
            snap = snapshot(self.work)
            with self.assertRaises(fx.ForkError) as cm:
                fx.apply(edits, self.work)
            msg = str(cm.exception)
            self.assertIn('E-T-2', msg)
            self.assertIn('vendor/x/a.c', msg)
            self.assertIn('occurs %d times, expected %d' % (got, count), msg)
            self.assertEqual(snapshot(self.work), snap)

    def test_miss_in_last_file_leaves_earlier_files_untouched(self):
        (self.work / 'shim/y/b.c').write_text(FIX_B.replace('/* ---- to */\n', ''))
        snap = snapshot(self.work)
        with self.assertRaisesRegex(fx.ForkError, r'E-T-4: shim/y/b.c: cut anchors occur 1 and 0 times'):
            fx.apply(self.edits, self.work)
        self.assertEqual(snapshot(self.work), snap)

    def test_cut_rejects_reversed_and_repeated_anchors(self):
        (self.work / 'shim/y/b.c').write_text('/* ---- to */\nx\n/* ---- cut from */\n')
        with self.assertRaisesRegex(fx.ForkError, 'end precedes'):
            fx.apply(self.edits, self.work)
        (self.work / 'shim/y/b.c').write_text(FIX_B + '/* ---- cut from */\n')
        with self.assertRaisesRegex(fx.ForkError, 'occur 2 and 1 times'):
            fx.apply(self.edits, self.work)

    def test_anchor_miss_zero(self):
        (self.work / 'vendor/x/a.c').write_text(FIX_A.replace('\treturn 1;\n', '\treturn 0;\n'))
        with self.assertRaisesRegex(fx.ForkError, r'E-T-1: vendor/x/a.c: anchor occurs 0 times, expected 1'):
            fx.apply(self.edits, self.work)

    def test_symlink_and_escape_refused(self):
        outside = self.tmp / 'outside.c'
        outside.write_text(FIX_A)
        (self.work / 'vendor/x/a.c').unlink()
        os.symlink(outside, self.work / 'vendor/x/a.c')
        with self.assertRaisesRegex(fx.ForkError, 'symlinks are refused'):
            fx.apply(self.edits, self.work)
        self.assertEqual(outside.read_text(), FIX_A)

    def test_missing_work_root(self):
        with self.assertRaisesRegex(fx.ForkError, 'not a directory'):
            fx.apply(self.edits, self.tmp / 'nope')

    def test_survey_counts_pristine_without_writing(self):
        snap = snapshot(self.work)
        res = fx.survey(self.edits, work_root=self.work)
        self.assertEqual(snapshot(self.work), snap)
        self.assertTrue(all(r['pass'] for r in res))
        self.assertEqual(res[1]['details']['anchors'][0]['count'], 2)


class TableValidationTests(Fixture):
    BAD = [
        ('marker', table_row(new='no marker'), 'lacks the marker'),
        ('dotdot', table_row(path='vendor/../etc/a.c'), 'normalized kext-relative'),
        ('absolute', table_row(path='/etc/a.c'), 'normalized kext-relative'),
        ('top dir', table_row(path='glue/a.c'), 'normalized kext-relative'),
        ('count zero', table_row(count=0), 'count must be'),
        ('count bool', table_row(count=True), 'count must be'),
        ('bad id', table_row(id='e-lower'), 'bad id'),
    ]

    def test_bad_rows_rejected(self):
        for name, row, msg in self.BAD:
            with self.subTest(name):
                with self.assertRaisesRegex(fx.ForkError, msg):
                    fx.load(self.write_edits('EDITS = [%s]\n' % row))

    def test_one_id_one_file_and_adjacent(self):
        two_files = 'EDITS = [%s, %s]\n' % (table_row(), table_row(path='vendor/x/b.c', old='x'))
        with self.assertRaisesRegex(fx.ForkError, 'one id must stay in one file'):
            fx.load(self.write_edits(two_files))
        split = 'EDITS = [%s, %s, %s]\n' % (table_row(), table_row(id='E-T-2', old='z', new='/* BigSurf E-T-2: y */'),
                                            table_row(old='y'))
        with self.assertRaisesRegex(fx.ForkError, 'adjacent'):
            fx.load(self.write_edits(split))

    def test_duplicate_anchor_rejected(self):
        dup = 'EDITS = [%s, %s]\n' % (table_row(), table_row(new='/* BigSurf E-T-1: again */'))
        with self.assertRaisesRegex(fx.ForkError, 'duplicate anchor'):
            fx.load(self.write_edits(dup))

    def test_broken_or_empty_table(self):
        with self.assertRaisesRegex(fx.ForkError, 'cannot load'):
            fx.load(self.write_edits('EDITS = [Edit(]\n'))
        with self.assertRaisesRegex(fx.ForkError, 'no EDITS'):
            fx.load(self.write_edits('X = 1\n'))
        with self.assertRaisesRegex(fx.ForkError, 'non-empty list'):
            fx.load(self.write_edits('EDITS = []\n'))


class CliTests(Fixture):
    def run_tool(self, *args):
        return subprocess.run([sys.executable, '-I', str(TOOL)] + list(args), capture_output=True, text=True)

    def test_cli_apply_check_exit_codes(self):
        r = self.run_tool('check', '--edits', str(self.edits), '--work', str(self.work))
        self.assertEqual(r.returncode, 1)
        r = self.run_tool('apply', '--edits', str(self.edits), '--work', str(self.work))
        self.assertEqual(r.returncode, 0, r.stderr)
        self.assertEqual([x['details']['id'] for x in json.loads(r.stdout)], ['E-T-1', 'E-T-2', 'E-T-3', 'E-T-4'])
        self.assertIn('apply: 4 ids, 0 failed', r.stderr)
        r = self.run_tool('check', '--edits', str(self.edits), '--work', str(self.work))
        self.assertEqual(r.returncode, 0, r.stdout)
        r = self.run_tool('apply', '--edits', str(self.edits), '--work', str(self.work))
        self.assertEqual(r.returncode, 2)
        self.assertIn('fork-xe: error: E-T-1', r.stderr)
        self.assertEqual(r.stdout, '')


def refs_file(rel):
    for k, r in fx.REFS_LAYOUT:
        if rel.startswith(k):
            return REFS / (r + rel[len(k):])
    raise AssertionError(rel)


def vendored_tree_present():
    return (KEXT / 'vendor').is_dir() and (KEXT / 'shim/nullmoth').is_dir()


class RealTableTests(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        cls.edits = fx.load(EDITS)
        cls.groups = fx._group(cls.edits)

    def test_kinds_and_paths(self):
        cuts = {e.id for e in self.edits if isinstance(e, fx.Cut)}
        self.assertEqual(cuts, {'E-NM-1', 'E-SHIM-FW', 'E-NM-ACPI', 'E-NMX-FICTITIOUS', 'E-NMX-CRIT-THREAD',
                                'E-NMX-PIN', 'E-NMX-REGTABLE'})
        for e in self.edits:
            if e.id == 'E-LKPI-1':
                self.assertTrue(e.path.startswith('vendor/freebsd-src/sys/compat/linuxkpi/'))
            elif e.id in ('E-SHIM-FW', 'E-NM-ACPI'):
                self.assertEqual(e.path, 'shim/nullmoth/xnu/nmx_platform.cpp')
            elif e.id in ('E-NMX-41', 'E-NMX-RCUPR', 'E-NMX-SRCU-NOPIN'):
                self.assertEqual(e.path, 'shim/nullmoth/override/src/linux_rcu.c')
            elif e.id == 'E-NMX-27U':
                self.assertEqual(e.path, 'shim/nullmoth/override/xe/nmx_xe_debug.c')
            elif e.id.startswith('E-LKPI-DEVRES-'):
                self.assertEqual(e.path, 'shim/nullmoth/override/src/linux_pci.c')
            elif e.id.startswith('E-SHIM-BAR2-MAP-') or e.id == 'E-NMX-STALE-PHYS':
                self.assertEqual(e.path, 'shim/nullmoth/xnu/nmx_vm.cpp')
            elif e.id == 'E-NMX-STALE-VMAP':
                self.assertEqual(e.path, 'shim/nullmoth/override/src/linux_page.c')
            elif e.id in ('E-NMX-TQEXIT', 'E-NMX-TQBUSY'):
                self.assertEqual(e.path, 'shim/nullmoth/bsdcompat/src/nmx_task.c')
            elif e.id == 'E-NMX-DETACH-B':
                self.assertEqual(e.path, 'shim/nullmoth/bsdcompat/src/nmx_bus.c')
            elif e.id == 'E-NMX-DETACH-P':
                self.assertEqual(e.path, 'shim/nullmoth/bsdcompat/src/nmx_port.c')
            elif e.id == 'E-NMX-KUNMAP-MASK':
                self.assertEqual(e.path, 'shim/nullmoth/override/include/linux/highmem.h')
            elif e.id in A57_PATHS:
                self.assertEqual(e.path, A57_PATHS[e.id])
            elif e.id in ('E-NMX-USERPTR-QUIESCE', 'E-NMX-UNPIN-BATCH'):
                self.assertEqual(e.path, 'shim/nullmoth/override/xe/nmx_xe_hmm.c')
            elif e.id in ('E-NMX-USERPTR-RO', 'E-NMX-USERPTR-RUNS'):
                self.assertEqual(e.path, 'shim/nullmoth/xnu/nmx_mm.cpp')
            elif e.id in ('E-NMX-ZERO-FLUSH', 'E-NMX-FICTITIOUS', 'E-NMX-USERPTR-STATS', 'E-NMX-STALE-RELEASE', 'E-NMX-STALE-CLASS',
                          'E-NMX-KMEM-FOREIGN'):
                self.assertEqual(e.path, ZERO_FLUSH_PATH)
            elif e.id in KMSG_PATHS:
                self.assertEqual(e.path, KMSG_PATHS[e.id])
            elif e.id in D2_K2_PATHS:
                self.assertEqual(e.path, D2_K2_PATHS[e.id])
            elif e.id in SA_PATHS:
                self.assertEqual(e.path, SA_PATHS[e.id])
            elif e.id in DISPLAY_LKPI_PATHS:
                self.assertEqual(e.path, DISPLAY_LKPI_PATHS[e.id])
            elif e.id == 'E-LKPI-WORK-TAIL':
                self.assertEqual(e.path, 'vendor/freebsd-src/sys/compat/linuxkpi/common/src/linux_work.c')
            elif e.id in ('E-D4A-FENCE', 'E-731-CRUMB', 'E-1050-BUSY', 'E-475-MMAP-PLACE',
                          'E-SANDBOX-BOOTARGS'):
                self.assertEqual(e.path, 'shim/nullmoth/override/src/nmx_drm_os.c')
            elif e.id in SPINIRQ_PATHS:
                self.assertEqual(e.path, SPINIRQ_PATHS[e.id])
            elif e.id in S4_ABORT_PATHS:
                self.assertEqual(e.path, S4_ABORT_PATHS[e.id])
            elif e.id in D2_IDS:
                self.assertEqual(e.path, 'shim/nullmoth/bsdcompat/src/nmx_kernel.c')
            elif e.id in OWN_PATHS:
                self.assertEqual(e.path, OWN_PATHS[e.id])
            elif e.id in LOCKVAL_PATHS:
                self.assertEqual(e.path, LOCKVAL_PATHS[e.id])
            elif e.id in WAIT_PATHS:
                self.assertEqual(e.path, WAIT_PATHS[e.id])
            elif e.id in WAKE_PATHS:
                self.assertEqual(e.path, WAKE_PATHS[e.id])
            elif e.id in CLOSE_PHASE_PATHS:
                self.assertEqual(e.path, CLOSE_PHASE_PATHS[e.id])
            else:
                self.assertTrue(e.path.startswith('vendor/linux-6.14/drivers/gpu/drm/xe/'), e)

    def test_lkpi_text_is_wtl_text(self):
        wtl = REFS / 'wtlintelgfx/xkpi/src/lkpi/linux_schedule.c'
        if not wtl.is_file():
            self.skipTest('refs/wtlintelgfx not fetched')
        lines = wtl.read_text().split('\n')[255:261]
        (e,) = [x for x in self.edits if x.id == 'E-LKPI-1']
        self.assertIn('\n'.join(lines) + '\n', e.new)

    def survey_ids(self, ids):
        missing = [e.path for e in self.edits if e.id in ids and not refs_file(e.path).is_file()]
        if missing:
            self.skipTest('refs not fetched: %s' % missing[0])
        res = [r for r in fx.survey(EDITS, refs_root=REFS) if r['details']['id'] in ids]
        self.assertEqual(len(res), len(ids))
        bad = [r['details'] for r in res if not r['pass']]
        self.assertEqual(bad, [])

    def test_xe_and_lkpi_anchors_against_refs(self):
        self.survey_ids({g[0] for g in self.groups} - SHIM_IDS)

    def test_shim_anchor_against_preseries_refs(self):
        # NullMoth-Xe 0001-0050 do not touch xnu/nmx_platform.cpp, so d96eaca's text is the post-series text
        self.survey_ids(PRESERIES_SHIM_IDS)

    def test_vendored_xe_and_lkpi_match_refs(self):
        if not vendored_tree_present():
            self.skipTest('kexts/BigSurfXe/{vendor,shim} not vendored yet (X1)')
        for rel in sorted({e.path for e in self.edits if e.id not in SHIM_IDS - PRESERIES_SHIM_IDS}):
            with self.subTest(rel):
                self.assertEqual((KEXT / rel).read_bytes(), refs_file(rel).read_bytes())

    def test_rcu_edit_is_patch_0041(self):
        patch = sorted((REFS / 'nullmoth-xe/NullMoth-Xe/patches/xkpi').glob('0041-*.patch'))
        if not patch:
            self.skipTest('refs/nullmoth-xe not fetched')
        lines = patch[0].read_text().split('\n')
        minus = [l[1:] for l in lines if l.startswith('-') and not l.startswith('---')]
        plus = [l[1:] for l in lines if l.startswith('+') and not l.startswith('+++')]
        rows = [e for e in self.edits if e.id == 'E-NMX-41']
        self.assertEqual([e.old.rstrip('\n') for e in rows], minus)
        for e, p in zip(rows, plus):
            code = p.split('\t/*')[0].rstrip()
            self.assertTrue(e.new.startswith(code), (e.new, code))

    def test_ggtt2_hook_result_gates_initial_clear(self):
        # addendum A19: the hook returns int; its error takes xe_ggtt_init's own failure path (err: clears scratch)
        rel = 'vendor/linux-6.14/drivers/gpu/drm/xe/xe_ggtt.c'
        src = KEXT / rel if vendored_tree_present() else refs_file(rel)
        if not src.is_file():
            self.skipTest('xe_ggtt.c not available')
        tmp = Path(tempfile.mkdtemp(prefix='fork-xe-ggtt-'))
        self.addCleanup(shutil.rmtree, tmp)
        (tmp / rel).parent.mkdir(parents=True)
        shutil.copyfile(src, tmp / rel)
        only = tmp / 'edits.py'
        rows = [e for e in self.edits if e.id in ('E-GGTT-1', 'E-GGTT-2')]
        only.write_text('EDITS = [%s]\n' % ', '.join('Edit(%s)' % ', '.join(repr(v) for v in e) for e in rows))
        fx.apply(only, tmp)
        text = (tmp / rel).read_text()
        start = text.index('int xe_ggtt_init(struct xe_ggtt *ggtt)\n{\n')
        body = text[start:text.index('\n}\n', start)]
        self.assertIn('\tint err;\n', body)
        hook = body.index('\terr = bsxe_ggtt_assert_reserved(ggtt);\n\tif (err)\n\t\tgoto err;\n')
        self.assertLess(hook, body.index('\txe_ggtt_initial_clear(ggtt);\n'))
        label = body.index('\nerr:\n\tggtt->scratch = NULL;\n\treturn err;')
        self.assertLess(hook, label)
        # no declaration between the goto and the label: the jump skips no initialisation
        between = body[hook:label]
        self.assertNotRegex(between, r'\n\t(?:const |unsigned |struct \w+ \*?|u\d+ |int |bool |size_t )\w+(?: =|;)')
        self.assertEqual(text.count('bsxe_ggtt_assert_reserved'), 1)

    def test_platform_cpp_has_no_ioacpi_reference_and_keeps_the_contract(self):
        # addendum A31: T-KPI found __ZN20IOACPIPlatformDevice9metaClassE (IOACPIFamily, dropped by PLAN D3)
        import re
        rel = 'shim/nullmoth/xnu/nmx_platform.cpp'
        hdr = 'shim/nullmoth/bsdcompat/include/nmx_xnu.h'
        src = KEXT / rel if vendored_tree_present() else refs_file(rel)
        hsrc = KEXT / hdr if vendored_tree_present() else refs_file(hdr)
        if not (src.is_file() and hsrc.is_file()):
            self.skipTest('nmx_platform.cpp / nmx_xnu.h not available')
        tmp = Path(tempfile.mkdtemp(prefix='fork-xe-acpi-'))
        self.addCleanup(shutil.rmtree, tmp)
        (tmp / rel).parent.mkdir(parents=True)
        shutil.copyfile(src, tmp / rel)
        only = tmp / 'edits.py'
        rows = [e for e in self.edits if e.path == rel]
        self.assertEqual({e.id for e in rows}, {'E-SHIM-FW', 'E-NM-ACPI'})
        ctor = lambda e: ('Cut(%s)' if isinstance(e, fx.Cut) else 'Edit(%s)') % ', '.join(repr(v) for v in e)
        only.write_text('EDITS = [%s]\n' % ', '.join(ctor(e) for e in rows))
        fx.apply(only, tmp)
        text = (tmp / rel).read_text()
        code = re.sub(r'/\*.*?\*/', '', text, flags=re.S)
        code = '\n'.join(l for l in code.split('\n') if not l.startswith('#include'))
        self.assertNotIn('IOACPIPlatformDevice', code)
        self.assertNotIn('evaluateObject', code)
        self.assertNotIn('validateObject', code)

        def norm(sig):
            return re.sub(r'\s+', ' ', sig.replace('struct ', '')).replace('( ', '(').strip()
        hdr_text = hsrc.read_text()
        decls = {m.group(2): norm(m.group(0).rstrip(';')) for m in re.finditer(
            r'^([a-z_ ]+\**)\s*\b(nmx_xnu_acpi_\w+)\(([^;]*?)\);', hdr_text, flags=re.M | re.S)}
        self.assertEqual(len(decls), 12, sorted(decls))
        for name, decl in decls.items():
            defs = re.findall(r'^extern "C" ([^{]*?\b%s\([^{]*?\))\s*\{' % name, text, flags=re.M | re.S)
            self.assertEqual(len(defs), 1, name)
            self.assertEqual(norm(defs[0]), decl, name)

    def test_stolen_memory_never_gets_a_bar2_cpu_mapping(self):
        # REVIEW-1 R3-F3 / #36: even with BSXE_NO_STOLEN 0 neither the manager nor TTM may map BAR2
        import re
        rel = 'vendor/linux-6.14/drivers/gpu/drm/xe/xe_ttm_stolen_mgr.c'
        src = KEXT / rel if vendored_tree_present() else refs_file(rel)
        if not src.is_file():
            self.skipTest('xe_ttm_stolen_mgr.c not available')
        tmp = Path(tempfile.mkdtemp(prefix='fork-xe-stolen-'))
        self.addCleanup(shutil.rmtree, tmp)
        (tmp / rel).parent.mkdir(parents=True)
        shutil.copyfile(src, tmp / rel)
        rows = [e for e in self.edits if e.path == rel]
        self.assertEqual([e.id for e in rows], ['E-STOLEN-1', 'E-STOLEN-2', 'E-STOLEN-3', 'E-STOLEN-3'])
        only = tmp / 'edits.py'
        only.write_text('EDITS = [%s]\n' % ', '.join('Edit(%s)' % ', '.join(repr(v) for v in e) for e in rows))
        fx.apply(only, tmp)
        text = (tmp / rel).read_text()
        code = re.sub(r'/\*.*?\*/', '', text, flags=re.S)

        def body(sig):
            i = code.index(sig)
            return code[i:code.index('\n}\n', i)]
        init = body('void xe_ttm_stolen_mgr_init(struct xe_device *xe)')
        self.assertNotIn('io_size = stolen_size', init)
        self.assertEqual(re.findall(r'\bio_size\s*=\s*([^;=]+);', init), ['0'])
        self.assertNotIn('ioremap', code)
        reserve = body('int xe_ttm_stolen_io_mem_reserve(struct xe_device *xe, struct ttm_resource *mem)')
        self.assertTrue(reserve.rstrip().endswith('return -EIO;'), reserve)
        self.assertEqual(reserve.count('return'), 1)
        self.assertNotRegex(reserve, r'__xe_ttm_stolen_io_mem_reserve_\w+\(')
        # the static helpers stay referenced (no -Wunused-function); their only callers are in this function
        for helper in ('__xe_ttm_stolen_io_mem_reserve_bar2', '__xe_ttm_stolen_io_mem_reserve_stolen'):
            self.assertIn('(void)%s;' % helper, reserve)
            self.assertEqual(len(re.findall(r'\b%s\b' % helper, code)), 2, helper)

    def edited_text(self, rel, ids=None):
        """The vendored file with the table's rows for it applied in table order (only `ids`, if given)."""
        text = (KEXT / rel).read_text()
        for e in self.edits:
            if e.path == rel and (ids is None or e.id in ids):
                text, _ = fx._apply_one(text, e)
        return text

    @staticmethod
    def unlock_prints_while_pinned(text):
        """printf lines of linux_rcu_read_unlock reached before its sched_unpin() (straight-line walk; a
        `return;` ends a branch, so the code after it is pinned again)."""
        body = text[text.index('\nlinux_rcu_read_unlock(unsigned type)\n'):]
        body = body[:body.index('\n}\n') + 3]
        pinned, bad, prints = True, [], 0
        for n, line in enumerate(body.split('\n')):
            code = line.split('/*')[0]
            if 'sched_unpin();' in code:
                pinned = False
            elif 'printf(' in code:
                prints += 1
                if pinned:
                    bad.append(n)
            elif code.strip() == 'return;':
                pinned = True
        return prints, bad

    def test_rcu_unlock_reports_after_unpin(self):
        # A47 / E-NMX-RCUPR: sched_pin() is interrupts off on NullMoth; XNU refuses console output there
        if not vendored_tree_present():
            self.skipTest('kexts/BigSurfXe/{vendor,shim} not vendored yet (X1)')
        rel = 'shim/nullmoth/override/src/linux_rcu.c'
        prints, bad = self.unlock_prints_while_pinned(self.edited_text(rel))
        self.assertEqual((prints, bad), (2, []))
        prints, bad = self.unlock_prints_while_pinned(self.edited_text(rel, {'E-NMX-41'}))
        self.assertEqual((prints, len(bad)), (2, 2))   # the walk sees the unfixed text

    def test_taskqueue_running_set_is_per_thread(self):
        # A50/A51 / E-NMX-TQBUSY: no single "running" slot decides cancel/drain any more
        if not vendored_tree_present():
            self.skipTest('kexts/BigSurfXe/{vendor,shim} not vendored yet (X1)')
        import re
        text = self.edited_text('shim/nullmoth/bsdcompat/src/nmx_task.c')
        self.assertNotIn('return q->tq_running == t;', text)
        self.assertNotIn('q->tq_running = NULL;', text)
        self.assertEqual(text.count('q->tq_busy = &tb;'), 1)
        self.assertEqual(text.count('*pp = tb.next;'), 1)
        # tq_running is left only as taskqueue_drain_all's sleep channel
        uses = [l.strip() for l in text.split('\n') if re.search(r'\btq_running\b', l.split('/*')[0])]
        self.assertEqual(len(uses), 4, uses)   # member, set at start, reset from the list, drain_all's msleep

    @staticmethod
    def without_uapi(text):
        """`text` as a compile without BSXE_UAPI sees it: #if BSXE_UAPI blocks dropped (their #else kept), and the
        BigSurf marker comments removed (whole-line markers and trailing ones)."""
        import re
        out, stack = [], []
        for line in text.split('\n'):
            code = line.strip()
            if code == '#if BSXE_UAPI':
                stack.append('if')
                continue
            if stack and code == '#else':
                stack[-1] = 'else'
                continue
            if stack and code == '#endif':
                stack.pop()
                continue
            if stack and stack[-1] == 'if':
                continue
            if re.fullmatch(r'/\* BigSurf E-D2-[A-Z-]+: .*\*/', code):
                continue
            # K2's one-line form in xe units: ` BSXE_D2_ONLY(...) /* BigSurf E-D2-...: ... */` (bsxe_xe_compat.h)
            line = re.sub(r' BSXE_D2_ONLY\(.*?\) /\* BigSurf E-D2-[A-Z-]+: [^*]*\*/$', '', line)
            line = re.sub(r'BSXE_D2_ONLY\(.*?\) /\* BigSurf E-D2-[A-Z-]+: [^*]*\*/ ', '', line)
            out.append(line)
        return '\n'.join(out)

    def test_d2_counters_leave_d1_text_alone(self):
        # PLAN D2 section 1 invariant: profile d1 is unaffected; every E-D2-* line is behind #if BSXE_UAPI
        if not vendored_tree_present():
            self.skipTest('kexts/BigSurfXe/{vendor,shim} not vendored yet (X1)')
        rel = 'shim/nullmoth/bsdcompat/src/nmx_kernel.c'
        pristine = (KEXT / rel).read_text()
        others = {e.id for e in self.edits if e.path == rel} - D2_IDS
        base = self.edited_text(rel, others) if others else pristine
        edited = self.edited_text(rel)
        self.assertNotEqual(edited, base)
        self.assertEqual(self.without_uapi(edited), self.without_uapi(base))
        # the control: an unguarded counter line is seen
        self.assertNotEqual(self.without_uapi(edited.replace('#if BSXE_UAPI\nint nmx_proc_records', 'int nmx_proc_records', 1)),
                            base)

    def test_d2_k2_edits_leave_d1_text_alone(self):
        # every K2 file: with BSXE_UAPI off the edited text is the text of the other ids' edits alone
        if not vendored_tree_present():
            self.skipTest('kexts/BigSurfXe/{vendor,shim} not vendored yet (X1)')
        for rel in sorted(set(D2_K2_PATHS.values())):
            with self.subTest(rel):
                others = {e.id for e in self.edits if e.path == rel} - D2_IDS
                base = self.edited_text(rel, others)
                edited = self.edited_text(rel)
                self.assertNotEqual(edited, base)
                self.assertEqual(self.without_uapi(edited), self.without_uapi(base))

    def test_d2_k2_edits_add_no_line_before_vendored_code(self):
        # d1 byte identity: a K2 edit must not move any vendored line, or every later __LINE__ (WARN_ON,
        # XE_IOCTL_DBG) changes d1's code; xe units use the one-line BSXE_D2_ONLY form, TTM's reader goes last
        if not vendored_tree_present():
            self.skipTest('kexts/BigSurfXe/{vendor,shim} not vendored yet (X1)')
        for rel in sorted({p for i, p in D2_K2_PATHS.items() if p.startswith('vendor/')}):
            with self.subTest(rel):
                others = {e.id for e in self.edits if e.path == rel} - D2_IDS
                base = self.edited_text(rel, others).split('\n')
                edited = self.edited_text(rel).split('\n')
                if rel.endswith('ttm_tt.c'):
                    self.assertEqual(edited[:len(base) - 1], base[:-1])   # only appended after the last line
                elif rel.endswith('drm_syncobj.c'):
                    # #if blocks (no glue macro in drm units): no __LINE__ user may follow the first insertion
                    first = next(i for i, (a, b) in enumerate(zip(base, edited)) if a != b)
                    tail = '\n'.join(base[first:])
                    self.assertIsNone(re.search(r'\b(WARN\w*|BUG\w*|__LINE__|pr_\w+|drm_err|DRM_ERROR|dev_err)\b', tail))
                else:
                    self.assertEqual(len(edited), len(base))
        compat = (KEXT / 'glue/include/bsxe_xe_compat.h').read_text()
        self.assertIn('#if BSXE_UAPI\n#define BSXE_D2_ONLY(...) __VA_ARGS__\n#else\n#define BSXE_D2_ONLY(...)\n#endif', compat)

    def test_d2_sa_header(self):
        # drm units have no glue compat header: drm_suballoc.h declares the hook under #if BSXE_UAPI and, after its
        # last declaration, defines BSXE_D2_ONLY as bsxe_xe_compat.h does when that has not; a d1 compile sees only the
        # empty macro, and no header line moves for a __LINE__ user
        if not vendored_tree_present():
            self.skipTest('kexts/BigSurfXe/{vendor,shim} not vendored yet (X1)')
        base = self.edited_text(SA_HEADER, set()).split('\n')
        edited = self.edited_text(SA_HEADER)
        d1 = self.without_uapi(edited).split('\n')
        tail = ['', '#ifndef BSXE_D2_ONLY', '#define BSXE_D2_ONLY(...)', '#endif']
        self.assertEqual(d1, base[:-3] + tail + base[-3:])
        self.assertEqual(edited.split('\n')[:len(base) - 3], base[:-3])
        self.assertIn('void bsxe_cnt_suballoc(int entries, int fences);', edited)
        compat = (KEXT / 'glue/include/bsxe_xe_compat.h').read_text()
        for line in ('#define BSXE_D2_ONLY(...) __VA_ARGS__', '#define BSXE_D2_ONLY(...)'):
            self.assertIn(line + '\n', compat)
            self.assertIn(line + '\n', edited)
        # the source: every hook is a one-line form, and the counters move at the entry's kmalloc, its failure
        # kfree, the fence it takes and drm_suballoc_remove_locked
        text = self.edited_text(SA_PATHS['E-D2-CNT-SA'])
        hooks = re.findall(r'BSXE_D2_ONLY\(bsxe_cnt_suballoc\((-?\d), ([^)]*)\);\)', text)
        self.assertEqual(sorted(hooks), sorted([('-1', 'sa->fence ? -1 : 0'), ('1', '0'), ('-1', '0'), ('0', '1')]))

    def test_d2_k2_uapi_limits(self):
        # section 5.4 as amended after B2: PREFETCH refused, DUMPABLE and UNMAP_ALL left to xe; MAP_USERPTR left to
        # xe since D3 (WindowServer's host-memory imports); the limit sits after xe's own copy-in, inside the per-op
        # loop, before xe's pat check
        if not vendored_tree_present():
            self.skipTest('kexts/BigSurfXe/{vendor,shim} not vendored yet (X1)')
        text = self.edited_text('vendor/linux-6.14/drivers/gpu/drm/xe/xe_vm.c')
        body = text[text.index('static int vm_bind_ioctl_check_args('):]
        body = body[:body.index('\nfree_bind_ops:')]
        copyin = body.index('__copy_from_user(*bind_ops')
        self.assertNotIn('DRM_XE_VM_BIND_OP_MAP_USERPTR)) { err = -EOPNOTSUPP;', body)
        prefetch = body.index('BSXE_D2_ONLY(if (XE_IOCTL_DBG(xe, op == DRM_XE_VM_BIND_OP_PREFETCH)) { err = -EOPNOTSUPP;')
        pat = body.index('pat_index >= xe->pat.n_entries')
        self.assertLess(copyin, prefetch)
        self.assertLess(prefetch, pat)
        code = re.sub(r'/\*.*?\*/', '', body[prefetch:pat])
        self.assertNotIn('DUMPABLE', code)
        self.assertNotIn('UNMAP_ALL', code)
        self.assertIn('DRM_XE_VM_BIND_FLAG_DUMPABLE)', text)   # still in SUPPORTED_FLAGS_STUB
        create = text[text.index('int xe_vm_create_ioctl('):]
        self.assertLess(create.index('DRM_XE_VM_CREATE_FLAG_FAULT_MODE)) return -EOPNOTSUPP;)'),
                        create.index('!xe->info.has_usm'))

    def test_d2_k2_counters_balanced(self):
        # section 5.2.7: each live counter has one increment and as many decrements as the object has free sites
        if not vendored_tree_present():
            self.skipTest('kexts/BigSurfXe/{vendor,shim} not vendored yet (X1)')
        xe = 'vendor/linux-6.14/drivers/gpu/drm/xe/'
        expect = {
            (xe + 'xe_vm.c', 'bsxe_cnt_vm(1)'): 1, (xe + 'xe_vm.c', 'bsxe_cnt_vm(-1)'): 2,
            (xe + 'xe_bo.c', 'bsxe_cnt_bo(1, size)'): 1, (xe + 'xe_bo.c', 'bsxe_cnt_bo(-1, bo->size)'): 1,
            (xe + 'xe_exec_queue.c', 'bsxe_cnt_execq(1)'): 1, (xe + 'xe_exec_queue.c', 'bsxe_cnt_execq(-1)'): 1,
            (xe + 'xe_device.c', 'bsxe_cnt_xe_file(1)'): 1, (xe + 'xe_device.c', 'bsxe_cnt_xe_file(-1)'): 1,
            ('vendor/drm-kmod/drivers/gpu/drm/drm_syncobj.c', 'bsxe_cnt_syncobj(1)'): 1,
            ('vendor/drm-kmod/drivers/gpu/drm/drm_syncobj.c', 'bsxe_cnt_syncobj(-1)'): 1,
        }
        for (rel, call), n in expect.items():
            with self.subTest(call):
                self.assertEqual(self.edited_text(rel).count(call), n)
        # every kfree of the counted object is preceded by its decrement (no uncounted free site)
        vm = self.edited_text(xe + 'xe_vm.c')
        self.assertEqual(vm.count('kfree(vm);'), 2)
        for i in [m.start() for m in re.finditer(r'kfree\(vm\);', vm)]:
            self.assertIn('bsxe_cnt_vm(-1)', vm[i - 120:i])
        q = self.edited_text(xe + 'xe_exec_queue.c')
        self.assertEqual(q.count('kfree(q);'), 1)
        so = self.edited_text('vendor/drm-kmod/drivers/gpu/drm/drm_syncobj.c')
        self.assertEqual(so.count('kfree(syncobj);'), 1)
        self.assertEqual(so.count('syncobj = kzalloc('), 1)

    def test_d2_cdev_ref_every_find_is_put(self):
        # E-D2-CDEV-REF: in each of ioctl/read/poll, every return after open_find succeeded drops the reference
        if not vendored_tree_present():
            self.skipTest('kexts/BigSurfXe/{vendor,shim} not vendored yet (X1)')
        text = self.edited_text('shim/nullmoth/override/src/nmx_linux_cdev.c')
        for fn in ('int nmx_cdev_ioctl(', 'int nmx_cdev_read(', 'int nmx_cdev_poll('):
            with self.subTest(fn):
                body = text[text.index(fn):]
                body = body[:body.index('\n}\n')]
                uapi = self.uapi_only(body)
                returns = [l for l in uapi.split('\n') if l.strip().startswith('return')]
                puts = uapi.count('open_put(o);')
                # the "o == NULL" return holds nothing; every other return is paired with a put
                self.assertEqual(puts, len(returns) - 1, uapi)
        close = text[text.index('int nmx_cdev_close('):]
        close = close[:close.index('\n}\n')]
        self.assertLess(close.index('TAILQ_REMOVE'), close.index('nmx_refs, __ATOMIC_ACQUIRE) != 0'))
        self.assertLess(close.index('nmx_refs, __ATOMIC_ACQUIRE) != 0'), close.index('umap_release_all(o);'))
        self.assertLess(close.index('umap_release_all(o);'), close.index('free(o, M_NMXCDEV);'))

    @staticmethod
    def uapi_only(text):
        """`text` as a BSXE_UAPI compile sees it: #else branches of #if BSXE_UAPI dropped."""
        out, stack = [], []
        for line in text.split('\n'):
            code = line.strip()
            if code == '#if BSXE_UAPI':
                stack.append('if')
                continue
            if stack and code == '#else':
                stack[-1] = 'else'
                continue
            if stack and code == '#endif':
                stack.pop()
                continue
            if stack and stack[-1] == 'else':
                continue
            out.append(line)
        return '\n'.join(out)

    @staticmethod
    def pin_balance(body, sleepable):
        """Net sched_pin() minus sched_unpin() on the fall-through path of `body` for one reader type: an
        `if (type == / != RCU_TYPE_SLEEPABLE)` guard applies to the next line only, and a braced block that ends
        in `return;` is another path, so its effects are dropped."""
        def walk(lines):
            net, guard, i = 0, None, 0
            while i < len(lines):
                code = lines[i].split('/*')[0].strip()
                i += 1
                if code.endswith('{') and code.startswith('if '):
                    depth, block = 1, []
                    while i < len(lines) and depth:
                        c = lines[i].split('/*')[0].strip()
                        depth += c.count('{') - c.count('}')
                        if depth:
                            block.append(lines[i])
                        i += 1
                    if not any(b.split('/*')[0].strip() == 'return;' for b in block):
                        net += walk(block)
                    continue
                if code.startswith('if (type == RCU_TYPE_SLEEPABLE)'):
                    guard = sleepable
                    continue
                if code.startswith('if (type != RCU_TYPE_SLEEPABLE)'):
                    guard = not sleepable
                    continue
                take = guard is None or guard
                guard = None
                if take and code == 'sched_pin();':
                    net += 1
                elif take and code == 'sched_unpin();':
                    net -= 1
            return net
        return walk(body.split('\n'))

    def test_srcu_reader_is_not_a_critical_section(self):
        # E-NMX-SRCU-NOPIN (HW6-CRIT): sched_pin is nmx_critical_enter (interrupts off); drm_dev_enter is an SRCU
        # reader that xe holds across a mutex and two synchronous GuC TLB invalidations (ggtt_node_remove)
        if not vendored_tree_present():
            self.skipTest('kexts/BigSurfXe/{vendor,shim} not vendored yet (X1)')
        rel = 'shim/nullmoth/override/src/linux_rcu.c'
        text = self.edited_text(rel)

        def body(head):
            b = text[text.index('\n' + head + '\n'):]
            return b[:b.index('\n}\n') + 3]
        lock = body('linux_rcu_read_lock(unsigned type)')
        unlock = body('linux_rcu_read_unlock(unsigned type)')
        # the outermost lock leaves a classic reader pinned and a sleepable one unpinned ...
        self.assertEqual(self.pin_balance(lock, sleepable=False), 1)
        self.assertEqual(self.pin_balance(lock, sleepable=True), 0)
        # ... and the outermost unlock balances each, so both leave the section with the state they entered with
        self.assertEqual(self.pin_balance(unlock, sleepable=False), -1)
        self.assertEqual(self.pin_balance(unlock, sleepable=True), 0)
        # the sleepable unpin follows the record work (begin and list insert under the record lock), and the
        # unlock pins again before it reads td_rcu_cpu and touches the record
        self.assertLess(lock.index('ck_epoch_begin('), lock.index('if (type == RCU_TYPE_SLEEPABLE)'))
        self.assertLess(lock.index('critical_exit();'), lock.index('if (type == RCU_TYPE_SLEEPABLE)'))
        self.assertLess(unlock.index('if (--(ts->rcu_recurse[type]) != 0)'),
                        unlock.index('if (type == RCU_TYPE_SLEEPABLE)'))
        self.assertLess(unlock.index('if (type == RCU_TYPE_SLEEPABLE)'), unlock.index('td_rcu_cpu[type];'))
        # the no-record early return still unpins (it was pinned again above); the unlock reports stay unpinned
        self.assertEqual(self.unlock_prints_while_pinned(text), (2, []))
        # thread exit ends an open section: only a classic one holds a pin to drop
        texit = body('linux_rcu_thread_exit(struct thread *td)')
        self.assertIn('\t\tif (type != RCU_TYPE_SLEEPABLE)', texit)
        self.assertEqual(self.pin_balance(texit, sleepable=True), 0)
        self.assertEqual(self.pin_balance(texit, sleepable=False), -1)
        # without the edit a sleepable reader stayed pinned from lock to unlock
        pristine = self.edited_text(rel, {'E-NMX-41', 'E-NMX-RCUPR'})
        b = pristine[pristine.index('\nlinux_rcu_read_lock(unsigned type)\n'):]
        self.assertEqual(self.pin_balance(b[:b.index('\n}\n') + 3], sleepable=True), 1)

    def test_d2_crit_counts_only_the_outermost_exit(self):
        # E-D2-CRIT: the duration is taken at the outermost exit (after the nest > 0 return), before the slot is freed
        if not vendored_tree_present():
            self.skipTest('kexts/BigSurfXe/{vendor,shim} not vendored yet (X1)')
        text = self.edited_text('shim/nullmoth/bsdcompat/src/nmx_kernel.c')
        exit_body = text[text.index('\nvoid nmx_critical_exit(void)\n'):]
        exit_body = exit_body[:exit_body.index('\n}\n')]
        nested = exit_body.index('if (--nmx_crit[k].nest > 0)')
        timed = exit_body.index('NMX_CRIT_DONE(nmx_crit[k].t0);')
        self.assertLess(nested, timed)
        self.assertLess(timed, exit_body.index('crit_release((unsigned)k, me);'))
        enter_body = text[text.index('\nvoid nmx_critical_enter(void)\n'):]
        enter_body = enter_body[:enter_body.index('\n}\n')]
        # t0 is set only when the slot is claimed (outermost entry), never on a nested entry
        self.assertLess(enter_body.index('nmx_crit[k].saved = was;'), enter_body.index('nmx_crit[k].t0 = '))
        self.assertLess(enter_body.index('nmx_crit[k].t0 = '), enter_body.index('nmx_crit[k].nest++;'))
        self.assertIn('void nmx_crit_stats(unsigned long long *max_us, unsigned long long *over_1ms)', text)
        self.assertIn('int nmx_proc_records(void)', text)
        self.assertEqual(text.count('nmx_proc_count++'), 1)
        self.assertEqual(text.count('nmx_proc_count--'), 1)

    def test_pool_page_zeroing_writes_wc_pages_out_of_the_cache(self):
        # E-NMX-ZERO-FLUSH (HW2-WC-HANG): drm-kmod's ttm_pool_type_give zeroes pooled pages with pmap_zero_page in its
        # __FreeBSD__ branch, so that function, not only clear_page (NullMoth-Xe 0034), must flush a non-WB page
        if not vendored_tree_present():
            self.skipTest('kexts/BigSurfXe/{vendor,shim} not vendored yet (X1)')
        pool = (KEXT / 'vendor/drm-kmod/drivers/gpu/drm/ttm/ttm_pool.c').read_text()
        give = pool[pool.index('static void ttm_pool_type_give('):]
        give = give[:give.index('\n}\n')]
        freebsd = give[give.index('#elif defined(__FreeBSD__)'):]
        self.assertIn('pmap_zero_page(p + i);', freebsd)
        self.assertNotIn('clear_page', freebsd)
        pristine = (KEXT / ZERO_FLUSH_PATH).read_text()
        text = self.edited_text(ZERO_FLUSH_PATH)
        for source, flushed in ((pristine, False), (text, True)):
            body = source[source.index('\nvoid pmap_zero_page(vm_page_t m)\n'):]
            body = body[:body.index('\n}\n')]
            self.assertEqual('pmap_invalidate_cache_range(' in body, flushed, body)
        body = text[text.index('\nvoid pmap_zero_page(vm_page_t m)\n'):]
        body = body[:body.index('\n}\n')]
        # zero first, then flush only a page that left write-back, over exactly its own kernel view
        self.assertLess(body.index('bzero(m->nmx_kva, PAGE_SIZE);'), body.index('pmap_invalidate_cache_range('))
        self.assertIn('if (m->md.pat_mode != VM_MEMATTR_WRITE_BACK)', body)
        self.assertIn('pmap_invalidate_cache_range((vm_offset_t)m->nmx_kva, (vm_offset_t)m->nmx_kva + PAGE_SIZE);',
                      body)
        # the flush is defined above its new caller (C needs no prototype then) and writes back with clflush
        self.assertLess(text.index('\nvoid pmap_invalidate_cache_range(vm_offset_t sva, vm_offset_t eva)\n{'),
                        text.index('\nvoid pmap_zero_page(vm_page_t m)\n'))

    def test_kmsg_macros_copy_notice_and_above_into_the_ring(self):
        # XE-LOG-ROUTING (#98): dev_emerg..dev_notice, pr_emerg..pr_notice and WARN_ON go through glue/xe/bsxe_kmsg.c,
        # which prints what LinuxKPI printed before and hands the text to the ring; info and debug stay as they were
        import re
        if not vendored_tree_present():
            self.skipTest('kexts/BigSurfXe/{vendor,shim} not vendored yet (X1)')
        dev = self.edited_text(KMSG_PATHS['E-LKPI-KMSG-DEV'])
        for level, name in enumerate(('emerg', 'alert', 'crit', 'err', 'warn', 'notice')):
            self.assertRegex(dev, r'#define\tdev_%s\(dev, fmt, \.\.\.\)\t+bsxe_kmsg_dev\(%d, \(dev\)->bsddev, fmt, '
                                  r'##__VA_ARGS__\)\n' % (name, level))
        self.assertIn('#define\tdev_info(dev, fmt, ...)\t\tdevice_printf((dev)->bsddev, fmt, ##__VA_ARGS__)\n', dev)
        self.assertIn('#define\tdev_dbg(dev, fmt, ...)\t\tdo { } while (0)\n', dev)
        self.assertIn('int bsxe_kmsg_dev(int level, device_t dev, const char *fmt, ...) __printflike(3, 4);\n', dev)
        self.assertEqual(dev.count('bsxe_kmsg_dev('), 7)   # the prototype and six macros
        ker = self.edited_text(KMSG_PATHS['E-LKPI-KMSG-PR'])
        for level in ('EMERG', 'ALERT', 'CRIT', 'ERR', 'WARNING', 'NOTICE'):
            self.assertEqual(len(re.findall(r'\tbsxe_kmsg_log\(LOG_%s, pr_fmt\(fmt\), ##__VA_ARGS__\)\n' % level, ker)),
                             1, level)
            self.assertNotIn('\tlog(LOG_%s, pr_fmt(fmt), ##__VA_ARGS__)\n' % level, ker)
        self.assertIn('\tlog(LOG_INFO, pr_fmt(fmt), ##__VA_ARGS__)\n', ker)
        self.assertIn('#define\tprintk(...)\t\tprintf(__VA_ARGS__)\n', ker)
        self.assertNotIn('printf("WARNING', ker)
        self.assertEqual(ker.count('bsxe_kmsg_log(LOG_WARNING, "WARNING %s failed at %s:%d\\n",'), 2)
        self.assertIn('void bsxe_kmsg_log(int level, const char *fmt, ...);\n', ker)   # unchecked, as log(9) is
        # the definitions: same signatures, the old sink first, then the ring hook
        glue = re.sub(r'/\*.*?\*/', '', (KEXT / 'glue/xe/bsxe_kmsg.c').read_text(), flags=re.S)
        for sig, sink, hook in (('int bsxe_kmsg_dev(int level, device_t dev, const char *fmt, ...)\n{',
                                 'printf("%s: %s", who, buf);', 'bsxe_log_kmsg(level, who, buf);'),
                                ('void bsxe_kmsg_log(int level, const char *fmt, ...)\n{',
                                 'log(level, "%s", buf);', 'bsxe_log_kmsg(level, NULL, buf);')):
            body = glue[glue.index(sig):]
            body = body[:body.index('\n}\n')]
            self.assertLess(body.index('bsxe_vsnprintf(buf, sizeof(buf), fmt, ap);'), body.index(sink))
            self.assertLess(body.index(sink), body.index(hook))
        # the ring side never takes the ring lock where preemption is off (spin locks, LinuxKPI critical sections)
        svc = (KEXT / 'glue/xnu/service/ServiceLog.cpp').read_text()
        body = svc[svc.index('void logKmsg(int level, const char *who, const char *text) {'):]
        body = body[:body.index('\n}\n')]
        self.assertLess(body.index('if (!preemption_enabled()) {'), body.index('IOLockLock(gLogLock);'))
        self.assertIn('level > kKmsgMaxLevel) return;', body)
        # %pV: device_printf (dev_info, dev_printk) formats through bsxe_vsnprintf, as the two kmsg sinks do
        bus = self.edited_text(KMSG_PATHS['E-NMX-KMSG-PV'])
        body = bus[bus.index('int device_printf(device_t dev, const char *fmt, ...)\n{'):]
        body = body[:body.index('\n}\n')]
        self.assertIn('    bsxe_vsnprintf(buf, sizeof(buf), fmt, ap);\n', body)
        self.assertNotIn('    vsnprintf(', body)
        self.assertIn('int bsxe_vsnprintf(char *buf, size_t size, const char *fmt, va_list ap);\n', bus)
        self.assertIn('int bsxe_vsnprintf(char *buf, size_t size, const char *fmt, va_list ap)\n{',
                      (KEXT / 'glue/xe/bsxe_printf.c').read_text())

    def test_user_mappings_use_one_descriptor_per_physical_run(self):
        # HW2-WC-HANG: on x86 xnu only a single-range physical descriptor keeps kIOMapWriteCombineCache (contiguous
        # device pager, block-mapped with the object's WIMG); a multi-range one maps RAM write-back. The d2 user
        # mapping must build its descriptor the way the kernel vmap does (nmx_vm.cpp nmx_xnu_map_pages).
        import re
        devfs = (KEXT / 'glue/xnu/uapi/bsxe_devfs.cpp').read_text()
        body = devfs[devfs.index('extern "C" int nmx_xnu_map_user('):]
        body = body[:body.index('\n}\n')]
        calls = re.findall(r'withAddressRanges\(([^,]+),\s*([^,]+),', body)
        self.assertEqual(calls, [('&ranges[made]', '1')], calls)
        self.assertIn('IOMultiMemoryDescriptor::withDescriptors(parts, static_cast<UInt32>(n)', body)
        self.assertIn('cacheOption(cache)', body)
        self.assertIn('#include <IOKit/IOMultiMemoryDescriptor.h>', devfs)
        # every part is released once; the n == 1 descriptor keeps the extra reference the mapping needs
        self.assertIn('if (md != nullptr && n == 1) md->retain();', body)
        self.assertIn('for (size_t i = 0; i < made; i++) parts[i]->release();', body)
        self.assertLess(body.index('parts[i]->release()'), body.index('createMappingInTask(current_task()'))
        if vendored_tree_present():
            vm = (KEXT / 'shim/nullmoth/xnu/nmx_vm.cpp').read_text()
            pages = vm[vm.index('extern "C" void *nmx_xnu_map_pages('):]
            self.assertIn('withAddressRanges(&ranges[made], 1,', pages[:pages.index('\n}\n')])

    def test_state_dump_hook_is_cleared_on_remove(self):
        # REVIEW-1 R3-F5: xe_pci_remove unhooks the dump before teardown; the unhook only clears its own device
        import re
        dbg = 'shim/nullmoth/override/xe/nmx_xe_debug.c'
        pci = 'vendor/linux-6.14/drivers/gpu/drm/xe/xe_pci.c'
        if not vendored_tree_present():
            self.skipTest('kexts/BigSurfXe/{vendor,shim} not vendored yet (X1)')
        tmp = Path(tempfile.mkdtemp(prefix='fork-xe-dbg-'))
        self.addCleanup(shutil.rmtree, tmp)
        for rel in (dbg, pci):
            (tmp / rel).parent.mkdir(parents=True, exist_ok=True)
            shutil.copyfile(KEXT / rel, tmp / rel)
        rows = [e for e in self.edits if e.path in (dbg, pci)]
        only = tmp / 'edits.py'
        only.write_text('EDITS = [%s]\n' % ', '.join('Edit(%s)' % ', '.join(repr(v) for v in e) for e in rows))
        fx.apply(only, tmp)
        d = re.sub(r'/\*.*?\*/', '', (tmp / dbg).read_text(), flags=re.S)
        i = d.index('void nmx_xe_debug_unregister(struct xe_device *xe)\n{')
        body = d[i:d.index('\n}\n', i)]
        self.assertLess(d.index('void nmx_xe_debug_unregister(struct xe_device *xe);'), i)
        self.assertLess(body.index('if (nmx_xe != xe)\n\t\treturn;'), body.index('nmx_xnu_set_dump_hook(NULL);'))
        self.assertLess(body.index('nmx_xnu_set_dump_hook(NULL);'), body.index('nmx_xe = NULL;'))
        p = re.sub(r'/\*.*?\*/', '', (tmp / pci).read_text(), flags=re.S)
        i = p.index('static void xe_pci_remove(struct pci_dev *pdev)\n{')
        rm = p[i:p.index('\n}\n', i)]
        guard = rm.index('if (!xe)')
        call = rm.index('nmx_xe_debug_unregister(xe);')
        self.assertLess(guard, call)
        self.assertLess(call, rm.index('xe_device_remove(xe);'))
        self.assertEqual(p.count('nmx_xe_debug_unregister(xe);'), 1)
        self.assertEqual(p.count('nmx_xe_debug_register(xe);'), 1)   # E-NMX-27 itself

    def test_shim_anchor_against_vendored_copy(self):
        if not vendored_tree_present():
            self.skipTest('kexts/BigSurfXe/{vendor,shim} not vendored yet (X1)')
        res = [r for r in fx.survey(EDITS, work_root=KEXT) if r['details']['id'] in SHIM_IDS]
        self.assertEqual(len(res), len(SHIM_IDS))
        self.assertTrue(all(r['pass'] for r in res), res)

    def apply_round_trip(self, populate):
        tmp = Path(tempfile.mkdtemp(prefix='fork-xe-real-'))
        self.addCleanup(shutil.rmtree, tmp)
        work = tmp / 'src'
        for rel in sorted({e.path for e in self.edits}):
            dst = work / rel
            dst.parent.mkdir(parents=True, exist_ok=True)
            shutil.copyfile(populate(rel), dst)
        res = fx.apply(EDITS, work)
        self.assertEqual(len(res), len(self.groups))
        chk = fx.check(EDITS, work)
        self.assertEqual([r['details'] for r in chk if not r['pass']], [])
        snap = snapshot(work)
        with self.assertRaises(fx.ForkError):
            fx.apply(EDITS, work)
        self.assertEqual(snapshot(work), snap)

    def test_full_apply_on_refs_data_copy(self):
        # refs for every file that has a refs counterpart; the generated linux_rcu.c only exists vendored
        # NullMoth-Xe-patched shim files (provenance `patched` column) differ from their d96eaca refs text: vendored
        patched = set()
        for row in (KEXT / 'provenance.tsv').read_text().splitlines()[1:]:
            cols = row.split('\t')
            if len(cols) > 8 and cols[0].startswith('shim/') and cols[8] not in ('', '-'):
                patched.add(cols[0])

        def source(rel):
            p = refs_file(rel)
            return p if p.is_file() and rel not in patched else KEXT / rel
        missing = [e.path for e in self.edits if not source(e.path).is_file()]
        if missing:
            self.skipTest('source not available: %s' % missing[0])
        self.apply_round_trip(source)

    def test_full_apply_on_vendored_copy(self):
        if not vendored_tree_present():
            self.skipTest('kexts/BigSurfXe/{vendor,shim} not vendored yet (X1)')
        self.apply_round_trip(lambda rel: KEXT / rel)


if __name__ == '__main__':
    unittest.main(verbosity=2)
