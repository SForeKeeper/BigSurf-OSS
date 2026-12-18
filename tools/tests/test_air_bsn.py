"""Frontend library C ABI, plugin contract adapter and container (#105 N6.1): runs bigsurf-bsn-tests, which
build_cpu.py builds beside bigsurf-cpu (BIGSURF_BSN_TESTS names it)."""
import os
from pathlib import Path
import subprocess
import unittest

EXE = os.environ.get('BIGSURF_BSN_TESTS')


@unittest.skipUnless(EXE, 'set BIGSURF_BSN_TESTS to build/<stage>/mesa/src/bigsurf/bigsurf-bsn-tests')
class BsnTests(unittest.TestCase):
    def test_adapter_container_and_refusals(self):
        run = subprocess.run([str(Path(EXE))], capture_output=True, text=True, timeout=120)
        self.assertEqual(run.returncode, 0, run.stderr)


if __name__ == '__main__':
    unittest.main()
