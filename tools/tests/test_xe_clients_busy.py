"""#1050: BigSurfXe's GPU busy-time readers (per DRM file and the device's sum that survives a client's exit).

kexts/BigSurfXe/tests/busy/ClientsBusyTests.c gets the busy-time functions of glue/xnu/uapi/bsxe_clients.c as they
are (the file's constants and locks, bsxe_cl_files, bsxe_cl_update, and everything from bsxe_cl_class_hz to the end),
against doubles of xe's file list, queue xarrays and context timestamps.
Run: python3 -I tools/tests/test_xe_clients_busy.py
"""
import os
import subprocess
import tempfile
import unittest
from pathlib import Path

ROOT = Path(__file__).resolve().parents[2]
KEXT = ROOT / 'kexts/BigSurfXe'


def between(text, start, end=None):
    first = text.index(start)
    return text[first:text.index(end, first) if end else len(text)]


class ClientsBusy(unittest.TestCase):
    def test_readings(self):
        src = (KEXT / 'glue/xnu/uapi/bsxe_clients.c').read_text()
        body = '\n'.join([
            between(src, '/* The text read holds at most this many files', '/* xe_drm_client.c any_engine'),
            between(src, "/* The device's open files, a reference each", '/* Fills buf (size bytes'),
            between(src, '/* The reference clock that counts a class'),
        ])
        self.assertNotIn('#include', body)
        text = (KEXT / 'tests/busy/ClientsBusyTests.c').read_text()
        self.assertIn('// ACTUAL_CLIENTS_BUSY', text)
        with tempfile.TemporaryDirectory() as d:
            path, exe = Path(d) / 'busy.c', Path(d) / 'busy'
            path.write_text(text.replace('// ACTUAL_CLIENTS_BUSY', body))
            subprocess.run(['xcrun', 'clang', '-std=gnu11', '-g', '-Wall', '-Wextra', '-Werror', '-Wno-unused-function',
                            '-fsanitize=address,undefined', '-fno-sanitize-recover=all',
                            '-I' + str(KEXT / 'glue/include'), str(path), '-o', str(exe)],
                           check=True, env=dict(os.environ, TMPDIR=d))
            r = subprocess.run([str(exe)], capture_output=True, text=True, timeout=120,
                               env=dict(os.environ, ASAN_OPTIONS='detect_leaks=0'))
        self.assertEqual(r.returncode, 0, r.stdout + r.stderr)
        self.assertIn('clients-busy all PASS', r.stdout)


if __name__ == '__main__':
    unittest.main(verbosity=2)
