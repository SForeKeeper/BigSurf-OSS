"""NullMoth's mutex, sx and rwlock leave nothing behind when Linux code frees them without a destroy.
Run: python3 -I tools/tests/test_xe_lockmem.py

shim/nullmoth/bsdcompat/src/nmx_lock.c and the bsdcompat lock headers (sys/lock.h, _mutex.h, mutex.h, sx.h,
rwlock.h), with the table's fork edits for them applied as the build applies them, are compiled against the xnu
lck_* doubles in kexts/BigSurfXe/tests/lockmem and run by its LockMemTests.c. The control is the tracked text
without the fork edits: it allocates a lck_mtx or lck_rw per init, so the cases that free locks without a destroy
must fail there. x86_64, the kext's layout, so on Apple silicon it runs under Rosetta.
"""
import os
import runpy
import subprocess
import tempfile
import unittest
from pathlib import Path

ROOT = Path(__file__).resolve().parents[2]
KEXT = ROOT / 'kexts/BigSurfXe'
BASE = KEXT / 'tests/lockmem'
LOCK_C = 'shim/nullmoth/bsdcompat/src/nmx_lock.c'
HEADERS = ['shim/nullmoth/bsdcompat/include/sys/' + h for h in ('lock.h', '_mutex.h', 'mutex.h', 'sx.h', 'rwlock.h')]
FLAGS = ['clang', '-arch', 'x86_64', '-std=gnu11', '-g', '-fsanitize=address,undefined', '-fno-sanitize-recover=all',
         '-Wall', '-Werror']

fx = runpy.run_path(str(ROOT / 'tools/fork-xe.py'), run_name='lockmem_fork')


def edited(kext, path, on):
    text = (kext / path).read_text()
    if on:
        for e in fx['load'](kext / 'fork_edits.py'):
            if e.path == path:
                text, _ = fx['_apply_one'](text, e)
    return text


def build(d, on, kext=KEXT):
    d = Path(d)
    (d / 'inc/sys').mkdir(parents=True)
    for h in HEADERS:
        (d / 'inc/sys' / Path(h).name).write_text(edited(kext, h, on))
    (d / 'nmx_lock.c').write_text(edited(kext, LOCK_C, on))
    inc = ['-I' + str(BASE / 'stubs'), '-I' + str(d / 'inc'), '-I' + str(BASE / 'next')]
    objs = []
    for src, flags in ((d / 'nmx_lock.c', inc), (BASE / 'LockMemTests.c', inc + ['-I' + str(BASE)]),
                       (BASE / 'LockMemDoubles.c', [])):
        obj = d / (src.stem + '.o')
        subprocess.run(FLAGS + flags + ['-c', str(src), '-o', str(obj)], check=True)
        objs.append(str(obj))
    exe = d / 'lockmem'
    subprocess.run(FLAGS + objs + ['-o', str(exe)], check=True)
    return subprocess.run([str(exe)], capture_output=True, text=True, timeout=120,
                          env=dict(os.environ, ASAN_OPTIONS='detect_leaks=0'))


LEAKS = ('freeing 1000 each of mtx, sx, rwlock without destroy leaves no xnu lock allocated',
         'freeing 1000 each of mtx, sx, rwlock without destroy leaves the group at its base reference',
         'init, destroy and init again leave no xnu lock and no group reference',
         'the group ends at its base reference with no lock allocated')


class LockMem(unittest.TestCase):
    def test_with_fork_edits(self):
        with tempfile.TemporaryDirectory() as d:
            r = build(d, True)
            self.assertEqual(r.returncode, 0, r.stdout + r.stderr)
            self.assertIn('lockmem all PASS', r.stdout)

    def test_control_without_the_edits(self):
        with tempfile.TemporaryDirectory() as d:
            r = build(d, False)
            self.assertEqual(r.returncode, 1, r.stdout + r.stderr)
            fails = sorted(line[5:] for line in r.stdout.splitlines() if line.startswith('FAIL '))
            self.assertEqual(fails, sorted(LEAKS), r.stdout)


if __name__ == '__main__':
    unittest.main(verbosity=2)
