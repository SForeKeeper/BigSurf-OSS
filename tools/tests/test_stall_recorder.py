"""tools/stall-recorder/stall_core.h, the #502 recorder's detection, compiled with its C tests (python3 -I)."""
import subprocess
import tempfile
import unittest
from pathlib import Path

SRC = Path(__file__).resolve().parents[1] / 'stall-recorder'


class StallCoreTests(unittest.TestCase):
    def test_thresholds_ring_wraparound_and_restarts(self):
        with tempfile.TemporaryDirectory() as d:
            exe = Path(d) / 'stall-core-tests'
            subprocess.run(['clang', '-std=gnu17', '-Wall', '-Wextra', '-Werror', '-fsanitize=address,undefined',
                            '-I', str(SRC), str(SRC / 'tests/StallCoreTests.c'), '-o', str(exe)], check=True)
            out = subprocess.run([str(exe)], check=True, capture_output=True, text=True).stdout
            self.assertIn('StallCoreTests OK', out)


if __name__ == '__main__':
    unittest.main()
