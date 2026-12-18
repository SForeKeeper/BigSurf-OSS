"""#128 X6e: Linux's own DIP writers (hsw_write_infoframe, intel_dp_set_infoframes) with the bridge's EDR SDP.

kexts/BigSurfXe/tests/kms/sdp/predict_sdp.py pastes the vendored intel_hdmi.c and intel_dp.c functions into
SdpWrite.c and runs the glue's calls on transcoder B with the PPS SDP enabled (DSC): the register sequence and
budget, the GMP readback, Linux's enable/fastset and disable against the GMP and PPS enables.
Run: python3 -I tools/tests/test_xe_sdp_write.py
"""
import os
import subprocess
import sys
import unittest
from pathlib import Path

ROOT = Path(__file__).resolve().parents[2]
HARNESS = ROOT / 'kexts/BigSurfXe/tests/kms/sdp/predict_sdp.py'


class SdpWrite(unittest.TestCase):
    def test_linux_gmp_write_with_pps(self):
        r = subprocess.run([sys.executable, '-I', str(HARNESS)], capture_output=True, text=True,
                           env=dict(os.environ, PYTHONDONTWRITEBYTECODE='1'))
        self.assertEqual(r.returncode, 0, (r.stdout + r.stderr)[-4000:])
        self.assertNotIn('linux WARN', r.stdout)


if __name__ == '__main__':
    unittest.main()
