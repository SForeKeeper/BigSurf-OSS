"""Exercise BigSurfXe's waitboost (#109 O6). Run: python3 -I tools/tests/test_xe_boost.py

glue/xe/bsxe_boost.c is compiled as is with the host doubles in kexts/BigSurfXe/tests/boost (a manual clock, the
delayed work, the GuC PC setter) and driven with recorded GPU times per frame.
"""
import os
import subprocess
import tempfile
import unittest
from pathlib import Path

ROOT = Path(__file__).resolve().parents[2]
BASE = ROOT / 'kexts/BigSurfXe/tests/boost'


class Boost(unittest.TestCase):
    def test_decisions_and_lifetime(self):
        with tempfile.TemporaryDirectory() as d:
            exe = Path(d) / 'Boost'
            subprocess.run(['clang', '-std=gnu11', '-g', '-fsanitize=address,undefined', '-fno-sanitize-recover=all',
                            '-Wall', '-Wextra', '-Werror', '-Wno-unused-function', '-I' + str(BASE / 'stubs'),
                            '-I' + str(ROOT / 'kexts/BigSurfXe/glue/include'), str(BASE / 'BoostTests.c'),
                            '-o', str(exe)], check=True)
            r = subprocess.run([str(exe)], capture_output=True, text=True, timeout=120,
                               env=dict(os.environ, ASAN_OPTIONS='detect_leaks=0'))
            self.assertEqual(r.returncode, 0, r.stdout + r.stderr)
            self.assertIn('boost all PASS', r.stdout)


if __name__ == '__main__':
    unittest.main(verbosity=2)
