"""userspace/BigSurfWatchdog/tdr_spool.h, bigsurf-heartbeat's #728 capture collection, with its C tests (python3 -I)."""
import subprocess
import tempfile
import unittest
from pathlib import Path

SRC = Path(__file__).resolve().parents[2] / 'userspace' / 'BigSurfWatchdog'


class TdrSpoolTests(unittest.TestCase):
    def test_write_then_clear_failed_write_and_bound(self):
        with tempfile.TemporaryDirectory() as d:
            exe = Path(d) / 'tdr-spool-tests'
            work = Path(d) / 'spool'
            work.mkdir()
            subprocess.run(['clang', '-std=c11', '-Wall', '-Wextra', '-Werror', '-fsanitize=address,undefined',
                            '-I', str(SRC), str(SRC / 'tests/TdrSpoolTests.c'), '-o', str(exe)], check=True)
            out = subprocess.run([str(exe), str(work)], check=True, capture_output=True, text=True).stdout
            self.assertIn('TdrSpoolTests OK', out)


if __name__ == '__main__':
    unittest.main()
