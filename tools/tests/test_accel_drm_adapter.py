"""Compile the real D3.5 adapter and core against a minimal fake IOKit (no hardware)."""
import os
from pathlib import Path
import subprocess
import tempfile
import unittest

ROOT = Path(__file__).resolve().parents[2]

class AdapterTests(unittest.TestCase):
    def test_adapter(self):
        with tempfile.TemporaryDirectory() as tmp:
            binary = Path(tmp) / 'adapter'
            source = ROOT / 'kexts/BigSurfAccel/tests'
            core = ROOT / 'kexts/BigSurfXe/glue/core'
            subprocess.run(['xcrun', 'clang++', '-std=c++17', '-Wall', '-Wextra', '-Werror',
                            '-fsanitize=address,undefined', '-fno-sanitize-recover=all',
                            '-I' + str(source / 'stubs'), '-I' + str(core), '-I' + str(core.parent / 'include'),
                            str(source / 'DrmAdapterTests.cpp'), str(core / 'DrmClientCore.cpp'),
                            '-o', str(binary)], check=True)
            result = subprocess.run([str(binary)], capture_output=True, text=True, check=True,
                                    env=dict(os.environ, ASAN_OPTIONS='detect_leaks=0'))
            self.assertIn('"FAIL":0', result.stdout)

if __name__ == '__main__':
    unittest.main()
