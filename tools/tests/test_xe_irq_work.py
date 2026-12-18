"""irq_work queued by an interrupt handler runs on the interrupt thread (#1045). Run: python3 -I tools/tests/test_xe_irq_work.py

kexts/BigSurfXe/glue/xe/bsxe_irq_work.c and LinuxKPI's linux/irq_work.h with fork edit E-LKPI-IRQWORK-HERE applied as
the build applies it are compiled as they are against kexts/BigSurfXe/tests/irq-work/stubs and run by
IrqWorkTests.c. The control turns the edit's hook in irq_work_queue off (every work takes the taskqueue, as before
the edit): the handler's works then do not run on its thread.
"""
import os
import runpy
import subprocess
import tempfile
import unittest
from pathlib import Path

ROOT = Path(__file__).resolve().parents[2]
KEXT = ROOT / 'kexts/BigSurfXe'
BASE = KEXT / 'tests/irq-work'
HEADER = 'vendor/freebsd-src/sys/compat/linuxkpi/common/include/linux/irq_work.h'
HOOK = '\tconst int here = bsxe_irq_work_queue(irqw);\n'
CC = ['clang', '-std=gnu11', '-g', '-fsanitize=address,undefined', '-fno-sanitize-recover=all', '-Wall', '-Werror']

fx = runpy.run_path(str(ROOT / 'tools/fork-xe.py'), run_name='irq_work_fork')


def edited_header(control):
    text = (KEXT / HEADER).read_text()
    for e in fx['load'](KEXT / 'fork_edits.py'):
        if e.path == HEADER:
            text, _ = fx['_apply_one'](text, e)
    if control:
        assert text.count(HOOK) == 1
        text = text.replace(HOOK, '\tconst int here = -1;\n')
    return text


def run(d, name, control=False):
    d = Path(d)
    (d / 'linux').mkdir()
    (d / 'linux/irq_work.h').write_text(edited_header(control))
    exe = d / name
    subprocess.run(CC + (['-DIRQWORK_CONTROL', '-Wno-unused-function'] if control else []) +
                   ['-I' + str(d), '-I' + str(BASE / 'stubs'), '-I' + str(KEXT / 'glue/include'),
                    str(KEXT / 'glue/xe/bsxe_irq_work.c'), str(BASE / 'IrqWorkTests.c'), '-o', str(exe)], check=True)
    return subprocess.run([str(exe)], capture_output=True, text=True,
                          env=dict(os.environ, ASAN_OPTIONS='detect_leaks=0'), timeout=120)


class IrqWork(unittest.TestCase):
    def test_handler_works_run_on_the_interrupt_thread(self):
        with tempfile.TemporaryDirectory() as d:
            r = run(d, 'fixed')
            self.assertEqual(r.returncode, 0, r.stdout + r.stderr)
            self.assertIn('irq-work all PASS', r.stdout)

    def test_control_without_the_hook(self):
        with tempfile.TemporaryDirectory() as d:
            r = run(d, 'control', control=True)
            self.assertEqual(r.returncode, 1, r.stdout + r.stderr)
            self.assertIn("FAIL a handler's fence work and the array work it queues both run", r.stdout)


if __name__ == '__main__':
    unittest.main(verbosity=2)
