"""Exercise BigSurfXe's per-IOSurface write-fence table. Run: python3 -I tools/tests/test_xe_surface_fence.py

glue/xnu/uapi/bsxe_surface_fence.c is compiled as is with the host doubles of dma_fence and the syncobj lookup in
kexts/BigSurfXe/tests/surface-fence.
"""
import os
import subprocess
import tempfile
import unittest
from pathlib import Path

ROOT = Path(__file__).resolve().parents[2]
BASE = ROOT / 'kexts/BigSurfXe/tests/surface-fence'


class SurfaceFence(unittest.TestCase):
    def test_table_and_waits(self):
        with tempfile.TemporaryDirectory() as d:
            exe = Path(d) / 'SurfaceFence'
            subprocess.run(['clang', '-std=gnu11', '-g', '-fsanitize=address,undefined', '-fno-sanitize-recover=all',
                            '-Wall', '-Werror', '-I' + str(BASE / 'stubs'),
                            '-I' + str(ROOT / 'kexts/BigSurfXe/glue/include'), str(BASE / 'SurfaceFenceTests.c'),
                            '-o', str(exe)], check=True)
            r = subprocess.run([str(exe)], capture_output=True, text=True,
                               env=dict(os.environ, ASAN_OPTIONS='detect_leaks=0'))
            self.assertEqual(r.returncode, 0, r.stdout + r.stderr)
            self.assertIn('surface fence all PASS', r.stdout)


if __name__ == '__main__':
    unittest.main(verbosity=2)
