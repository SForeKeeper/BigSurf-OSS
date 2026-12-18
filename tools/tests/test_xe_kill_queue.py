"""#624 stage 5: debug.bigsurfxe_kill_queue=<pid> kills that process's render exec queues, once per write.

kexts/BigSurfXe/tests/tdr/KillQueueTests.c gets glue/xnu/uapi/bsxe_kill_queue.c (bsxe_kill_queue, the sysctl's
kill pass) with its #include lines dropped, against doubles of the device's file list and each file's queue xarray.
Run: python3 -I tools/tests/test_xe_kill_queue.py
"""
import os
import subprocess
import tempfile
import unittest
from pathlib import Path

ROOT = Path(__file__).resolve().parents[2]
KEXT = ROOT / 'kexts/BigSurfXe'

EINVAL, EPERM, ENOENT, ESRCH, ENODEV, ECANCELED = 22, 1, 2, 3, 19, 89
NONE = [0] * 8


def build(d):
    src = (KEXT / 'glue/xnu/uapi/bsxe_kill_queue.c').read_text()
    body = '\n'.join(line for line in src.split('\n') if not line.startswith('#include'))
    text = (KEXT / 'tests/tdr/KillQueueTests.c').read_text()
    if '// ACTUAL_KILL_QUEUE' not in text:
        raise AssertionError('ACTUAL_KILL_QUEUE')
    path = Path(d) / 'kq.c'
    path.write_text(text.replace('// ACTUAL_KILL_QUEUE', body))
    exe = Path(d) / 'kq'
    r = subprocess.run(['xcrun', 'clang', '-std=gnu11', '-g', '-Wall', '-Wextra', '-Werror', '-Wno-unused-function',
                        '-fsanitize=address,undefined', '-fno-sanitize-recover=all', str(path), '-o', str(exe)],
                       capture_output=True, text=True)
    if r.returncode != 0:
        raise AssertionError(r.stderr[-4000:])
    return exe


def pairs(line):
    return dict(t.split('=', 1) for t in line.split() if '=' in t)


class KillQueue(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        with tempfile.TemporaryDirectory() as d:
            r = subprocess.run([str(build(d))], capture_output=True, text=True, timeout=60,
                               env=dict(os.environ, ASAN_OPTIONS='detect_leaks=0'))
        if r.returncode != 0:
            raise AssertionError(r.stdout[-2000:] + r.stderr[-2000:])
        # case name -> (rc, cumulative kills per queue, ring lines written by that case)
        cls.cases, ring = {}, []
        for line in r.stdout.strip().split('\n'):
            p = pairs(line)
            if 'case' in p:
                cls.cases[p['case']] = (int(p['rc']), [int(k) for k in p['kills'].split(',')], ring)
                ring = []
            else:
                ring.append(p)

    def check(self, case, rc, kills, lines=0):
        got_rc, got_kills, ring = self.cases[case]
        self.assertEqual(got_rc, rc, case)
        self.assertEqual(got_kills, kills, case)
        self.assertEqual(len(ring), lines, case)
        return ring

    def test_refusals_touch_nothing(self):
        self.check('no-device', ENODEV, NONE)
        self.check('pid-0', EINVAL, NONE)
        self.check('pid-negative', EINVAL, NONE)
        self.check('not-root', EPERM, NONE)
        self.check('unknown-pid', ESRCH, NONE)
        self.check('no-render-queue', ENOENT, NONE)
        self.check('wedged', ECANCELED, NONE)

    def test_both_render_queues_of_the_pid_killed_once(self):
        # queues 0 and 3 are pid 200's render queues; its compute, bind and second file's copy queue and pid 201's
        # render queue are untouched
        ring = self.check('pid-200', 0, [1, 0, 0, 1, 0, 0, 0, 0], 2)
        self.assertEqual([(p['what'], p['ev'], p['pid'], p['eq-id'], p['guc-id'], p['engine']) for p in ring],
                         [('queue-kill-injected', 'step', '200', '1', '40', 'rcs0'),
                          ('queue-kill-injected', 'step', '200', '5', '43', 'rcs0')])

    def test_each_write_is_one_pass(self):
        self.check('pid-200-again', 0, [2, 0, 0, 2, 0, 0, 0, 0], 2)
        ring = self.check('pid-201', 0, [2, 0, 0, 2, 0, 1, 0, 0], 1)
        self.assertEqual((ring[0]['pid'], ring[0]['eq-id'], ring[0]['guc-id']), ('201', '1', '45'))


if __name__ == '__main__':
    unittest.main()
