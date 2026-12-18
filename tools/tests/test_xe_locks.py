"""LinuxKPI lock and RCU sections in NullMoth's nmx_kernel.c (#1045). Run: python3 -I tools/tests/test_xe_locks.py

shim/nullmoth/bsdcompat/src/nmx_kernel.c, with the table's fork edits for it applied as the build applies them, is
compiled as is against the doubles in kexts/BigSurfXe/tests/spin-irq and run by kexts/BigSurfXe/tests/locks. The
control is the same file without the #1045 edits: sched_pin is then an interrupts-off critical section, `current`
takes the registry lock on every use, and every critical section reads the clock twice.
x86_64 (the control's crit_lock uses `pause`), so on Apple silicon it runs under Rosetta.
"""
import os
import runpy
import subprocess
import tempfile
import unittest
from pathlib import Path

ROOT = Path(__file__).resolve().parents[2]
KEXT = ROOT / 'kexts/BigSurfXe'
DOUBLES = KEXT / 'tests/spin-irq'
BASE = KEXT / 'tests/locks'
REL = 'shim/nullmoth/bsdcompat/src/nmx_kernel.c'
FIX = {'E-NMX-CRIT-THREAD', 'E-NMX-PIN', 'E-NMX-CURTHREAD-CPU', 'E-D2-CRIT'}
# E-D2-CRIT as it was before #1045 (always on in profile d2), so the control still has nmx_crit_stats
OLD_TIMING = (
    ('        nmx_crit[k].saved = was;\n    }\n    nmx_crit[k].nest++;\n',
     '        nmx_crit[k].saved = was;\n        nmx_crit[k].t0 = mach_absolute_time();\n    }\n    nmx_crit[k].nest++;\n'),
    ('static struct { thread_t th; int nest; boolean_t saved; } nmx_crit[NMX_CRIT_SLOTS];\n',
     'static struct { thread_t th; int nest; boolean_t saved; uint64_t t0; } nmx_crit[NMX_CRIT_SLOTS];\n'
     'void nmx_crit_stats(unsigned long long *max_us, unsigned long long *over_1ms) { *max_us = *over_1ms = 0; }\n'),
    ('    boolean_t saved = nmx_crit[k].saved;\n    crit_remove((unsigned)k);\n',
     '    boolean_t saved = nmx_crit[k].saved;\n    (void)(mach_absolute_time() - nmx_crit[k].t0);\n'
     '    crit_remove((unsigned)k);\n'),
)

fx = runpy.run_path(str(ROOT / 'tools/fork-xe.py'), run_name='locks_fork')


def edited(skip=()):
    text = (KEXT / REL).read_text()
    for e in fx['load'](KEXT / 'fork_edits.py'):
        if e.path == REL and e.id not in skip:
            text, _ = fx['_apply_one'](text, e)
    if skip:
        for old, new in OLD_TIMING:
            assert text.count(old) == 1, old
            text = text.replace(old, new)
    return text


def run(source_text, d, name, defines=()):
    src = Path(d) / (name + '.c')
    src.write_text(source_text)
    exe = Path(d) / name
    subprocess.run(['clang', '-arch', 'x86_64', '-std=gnu11', '-g', '-fsanitize=address,undefined',
                    '-fno-sanitize-recover=all', '-Wall', '-Werror', '-DBSXE_UAPI=1', *defines,
                    '-I' + str(DOUBLES / 'stubs'), '-I' + str(DOUBLES), str(src), str(DOUBLES / 'SpinIrqDoubles.c'),
                    str(BASE / 'LockTests.c'), '-o', str(exe)], check=True)
    return subprocess.run([str(exe)], capture_output=True, text=True,
                          env=dict(os.environ, ASAN_OPTIONS='detect_leaks=0'), timeout=300)


class Locks(unittest.TestCase):
    def test_sections_per_thread_without_a_global_lock(self):
        with tempfile.TemporaryDirectory() as d:
            r = run(edited(), d, 'fixed')
            self.assertEqual(r.returncode, 0, r.stdout + r.stderr)
            self.assertIn('locks all PASS', r.stdout)

    def test_control_without_the_edits(self):
        with tempfile.TemporaryDirectory() as d:
            r = run(edited(FIX), d, 'control', ('-DLOCKS_CONTROL=1',))
            self.assertEqual(r.returncode, 1, r.stdout + r.stderr)
            for what in ('a spin_lock or rcu_read_lock section runs with interrupts on',
                         "the critical section's exit restores interrupts inside a spin_lock section",
                         'current, spin_lock and rcu_read_lock take no registry lock',
                         'a critical section reads no clock without bigsurf-gpu-stats'):
                self.assertIn('FAIL ' + what, r.stdout)


if __name__ == '__main__':
    unittest.main(verbosity=2)
