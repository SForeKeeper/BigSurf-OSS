"""Compile the production event-machine initializer against a family test double."""
from pathlib import Path
import subprocess
import tempfile
import unittest

ROOT = Path(__file__).resolve().parents[2]


class EventMachineTests(unittest.TestCase):
    def test_initializer(self):
        source = ROOT / 'kexts/BigSurfAccel'
        with tempfile.TemporaryDirectory() as tmp:
            binary = Path(tmp) / 'event-machine'
            subprocess.run(['xcrun', 'clang++', '-std=c++17', '-Wall', '-Wextra', '-Werror',
                            '-fsanitize=address,undefined', '-fno-sanitize-recover=all',
                            '-I' + str(source / 'tests/event-stubs'), str(source / 'tests/EventMachineTests.cpp'),
                            '-o', str(binary)], check=True, capture_output=True, text=True)
            result = subprocess.run([str(binary)], check=True, capture_output=True, text=True)
            self.assertIn('"suite":"accel-event-machine"', result.stdout)


if __name__ == '__main__':
    unittest.main()
