"""userspace/BigSurfField (#881, #872, #877): the recorder's snapshot executor, limiter, retention and scrub, and
the window sampler and telemetry cores with their operation budgets, compiled with their C++ tests against doubles
(python3 -I)."""
import subprocess
import sys
import tempfile
import unittest
from pathlib import Path

ROOT = Path(__file__).resolve().parents[2]


class FieldRecorderTests(unittest.TestCase):
    def test_executor_limiter_retention_scrub(self):
        with tempfile.TemporaryDirectory() as d:
            r = subprocess.run([sys.executable, '-I', str(ROOT / 'userspace/BigSurfField/build.py'), 'test',
                                '--output', str(Path(d) / 'out')], capture_output=True, text=True)
            self.assertEqual(r.returncode, 0, r.stdout + r.stderr)
            self.assertIn('FieldTests OK', r.stdout)
            self.assertIn('WindowTests OK', r.stdout)


if __name__ == '__main__':
    unittest.main()
