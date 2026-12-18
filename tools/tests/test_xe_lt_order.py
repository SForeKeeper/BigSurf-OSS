"""#127 X4: Linux's end of link training with E-DISP-LTCLEAR (the DPRX training pattern cleared before idle).

kexts/BigSurfXe/tests/kms/lt/predict_lt.py pastes the forked intel_dp_link_train_all_phys,
intel_dp_128b132b_link_train and intel_dp_stop_link_train into LtOrder.c: DPCD 0x102 = 0 is written once, after
the DPRX phy's training and before the source's idle pattern (with and without an LTTPR, and when a phy fails),
at the end of 128b/132b training, and never from stop_link_train, as mainline does.
Run: python3 -I tools/tests/test_xe_lt_order.py
"""
import os
import subprocess
import sys
import unittest
from pathlib import Path

ROOT = Path(__file__).resolve().parents[2]
HARNESS = ROOT / 'kexts/BigSurfXe/tests/kms/lt/predict_lt.py'


class LtOrder(unittest.TestCase):
    def test_dprx_pattern_cleared_before_idle(self):
        r = subprocess.run([sys.executable, '-I', str(HARNESS)], capture_output=True, text=True,
                           env=dict(os.environ, PYTHONDONTWRITEBYTECODE='1'))
        self.assertEqual(r.returncode, 0, (r.stdout + r.stderr)[-4000:])
        self.assertIn('lt order PASS', r.stdout)


if __name__ == '__main__':
    unittest.main()
