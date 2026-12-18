"""NullMoth's thread registry lock is taken with interrupts off. Run: python3 -I tools/tests/test_xe_spin_irq.py

shim/nullmoth/bsdcompat/src/nmx_kernel.c, with the table's fork edits for it applied as the build applies them, is
compiled as is against the doubles in kexts/BigSurfXe/tests/spin-irq (panic Kernel-2026-11-13-033005).
The control is the same file without E-NMX-SPINIRQ-THR: curthread
from a thread with interrupts on then takes nmx_thread_lock with interrupts on, the deadlock's precondition.
x86_64 (the file's crit_lock uses `pause`), so on Apple silicon it runs under Rosetta.
"""
import os
import runpy
import subprocess
import tempfile
import unittest
from pathlib import Path

ROOT = Path(__file__).resolve().parents[2]
KEXT = ROOT / 'kexts/BigSurfXe'
BASE = KEXT / 'tests/spin-irq'
REL = 'shim/nullmoth/bsdcompat/src/nmx_kernel.c'
FIX = 'E-NMX-SPINIRQ-THR'

fx = runpy.run_path(str(ROOT / 'tools/fork-xe.py'), run_name='spin_irq_fork')


def edited(skip=()):
    text = (KEXT / REL).read_text()
    for e in fx['load'](KEXT / 'fork_edits.py'):
        if e.path == REL and e.id not in skip:
            text, _ = fx['_apply_one'](text, e)
    return text


def run(source_text, d, name):
    src = Path(d) / (name + '.c')
    src.write_text(source_text)
    exe = Path(d) / name
    subprocess.run(['clang', '-arch', 'x86_64', '-std=gnu11', '-g', '-fsanitize=undefined', '-fno-sanitize-recover=all',
                    '-Wall', '-Werror', '-DBSXE_UAPI=1', '-I' + str(BASE / 'stubs'), str(src),
                    str(BASE / 'SpinIrqDoubles.c'), str(BASE / 'SpinIrqTests.c'), '-o', str(exe)], check=True)
    return subprocess.run([str(exe)], capture_output=True, text=True, env=dict(os.environ), timeout=120)


class SpinIrq(unittest.TestCase):
    def test_registry_lock_with_interrupts_off(self):
        with tempfile.TemporaryDirectory() as d:
            r = run(edited(), d, 'fixed')
            self.assertEqual(r.returncode, 0, r.stdout + r.stderr)
            self.assertIn('spin irq all PASS', r.stdout)

    def test_control_without_the_fix(self):
        with tempfile.TemporaryDirectory() as d:
            r = run(edited({FIX}), d, 'control')
            self.assertEqual(r.returncode, 1, r.stdout + r.stderr)
            self.assertIn('FAIL curthread with interrupts on takes nmx_thread_lock with interrupts off', r.stdout)


if __name__ == '__main__':
    unittest.main(verbosity=2)
