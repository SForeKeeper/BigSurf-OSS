"""RCU grace periods with preemptible read sections (#1045). Run: python3 -I tools/tests/test_xe_rcu.py

shim/nullmoth/override/src/linux_rcu.c and shim/nullmoth/bsdcompat/src/nmx_kernel.c, each with the table's fork
edits applied as the build applies them, are compiled as they are with vendor ck_epoch.c and the port's ck headers
(only ck_md.h, which refuses to compile outside a kernel, is the double in kexts/BigSurfXe/tests/rcu/stubs) and run
by kexts/BigSurfXe/tests/rcu/RcuTests.c. The control links nmx_kernel.c without the #1045 edits: the grace-period
cases pass there too, and the read section then runs with interrupts off.
x86_64 (the control's crit_lock uses `pause`), so on Apple silicon it runs under Rosetta.
"""
import os
import runpy
import shutil
import subprocess
import tempfile
import unittest
from pathlib import Path

ROOT = Path(__file__).resolve().parents[2]
KEXT = ROOT / 'kexts/BigSurfXe'
DOUBLES = KEXT / 'tests/spin-irq'
BASE = KEXT / 'tests/rcu'
KERNEL_C = 'shim/nullmoth/bsdcompat/src/nmx_kernel.c'
RCU_C = 'shim/nullmoth/override/src/linux_rcu.c'
CK_C = KEXT / 'vendor/freebsd-src/sys/contrib/ck/src/ck_epoch.c'
CK_INC = KEXT / 'shim/nullmoth/bsdcompat/include'
FIX = {'E-NMX-CRIT-THREAD', 'E-NMX-PIN', 'E-NMX-CURTHREAD-CPU', 'E-D2-CRIT'}
CC = ['clang', '-arch', 'x86_64', '-std=gnu11', '-g', '-fsanitize=address,undefined', '-fno-sanitize-recover=all']

fx = runpy.run_path(str(ROOT / 'tools/fork-xe.py'), run_name='rcu_fork')


def edited(rel, skip=()):
    text = (KEXT / rel).read_text()
    for e in fx['load'](KEXT / 'fork_edits.py'):
        if e.path == rel and e.id not in skip:
            text, _ = fx['_apply_one'](text, e)
    return text


def run(d, name, skip=()):
    d = Path(d)
    ck = d / 'ck'
    ck.mkdir()
    for h in CK_INC.glob('ck_*.h'):
        shutil.copy(h, ck / h.name)
    shutil.copytree(CK_INC / 'gcc', ck / 'gcc')
    shutil.copy(BASE / 'stubs/ck_md.h', ck / 'ck_md.h')
    (d / 'nmx_kernel.c').write_text(edited(KERNEL_C, skip))
    (d / 'linux_rcu.c').write_text(edited(RCU_C))
    ours = ['-Wall', '-Werror']
    env_inc = ['-I' + str(BASE / 'stubs'), '-I' + str(DOUBLES / 'stubs'), '-I' + str(DOUBLES)]
    units = (
        ('nmx_kernel.c', d / 'nmx_kernel.c', ours + ['-DBSXE_UAPI=1', '-I' + str(DOUBLES / 'stubs')]),
        ('doubles.c', DOUBLES / 'SpinIrqDoubles.c', ours + ['-I' + str(DOUBLES / 'stubs'), '-I' + str(DOUBLES)]),
        ('linux_rcu.c', d / 'linux_rcu.c', ['-w', '-I' + str(ck)] + env_inc),
        ('ck_epoch.c', CK_C, ['-w', '-I' + str(ck)]),
        ('tests.c', BASE / 'RcuTests.c', ours + env_inc),
    )
    objs = []
    for unit, src, flags in units:
        obj = d / (unit + '.o')
        subprocess.run(CC + flags + ['-c', str(src), '-o', str(obj)], check=True)
        objs.append(str(obj))
    exe = d / name
    subprocess.run(CC + objs + ['-o', str(exe)], check=True)
    return subprocess.run([str(exe)], capture_output=True, text=True,
                          env=dict(os.environ, ASAN_OPTIONS='detect_leaks=0'), timeout=120)


class Rcu(unittest.TestCase):
    def test_grace_period_waits_for_preemptible_readers(self):
        with tempfile.TemporaryDirectory() as d:
            r = run(d, 'fixed')
            self.assertEqual(r.returncode, 0, r.stdout + r.stderr)
            self.assertIn('rcu all PASS', r.stdout)

    def test_control_without_the_edits(self):
        with tempfile.TemporaryDirectory() as d:
            r = run(d, 'control', FIX)
            self.assertEqual(r.returncode, 1, r.stdout + r.stderr)
            self.assertEqual([l for l in r.stdout.split('\n') if l.startswith('FAIL')],
                             ['FAIL an RCU read section runs with interrupts on'])


if __name__ == '__main__':
    unittest.main(verbosity=2)
