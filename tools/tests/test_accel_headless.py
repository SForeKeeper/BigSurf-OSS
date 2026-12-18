"""Run the actual explicit-provider headless probe against fake IOKit."""
from pathlib import Path
import json
import subprocess
import tempfile
import unittest
ROOT = Path(__file__).resolve().parents[2]

class HeadlessTests(unittest.TestCase):
    def test_provider_config_query_and_cleanup(self):
        src = ROOT / 'userspace/BigSurfXe'
        with tempfile.TemporaryDirectory() as tmp:
            binary = Path(tmp) / 'headless'
            subprocess.run(['xcrun', 'clang', '-std=c17', '-Wall', '-Wextra', '-Werror',
                            '-fsanitize=address,undefined', '-I' + str(src / 'tests/headless-stubs'),
                            str(src / 'bundle/headless.c'), str(src / 'tests/HeadlessTests.c'), '-o', str(binary)], check=True)
            for scenario in range(9):
                with self.subTest(scenario=scenario):
                    result = subprocess.run([str(binary), str(scenario)], capture_output=True, text=True, check=True)
                    if scenario == 0:
                        self.assertEqual(json.loads(result.stdout), {'provider': 'BigSurfAccel', 'config': 'ab' * 64, 'query_size': 128})
                    else:
                        self.assertEqual(result.stdout, '')

if __name__ == '__main__': unittest.main()
