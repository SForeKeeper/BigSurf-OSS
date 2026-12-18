"""Compile the real inactive presentation callback and copy against host doubles."""
import os
from pathlib import Path
import subprocess
import tempfile
import unittest
ROOT = Path(__file__).resolve().parents[2]
class PresentationTests(unittest.TestCase):
    def test_callback(self):
        with tempfile.TemporaryDirectory() as tmp:
            source = ROOT / 'kexts/BigSurfAccel'
            binary = Path(tmp) / 'presentation'
            subprocess.run(['xcrun', 'clang++', '-std=c++17', '-Wall', '-Wextra', '-Werror',
                '-fsanitize=address,undefined', '-fno-sanitize-recover=all',
                '-I' + str(source / 'tests/presentation-stubs'), '-I' + str(source / 'vendor/wtl'), str(source / 'tests/PresentationTests.cpp'),
                str(source / 'src/ScanoutCopy.cpp'), '-o', str(binary)], check=True)
            run = subprocess.run([str(binary)], capture_output=True, text=True, check=False,
                env=dict(os.environ, ASAN_OPTIONS='detect_leaks=0'))
            self.assertEqual(run.returncode, 0, run.stdout + run.stderr)
            self.assertIn('"FAIL":0', run.stdout)
            self.assertRegex(run.stdout, r'"PASS":[1-9][0-9]*')
            self.assertIn("cases: callback-cleanup full-buffer unequal-pitch boundaries completion endpoint-gate legacy-swap write-fence flip gt-freq", run.stdout)
            print(run.stdout, end="")
if __name__ == '__main__': unittest.main()
