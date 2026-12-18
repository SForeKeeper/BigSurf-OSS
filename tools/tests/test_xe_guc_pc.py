"""#109 O2: the fork-edited GuC PC start (E-PC-1 to E-PC-4) on a small MMIO/forcewake/CT double; O6: the
minimum-frequency setter the waitboost calls, and its re-application across a GT restart; #1041: the runtime
standby's per-GT idle readout (bsxe_standby_gt of glue/xe/bsxe_xe_hooks.c) on the same double; #1045: the GT
frequency readouts of glue/stages/bsxe_stage_xe.c (bsxe_sx_gt_freq and the debug.bigsurfxe_gt_freq sample).

kexts/BigSurfXe/tests/gucpc/GucPcTests.c gets the fork-edited xe_guc_pc.c (from the register defines to
xe_guc_pc_stop, inclusive), xe_gt_idle_enable_c6/disable_c6, struct xe_guc_pc and the E-PC-1 line of xe_pci.c, with the register
defines it uses taken from regs/xe_gt_regs.h and regs/xe_regs.h.
Run: python3 -I tools/tests/test_xe_guc_pc.py
"""
import importlib.util
import os
import re
import subprocess
import tempfile
import unittest
from pathlib import Path

ROOT = Path(__file__).resolve().parents[2]
KEXT = ROOT / 'kexts/BigSurfXe'
XE = 'vendor/linux-6.14/drivers/gpu/drm/xe/'
BASE = KEXT / 'tests/gucpc'
REGS = ['MTL_MIRROR_TARGET_WP1', 'MTL_CAGF_MASK', 'MTL_CC_MASK', 'RPNSWREQ', 'REQ_RATIO_MASK', 'RP_CONTROL',
        'RPSWCTL_MASK', 'RPSWCTL_ENABLE', 'RPSWCTL_DISABLE', 'RC_CONTROL', 'RC_CTL_HW_ENABLE', 'RC_CTL_TO_MODE',
        'RC_CTL_RC6_ENABLE', 'RC_STATE', 'RC_IDLE_HYSTERSIS', 'MTL_MEDIA_MC6', 'GT_CORE_STATUS', 'RCN_MASK', 'GT_C0',
        'GT_C6', 'GT_GFX_RC6', 'MTL_RP_STATE_CAP', 'MTL_GT_RPA_FREQUENCY', 'MTL_GT_RPE_FREQUENCY',
        'MTL_MEDIAP_STATE_CAP', 'MTL_RPN_CAP_MASK', 'MTL_RP0_CAP_MASK', 'MTL_MPA_FREQUENCY', 'MTL_RPA_MASK',
        'MTL_MPE_FREQUENCY', 'MTL_RPE_MASK', 'PVC_RP_STATE_CAP', 'GT0_PERF_LIMIT_REASONS_MASK', 'POWER_LIMIT_2_MASK']

spec = importlib.util.spec_from_file_location('fork_xe', ROOT / 'tools/fork-xe.py')
fx = importlib.util.module_from_spec(spec)
spec.loader.exec_module(fx)


def edited(rel):
    text = (KEXT / rel).read_text()
    for e in fx.load(KEXT / 'fork_edits.py'):
        if e.path == rel:
            text, _ = fx._apply_one(text, e)
    return text


def between(text, start, end, include_end=False):
    a = text.index(start)
    b = text.index(end, a)
    return text[a:b + (len(end) if include_end else 0)]


def regs():
    text = (KEXT / XE / 'regs/xe_gt_regs.h').read_text() + (KEXT / XE / 'regs/xe_regs.h').read_text()
    lines = []
    for name in REGS:
        found = re.findall(r'^#define\s+%s\s+.*$' % name, text, re.M)
        if len(found) != 1:
            raise AssertionError('register define %s: %d matches' % (name, len(found)))
        lines.append(found[0])
    return '\n'.join(lines)


class GucPc(unittest.TestCase):
    def test_start_levels_and_fallback(self):
        pc = edited(XE + 'xe_guc_pc.c')
        for marker in ('BigSurf E-PC-2', 'BigSurf E-PC-3', 'BigSurf E-PC-4'):
            self.assertIn(marker, pc)
        pci = edited(XE + 'xe_pci.c')
        line = re.findall(r'^\txe->info\.skip_guc_pc = .*BigSurf E-PC-1.*$', pci, re.M)
        self.assertEqual(len(line), 1)
        replacements = {
            '// ACTUAL_REGS': regs(),
            '// ACTUAL_PC_TYPES': between((KEXT / XE / 'xe_guc_pc_types.h').read_text(), 'struct xe_guc_pc {', '\n};\n',
                                          True),
            '// ACTUAL_GT_IDLE_C6': between(edited(XE + 'xe_gt_idle.c'), 'void xe_gt_idle_enable_c6(',
                                            '\txe_mmio_write32(&gt->mmio, RC_STATE, 0);\n}\n', True),
            '// ACTUAL_GUC_PC': between(pc, '#define MCHBAR_MIRROR_BASE_SNB', '/**\n * xe_guc_pc_fini_hw'),
            '// ACTUAL_E_PC_1': line[0],
            '// ACTUAL_STANDBY_GT': between((KEXT / 'glue/xe/bsxe_xe_hooks.c').read_text(),
                                            'static void bsxe_standby_gt(',
                                            '\txe_force_wake_put(gt_to_fw(gt), fw_ref);\n}\n', True),
            '// ACTUAL_GT_SAMPLE': between((KEXT / 'glue/stages/bsxe_stage_xe.c').read_text(),
                                          '#define BSXE_SX_FREQ(raw_)', 'int bsxe_sx_gt_read(unsigned int id'),
            '// ACTUAL_STANDBY_C6': between((KEXT / 'glue/stages/bsxe_stage_xe.c').read_text(),
                                            '#define BSXE_STANDBY_RC_HYSTERESIS',
                                            '\t\tif (host_freq && pc->rp0_freq)\n\t\t\tbsxe_sx_set_cur_freq(gt, pc->rp0_freq);\n\t}\n}\n',
                                            True),
        }
        with tempfile.TemporaryDirectory() as d:
            text = (BASE / 'GucPcTests.c').read_text()
            for key, value in replacements.items():
                self.assertIn(key, text)
                text = text.replace(key, value)
            src = Path(d) / 'GucPcTests.c'
            src.write_text(text)
            exe = Path(d) / 'gucpc'
            r = subprocess.run(['xcrun', 'clang', '-std=gnu11', '-g', '-Wall', '-Wextra', '-Werror',
                                '-Wno-unused-function', '-Wno-unused-parameter', '-Wno-unused-but-set-variable',
                                '-Wno-sign-compare', '-fsanitize=address,undefined', '-fno-sanitize-recover=all',
                                '-I' + str(BASE / 'stubs'), '-I' + str(KEXT / XE),
                                '-I' + str(ROOT / 'kexts/BigSurfPower'), '-I' + str(KEXT / 'glue/stages'), str(src), '-o', str(exe)],
                               capture_output=True, text=True)
            self.assertEqual(r.returncode, 0, r.stderr[-4000:])
            r = subprocess.run([str(exe)], capture_output=True, text=True, timeout=120,
                               env=dict(os.environ, ASAN_OPTIONS='detect_leaks=0'))
            self.assertEqual(r.returncode, 0, (r.stdout + r.stderr)[-4000:])
            self.assertIn('guc pc PASS', r.stdout)


if __name__ == '__main__':
    unittest.main(verbosity=2)
