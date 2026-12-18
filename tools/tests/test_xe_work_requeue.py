"""#677: a LinuxKPI work queued again while it runs goes to its queue's tail (E-LKPI-WORK-TAIL), so xe's TDR on
gt->ordered_wq cannot starve the GT reset worker it queued (runW, kit 60: the TDR re-ran every ~25 us for minutes).

kexts/BigSurfXe/tests/workqueue/WorkRequeueTests.c gets LinuxKPI workqueue.h and linux_work.c (fork edits applied,
or pristine for the control) and runs them on the selftest host harness's real NullMoth nmx_task.c.
Run: python3 -I tools/tests/test_xe_work_requeue.py
"""
import importlib.util
import os
import subprocess
import tempfile
import unittest
from pathlib import Path

ROOT = Path(__file__).resolve().parents[2]
KEXT = ROOT / 'kexts/BigSurfXe'
BASE = KEXT / 'tests/workqueue'
HOST = KEXT / 'tests/selftest/host'
WQ_H = 'vendor/freebsd-src/sys/compat/linuxkpi/common/include/linux/workqueue.h'
WQ_C = 'vendor/freebsd-src/sys/compat/linuxkpi/common/src/linux_work.c'
TASK = 'shim/nullmoth/bsdcompat/src/nmx_task.c'

spec = importlib.util.spec_from_file_location('fork_xe', ROOT / 'tools/fork-xe.py')
fx = importlib.util.module_from_spec(spec)
spec.loader.exec_module(fx)


def edited(rel, skip=()):
    text = (KEXT / rel).read_text()
    for e in fx.load(KEXT / 'fork_edits.py'):
        if e.path == rel and e.id not in skip:
            text, _ = fx._apply_one(text, e)
    return text


def cut(text, start, end):
    a = text.index(start)
    return text[a:text.index(end, a)]


def build(d, skip=()):
    d = Path(d)
    header = cut(edited(WQ_H, skip), '#define\tWORK_CPU_UNBOUND', '#endif\t\t\t\t\t/* _LINUXKPI_LINUX_WORKQUEUE_H_ */')
    source = cut(edited(WQ_C, skip), '/*\n * Define all work struct states', 'static void\nlinux_work_init(')
    fixture = d / 'WorkRequeueTests.c'
    fixture.write_text((BASE / 'WorkRequeueTests.c').read_text()
                       .replace('// ACTUAL_WQ_HEADER', header).replace('// ACTUAL_WQ_SOURCE', source))
    task = d / 'nmx_task.c'
    task.write_text(edited(TASK))
    flags = ['-std=gnu11', '-g', '-fsanitize=address,undefined', '-fno-sanitize-recover=all', '-Wall', '-Werror',
             '-Wno-unused-parameter', '-Wno-sign-compare', '-Wno-unused-function', '-Wno-unused-variable',
             '-I' + str(HOST / 'kinclude'), '-I' + str(HOST),
             '-idirafter', str(KEXT / 'shim/nullmoth/bsdcompat/include'), f'-DBSXE_TASK_SRC="{task}"']
    objs = []
    for src in [fixture] + [HOST / n for n in ('kenv_linux_schedule.c', 'kenv_nmx_sleep.c', 'kenv_nmx_task.c',
                                               'hostkpi_k.c', 'host_os.c')]:
        obj = d / (src.stem + '.o')
        r = subprocess.run(['xcrun', 'clang', *flags, '-c', str(src), '-o', str(obj)], capture_output=True,
                           text=True, cwd=HOST)
        if r.returncode != 0:
            raise AssertionError(f'{src.name}:\n' + r.stderr[-4000:])
        objs.append(str(obj))
    exe = d / 'work_requeue'
    r = subprocess.run(['xcrun', 'clang', '-fsanitize=address,undefined', *objs, '-o', str(exe)],
                       capture_output=True, text=True)
    if r.returncode != 0:
        raise AssertionError(r.stderr[-4000:])
    r = subprocess.run([str(exe)], capture_output=True, text=True, timeout=120,
                       env=dict(os.environ, ASAN_OPTIONS='detect_leaks=0'))
    if r.returncode != 0:
        raise AssertionError(r.stdout[-1000:] + r.stderr[-3000:])
    out = {}
    for line in r.stdout.strip().split('\n'):
        name, *kv = line.split()
        out[name] = {k: int(v) for k, v in (t.split('=', 1) for t in kv)}
    return out


class WorkRequeue(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        with tempfile.TemporaryDirectory() as d:
            cls.forked = build(d)
        with tempfile.TemporaryDirectory() as d:
            cls.pristine = build(d, skip={'E-LKPI-WORK-TAIL'})

    def test_tdr_lets_the_reset_run(self):
        t = self.forked['tdr-reset']
        self.assertEqual(t['rc'], 0)
        self.assertEqual((t['resets-queued'], t['reset-runs']), (1, 1))
        self.assertEqual(t['tdr-runs-before-reset'], 1)    # the reset ran right after the TDR that queued it
        self.assertLessEqual(t['tdr-runs'], 2)             # then one TDR takes the ban path and stops
        self.assertEqual((t['over-budget'], t['tdr-pending']), (0, 0))

    def test_control_starves_the_reset(self):
        t = self.pristine['tdr-reset']
        self.assertEqual(t['over-budget'], 1)
        self.assertGreater(t['tdr-runs-before-reset'], 1000)   # the in-place rerun: the reset waited for the budget

    def test_requeue_from_another_thread_runs_once_more(self):
        self.assertEqual(self.forked['cross'], {'queued': 1, 'runs': 2})

    def test_cancel_sync_stops_a_self_requeueing_work(self):
        c = self.forked['cancel']
        self.assertGreaterEqual(c['runs-at-cancel'], 10)
        self.assertEqual((c['runs-after'], c['ran-after-cancel'], c['pending']), (0, 0, 0))

    def test_never_concurrent_with_itself(self):
        self.assertEqual(self.forked['unordered'], {'runs': 300, 'max-concurrent': 1})


if __name__ == '__main__':
    unittest.main()
