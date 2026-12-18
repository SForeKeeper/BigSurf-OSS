"""#100 D4a item 1: the forked xe_query.c answers DRM_XE_DEVICE_QUERY_ENGINE_CYCLES as ANV issues it (clockid 1).
Run: python3 -I tools/tests/test_xe_query_engine_cycles.py
"""
import importlib.util
import re
import subprocess
import tempfile
import unittest
from pathlib import Path

ROOT = Path(__file__).resolve().parents[2]
KEXT = ROOT / 'kexts/BigSurfXe'
QUERY = 'vendor/linux-6.14/drivers/gpu/drm/xe/xe_query.c'
CLOCK_HEADERS = ['shim/nullmoth/bsdcompat/include/sys/time.h', 'shim/nullmoth/override/xe/nmx_xe_compat.h']

spec = importlib.util.spec_from_file_location('fork_xe', ROOT / 'tools/fork-xe.py')
fx = importlib.util.module_from_spec(spec)
spec.loader.exec_module(fx)


def edited(rel):
    text = (KEXT / rel).read_text()
    for e in fx.load(KEXT / 'fork_edits.py'):
        if e.path == rel:
            text, _ = fx._apply_one(text, e)
    return text


def between(text, start, end):
    a = text.index(start)
    return text[a:text.index(end, a)]


class EngineCycles(unittest.TestCase):
    def test_anv_engine_cycles_query(self):
        q = edited(QUERY)
        code = between(q, 'static const enum xe_engine_class user_to_xe_engine_class[]', 'static size_t') + \
            between(q, 'typedef u64 (*__ktime_func_t)(void);', 'static int query_engines(')
        clocks = '\n'.join(m for rel in CLOCK_HEADERS
                           for m in re.findall(r'^#define CLOCK_\w+ \d+$', (KEXT / rel).read_text(), re.M))
        with tempfile.TemporaryDirectory() as d:
            src = Path(d) / 'EngineCyclesTests.c'
            src.write_text((KEXT / 'tests/uapi/EngineCyclesTests.c').read_text()
                           .replace('// ACTUAL_CLOCK_IDS', clocks).replace('// ACTUAL_XE_QUERY', code))
            exe = Path(d) / 'engine_cycles'
            r = subprocess.run(['xcrun', 'clang', '-std=gnu11', '-g', '-Wall', '-Werror', '-Wno-unused-function',
                                '-fsanitize=address,undefined', '-fno-sanitize-recover=all',
                                '-I' + str(ROOT / 'userspace/BigSurfXe/include/uapi'), str(src), '-o', str(exe)],
                               capture_output=True, text=True)
            self.assertEqual(r.returncode, 0, r.stderr[-4000:])
            r = subprocess.run([str(exe)], capture_output=True, text=True, timeout=60)
            self.assertEqual(r.returncode, 0, r.stdout[-2000:] + r.stderr[-2000:])
            self.assertIn('engine cycles PASS', r.stdout)


if __name__ == '__main__':
    unittest.main()
