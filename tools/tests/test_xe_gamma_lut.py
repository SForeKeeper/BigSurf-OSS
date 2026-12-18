"""#604: Linux's own colour code (icl_gamma_mode, icl_load_luts, icl_read_luts) with the bridge's gamma table.

kexts/BigSurfXe/tests/kms/gamma/predict_gamma.py pastes the vendored intel_color.c functions a 1024-entry table
reaches on display 20 and the bridge's table fill into GammaLut.c: the 10-bit mode with post-CSC gamma (8-bit for
256 entries, none for off), the size rule, the load's 1033-register budget and palette contents, Linux's readout of
them, and that the bridge's plane-less colour commit is loaded by Linux's vblank work while a DSB flip would not be.
Run: python3 -I tools/tests/test_xe_gamma_lut.py
"""
import os
import subprocess
import sys
import unittest
from pathlib import Path

ROOT = Path(__file__).resolve().parents[2]
HARNESS = ROOT / 'kexts/BigSurfXe/tests/kms/gamma/predict_gamma.py'


class GammaLut(unittest.TestCase):
    def test_linux_gamma_load_and_readout(self):
        r = subprocess.run([sys.executable, '-I', str(HARNESS)], capture_output=True, text=True,
                           env=dict(os.environ, PYTHONDONTWRITEBYTECODE='1'))
        self.assertEqual(r.returncode, 0, (r.stdout + r.stderr)[-4000:])
        self.assertIn('gamma lut PASS', r.stdout)


if __name__ == '__main__':
    unittest.main()
