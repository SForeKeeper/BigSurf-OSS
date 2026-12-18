"""#741: the shim mutex hold and wait readout. Run: python3 -I tools/tests/test_xe_stall.py

nmx_lock.c's mutex functions (fork edits applied, and the pristine text as the control) and glue/xe/bsxe_stall.c
are compiled with the doubles in kexts/BigSurfXe/tests/stall. A 3.1 ms hold and a 2.5 ms contended wait reach
the stall table with their thread, call site and the lock's name; the pristine lock records nothing.
"""
import importlib.util
import re
import subprocess
import tempfile
import unittest
from pathlib import Path

ROOT = Path(__file__).resolve().parents[2]
KEXT = ROOT / 'kexts/BigSurfXe'
BASE = KEXT / 'tests/stall'
LOCK_C = 'shim/nullmoth/bsdcompat/src/nmx_lock.c'
MUTEX_H = 'shim/nullmoth/bsdcompat/include/sys/_mutex.h'

spec = importlib.util.spec_from_file_location('fork_xe', ROOT / 'tools/fork-xe.py')
fx = importlib.util.module_from_spec(spec)
spec.loader.exec_module(fx)


def edited(path, on):
    text = (KEXT / path).read_text()
    if on:
        for e in fx.load(KEXT / 'fork_edits.py'):
            if e.path == path:
                text, _ = fx._apply_one(text, e)
    return text


def sources(on):
    lock = edited(LOCK_C, on)
    head = lock[lock.index('#define CUR_XNU'):lock.index('static void lock_object_init(')]
    body = lock[lock.index('static void lock_object_init('):lock.index('int nmx_mtx_owned(')]
    mutex = edited(MUTEX_H, on)
    # the struct ends at the first '};' in column 0: its union member closes with an indented '};'
    return mutex[mutex.index('struct mtx {'):mutex.index('\n};', mutex.index('struct mtx {')) + 3], head + body


def row(out, name):
    m = re.search(r'^%s (.*)$' % re.escape(name), out, re.M)
    return dict(kv.split('=', 1) for kv in m.group(1).split()) if m else None


class Stall(unittest.TestCase):
    def build(self, d, on):
        struct, lock = sources(on)
        src = (BASE / 'StallTests.c').read_text().replace('// MUTEX_STRUCT', struct)
        src = src.replace('// ACTUAL_LOCK_SOURCES', lock + '\n' + (KEXT / 'glue/xe/bsxe_stall.c').read_text())
        fixture = Path(d) / ('Stall%s.c' % ('' if on else 'Pristine'))
        fixture.write_text(src)
        exe = fixture.with_suffix('')
        subprocess.run(['clang', '-std=gnu11', '-g', '-fsanitize=address,undefined', '-fno-sanitize-recover=all',
                        '-Wall', '-Werror', '-Wno-unused-function', '-I', str(BASE / 'stubs'),
                        '-I', str(KEXT / 'glue/include'), str(fixture), '-o', str(exe), '-lpthread'], check=True)
        return exe

    def run_case(self, exe, case):
        r = subprocess.run([str(exe), case], capture_output=True, text=True, timeout=60)
        self.assertEqual(r.returncode, 0, r.stdout + r.stderr)
        return r.stdout

    def test_userptr_capture_below_stall_threshold(self):
        with tempfile.TemporaryDirectory() as d:
            exe = self.build(d, True)
            self.run_case(exe, 'userptr')
            self.run_case(exe, 'retained-userptr')

    def test_hold_names_the_holder(self):
        with tempfile.TemporaryDirectory() as d:
            out = self.run_case(self.build(d, True), 'hold')
            r = row(out, 'mtx-hold')
            self.assertIsNotNone(r, out)
            self.assertEqual((r['n'], r['slow'], r['max-us'], r['tid'], r['name']), ('1', '1', '3100', '273',
                                                                                      'lnxspin-test'))
            self.assertNotEqual(r['site'], '+0')

    def test_wait_names_waiter_and_holder_site(self):
        with tempfile.TemporaryDirectory() as d:
            out = self.run_case(self.build(d, True), 'wait')
            w = row(out, 'mtx-wait')
            self.assertIsNotNone(w, out)
            self.assertEqual((w['n'], w['slow'], w['max-us'], w['tid']), ('1', '1', '2500', '819'))
            self.assertNotEqual(w['site'], '+0')
            self.assertNotEqual(w['other'], '+0')   # the holder's acquire site
            h = row(out, 'mtx-hold')
            self.assertEqual(h['tid'], '546', out)    # the holder's 2.5 ms hold, thread 0x222

    def test_pristine_records_nothing(self):
        with tempfile.TemporaryDirectory() as d:
            exe = self.build(d, False)
            for case in ('hold', 'wait'):
                with self.subTest(case):
                    out = self.run_case(exe, case)
                    self.assertIsNone(row(out, 'mtx-hold'), out)
                    self.assertIsNone(row(out, 'mtx-wait'), out)


if __name__ == '__main__':
    unittest.main()
