"""#625 / #728: the job-timeout capture (Linux's devcoredump set) on the host.

kexts/BigSurfXe/tests/tdr/TdrCaptureTests.c gets glue/xe/bsxe_tdr_capture.c without its includes and the register
offsets of the vendored regs/xe_engine_regs.h and regs/xe_gt_regs.h, and runs phase 1 (the TDR), the verdict and
phase 2 (the deferred BO read) against register, LRC, VM and BO doubles with operation-count budgets.
Run: python3 -I tools/tests/test_xe_tdr_capture.py
"""
import os
import re
import subprocess
import tempfile
import unittest
from pathlib import Path

ROOT = Path(__file__).resolve().parents[2]
KEXT = ROOT / 'kexts/BigSurfXe'
XE = KEXT / 'vendor/linux-6.14/drivers/gpu/drm/xe'
BASE = KEXT / 'tests/tdr'
CAPTURE = KEXT / 'glue/xe/bsxe_tdr_capture.c'

REGS = ('RING_HWSTAM', 'RING_HWS_PGA', 'RING_HEAD', 'RING_TAIL', 'RING_CTL', 'RING_MI_MODE', 'RING_MODE',
        'RING_ESR', 'RING_EMR', 'RING_EIR', 'RING_IMR', 'RING_IPEHR', 'RING_INSTDONE', 'INDIRECT_RING_STATE',
        'RING_ACTHD', 'RING_ACTHD_UDW', 'RING_BBADDR', 'RING_BBADDR_UDW', 'RING_START', 'RING_START_UDW',
        'RING_DMA_FADD', 'RING_DMA_FADD_UDW', 'RING_EXECLIST_STATUS_LO', 'RING_EXECLIST_STATUS_HI',
        'RING_EXECLIST_SQ_CONTENTS_LO', 'RING_EXECLIST_SQ_CONTENTS_HI', 'RCU_MODE', 'FORCEWAKE_GT')


def without_includes(text):
    return '\n'.join('' if line.startswith('#include ') else line for line in text.splitlines())


def register_defines():
    text = (XE / 'regs/xe_engine_regs.h').read_text() + (XE / 'regs/xe_gt_regs.h').read_text()
    out = []
    for name in REGS:
        m = re.search(rf'^#define {name}(\(base\))?\s+(XE_REG\(.*\))\s*$', text, re.M)
        if not m:
            raise AssertionError(name)
        out.append(f'#define {name}{m.group(1) or ""} {m.group(2)}')
    return '\n'.join(out)


class TdrCapture(unittest.TestCase):
    def test_killed_bit_is_xe_guc_submit(self):
        text = (XE / 'xe_guc_submit.c').read_text()
        self.assertRegex(text, r'#define EXEC_QUEUE_STATE_KILLED\s+\(1 << 7\)')
        self.assertIn('#define BSXE_EXEC_QUEUE_STATE_KILLED\t(1 << 7)', CAPTURE.read_text())

    def test_capture(self):
        text = (BASE / 'TdrCaptureTests.c').read_text()
        for key, value in (('// ACTUAL_REGS', register_defines()),
                           ('// ACTUAL_CAPTURE', without_includes(CAPTURE.read_text()))):
            self.assertIn(key, text)
            text = text.replace(key, value)
        with tempfile.TemporaryDirectory() as d:
            src = Path(d) / 'TdrCaptureTests.c'
            src.write_text(text)
            exe = Path(d) / 'tdr-capture'
            r = subprocess.run(['xcrun', 'clang', '-std=gnu11', '-g', '-Wall', '-Wextra', '-Werror',
                                '-Wno-unused-function', '-Wno-unused-parameter', '-Wno-gnu-folding-constant',
                                '-fsanitize=address,undefined', '-fno-sanitize-recover=all',
                                '-I', str(KEXT / 'glue/include'), str(src), '-o', str(exe)], capture_output=True, text=True)
            self.assertEqual(r.returncode, 0, r.stderr[-6000:])
            r = subprocess.run([str(exe)], capture_output=True, text=True, timeout=60,
                               env=dict(os.environ, ASAN_OPTIONS='detect_leaks=0'))
            self.assertEqual(r.returncode, 0, (r.stdout + r.stderr)[-6000:])
            self.assertIn('tdr-capture PASS', r.stdout)


if __name__ == '__main__':
    unittest.main()
