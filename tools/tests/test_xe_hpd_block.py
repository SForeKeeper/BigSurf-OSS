"""#127 X4: Linux's HPD pulse dispatch with E-DISP-HPDBLOCK (the port's pulse handler blocked during link training).

kexts/BigSurfXe/tests/kms/lt/predict_hpd.py pastes the forked intel_hpd_irq_handler, i915_digport_work_func,
intel_hpd_trigger_irq, the block helpers and intel_dp_start_link_train / intel_dp_stop_link_train into HpdBlock.c:
a short pulse raised during training is not handled while training runs (no LTTPR mode write from
intel_dp_get_dpcd mid-training), is handled exactly once after stop_link_train, and the pin is not left blocked.
Run: python3 -I tools/tests/test_xe_hpd_block.py
"""
import os
import subprocess
import sys
import unittest
from pathlib import Path

ROOT = Path(__file__).resolve().parents[2]
HARNESS = ROOT / 'kexts/BigSurfXe/tests/kms/lt/predict_hpd.py'


class HpdBlock(unittest.TestCase):
    def test_short_pulse_deferred_past_training(self):
        r = subprocess.run([sys.executable, '-I', str(HARNESS)], capture_output=True, text=True,
                           env=dict(os.environ, PYTHONDONTWRITEBYTECODE='1'))
        self.assertEqual(r.returncode, 0, (r.stdout + r.stderr)[-4000:])
        self.assertIn('hpd block PASS', r.stdout)


if __name__ == '__main__':
    unittest.main()
