"""#105 N4: a job timeout names the process that owns the queue.

kexts/BigSurfXe/tests/tdr/TdrOwnerTests.c gets the fork-edited xe_device.c xe_file_open (E-NM-3: xef->pid and
xef->process_name from the opening BSD process, not from drm-kmod's drm_file.pid, a thread id here) and
glue/xe/bsxe_tdr.c (the what=job-timeout line and the what=job-timeout-verdict line), opens a file as a fake
process and times out a queue of it.
Run: python3 -I tools/tests/test_xe_tdr_owner.py
"""
import importlib.util
import os
import subprocess
import tempfile
import unittest
from pathlib import Path

ROOT = Path(__file__).resolve().parents[2]
KEXT = ROOT / 'kexts/BigSurfXe'
XE = 'vendor/linux-6.14/drivers/gpu/drm/xe/'
BASE = KEXT / 'tests/tdr'

spec = importlib.util.spec_from_file_location('fork_xe', ROOT / 'tools/fork-xe.py')
fx = importlib.util.module_from_spec(spec)
spec.loader.exec_module(fx)


def edited(rel):
    text = (KEXT / rel).read_text()
    for e in fx.load(KEXT / 'fork_edits.py'):
        if e.path == rel:
            text, _ = fx._apply_one(text, e)
    return text


def cut(text, start, end=None):
    a = text.index(start)
    return text[a:text.index(end, a)] if end else text[a:]


def build(d):
    tdr = (KEXT / 'glue/xe/bsxe_tdr.c').read_text()
    parts = {
        '// ACTUAL_FILE_OPEN': cut(edited(XE + 'xe_device.c'), 'static int xe_file_open(',
                                   'static void xe_file_destroy('),
        '// ACTUAL_OWNER_AND_REPORT': cut(tdr, '#define BSXE_DC_STATE_EN', 'void bsxe_tdr_verdict('),
        '// ACTUAL_VERDICT': cut(tdr, 'void bsxe_tdr_verdict('),
    }
    text = (BASE / 'TdrOwnerTests.c').read_text()
    for key, value in parts.items():
        if key not in text:
            raise AssertionError(key)
        text = text.replace(key, value)
    src = Path(d) / 'tdr.c'
    src.write_text(text)
    exe = Path(d) / 'tdr'
    r = subprocess.run(['xcrun', 'clang', '-std=gnu11', '-g', '-Wall', '-Wextra', '-Werror', '-Wno-unused-function',
                        '-Wno-unused-parameter', '-fsanitize=address,undefined', '-fno-sanitize-recover=all',
                        str(src), '-o', str(exe)], capture_output=True, text=True)
    if r.returncode != 0:
        raise AssertionError(r.stderr[-4000:])
    return exe


def run(exe, *args):
    r = subprocess.run([str(exe), *map(str, args)], capture_output=True, text=True, timeout=60,
                       env=dict(os.environ, ASAN_OPTIONS='detect_leaks=0'))
    if r.returncode != 0:
        raise AssertionError(r.stderr[-2000:])
    return r.stdout.strip().split('\n')


def pairs(line):
    return dict(t.split('=', 1) for t in line.split() if '=' in t)


class TdrOwner(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        cls.tmp = tempfile.TemporaryDirectory()
        cls.exe = build(cls.tmp.name)

    @classmethod
    def tearDownClass(cls):
        cls.tmp.cleanup()

    def test_timeout_names_the_opening_process(self):
        # the #105 case: the 12th job of a client's queue; the opener is the fake process, not drm_file.pid (8155)
        report, verdict, kernel = run(self.exe, 4242, 'MTLCompilerServ', 2, 14, 12)
        r = pairs(report)
        self.assertEqual(r['what'], 'job-timeout')
        self.assertEqual((r['pid'], r['comm'], r['eq-id'], r['jobs'], r['job-nr']),
                         ('4242', 'MTLCompilerServ', '3', '14', '12'))
        self.assertEqual(r['file-tid'], '8155')
        self.assertEqual(r['lrc-seqno'], str((12 - 127 - 1) % 2**32))
        v = pairs(verdict)
        self.assertEqual((v['what'], v['verdict'], v['ban'], v['pid'], v['comm'], v['eq-id'], v['guc-id']),
                         ('job-timeout-verdict', 'ban', '1', '4242', 'MTLCompilerServ', '3', '62'))
        self.assertNotIn('job-nr', v)
        k = pairs(kernel)
        self.assertEqual((k['pid'], k['comm'], k['eq-id'], k['verdict'], k['ban']), ('-1', 'none', 'none', 'gt-reset', '0'))

    def test_comm_with_blanks_stays_one_value(self):
        # XNU names may hold blanks and '=' (proc_name); a ring value cannot (LogLine pairs)
        report, verdict, _ = run(self.exe, 77, 'Google Chrome=He', 0, 1, 1)
        self.assertEqual(pairs(report)['comm'], 'Google_Chrome_He')
        self.assertEqual(pairs(verdict)['comm'], 'Google_Chrome_He')
        self.assertEqual(pairs(report)['eq-id'], '1')

    def test_runw_flood_is_rate_limited_and_the_first_line_kept(self):
        # #677 runW: 300000 invocations at 25 us = 7.5 s of loop; Linux's printk limit, 10 lines per 5 s per kind
        out = run(self.exe, 214, 'WindowServer', 0, 55392, 55392, 300000)
        lines = [line for line in out if line.startswith('ev=')]
        summary = pairs(next(line for line in out if line.startswith('summary')))
        self.assertEqual(summary['ring-lines'], str(len(lines)))
        self.assertLessEqual(len(lines), 2 * 10 * 2)          # two windows at most, two kinds
        sup = [pairs(line) for line in lines if 'suppressed' in line]
        self.assertTrue(sup and all(int(p['suppressed']) > 0 for p in sup))
        first = pairs(next(line for line in out if line.startswith('first ')))
        self.assertEqual((first['t-ms'], first['what'], first['pid'], first['comm']),
                         ('5000', 'job-timeout', '214', 'WindowServer'))
        self.assertEqual(first['hw-seqno'], str(int(pairs(lines[0])['hw-seqno'])))   # the first call's state


if __name__ == '__main__':
    unittest.main()
