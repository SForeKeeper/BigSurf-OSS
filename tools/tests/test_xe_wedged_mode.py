"""#100: the wedged_mode the port selects and what one job timeout does under it.

kexts/BigSurfXe/tests/wedged/WedgedModeTests.c gets the "wedged-mode" init step of glue/xe/bsxe_xe_module.c, the
fork-edited xe_guc_submit.c guc_submit_hint_wedged (the TDR's wedge-or-recover decision) and xe_guc_ads.c
guc_policies_init (GuC engine reset on or off), with BSXE_WEDGED_MODE_DEFAULT from glue/include/bsxe_hooks.h.
Run: python3 -I tools/tests/test_xe_wedged_mode.py
"""
import importlib.util
import os
import re
import subprocess
import tempfile
import unittest
from pathlib import Path

ROOT = Path(__file__).resolve().parents[2]
KEXT = ROOT / 'kexts/BigSurfXe'
XE = 'vendor/linux-6.14/drivers/gpu/drm/xe/'
BASE = KEXT / 'tests/wedged'

spec = importlib.util.spec_from_file_location('fork_xe', ROOT / 'tools/fork-xe.py')
fx = importlib.util.module_from_spec(spec)
spec.loader.exec_module(fx)


def edited(rel):
    text = (KEXT / rel).read_text()
    for e in fx.load(KEXT / 'fork_edits.py'):
        if e.path == rel:
            text, _ = fx._apply_one(text, e)
    return text


def cut(text, start, end):
    a = text.index(start)
    return text[a:text.index(end, a)]


def default_mode():
    m = re.search(r'#define BSXE_WEDGED_MODE_DEFAULT (\d+)', (KEXT / 'glue/include/bsxe_hooks.h').read_text())
    return int(m.group(1))


def build(d):
    fwif = (KEXT / XE / 'xe_guc_fwif.h').read_text()
    defines = '\n'.join(re.search(r'^#define\s+%s\s.*$' % n, fwif, re.M).group(0)
                        for n in ('GLOBAL_POLICY_MAX_NUM_WI', 'GLOBAL_POLICY_DISABLE_ENGINE_RESET',
                                  'GLOBAL_POLICY_DEFAULT_DPC_PROMOTE_TIME_US'))
    parts = {
        '// ACTUAL_POLICY_DEFINES': defines,
        '// ACTUAL_WEDGED_SELECT': cut((KEXT / 'glue/xe/bsxe_xe_module.c').read_text(),
                                       'static int bsxe_xe_wedged_select(void)', '/* END WEDGED_SELECT */'),
        '// ACTUAL_HINT_WEDGED': cut(edited(XE + 'xe_guc_submit.c'), 'static bool guc_submit_hint_wedged(',
                                     'static void xe_guc_exec_queue_lr_cleanup('),
        '// ACTUAL_POLICIES_INIT': cut(edited(XE + 'xe_guc_ads.c'), 'static void guc_policies_init(',
                                       'static void fill_engine_enable_masks('),
    }
    text = (BASE / 'WedgedModeTests.c').read_text()
    for key, value in parts.items():
        if key not in text:
            raise AssertionError(key)
        text = text.replace(key, value)
    src = Path(d) / 'wedged.c'
    src.write_text(text)
    exe = Path(d) / 'wedged'
    r = subprocess.run(['xcrun', 'clang', '-std=gnu11', '-g', '-Wall', '-Wextra', '-Werror', '-Wno-unused-function',
                        '-DBSXE_WEDGED_MODE_DEFAULT=%d' % default_mode(),
                        '-fsanitize=address,undefined', '-fno-sanitize-recover=all', str(src), '-o', str(exe)],
                       capture_output=True, text=True)
    if r.returncode != 0:
        raise AssertionError(r.stderr[-4000:])
    return exe


def run(exe, arg):
    r = subprocess.run([str(exe), arg], capture_output=True, text=True, timeout=60,
                       env=dict(os.environ, ASAN_OPTIONS='detect_leaks=0'))
    if r.returncode != 0:
        raise AssertionError(r.stderr[-2000:])
    return r.stdout.strip()


class WedgedMode(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        cls.tmp = tempfile.TemporaryDirectory()
        cls.exe = build(cls.tmp.name)

    @classmethod
    def tearDownClass(cls):
        cls.tmp.cleanup()

    def test_default_is_linux_recovery(self):
        self.assertEqual(default_mode(), 1)
        self.assertEqual(run(self.exe, 'none'), 'mode=1 rc=0 line=[what=wedged-mode wanted=1 mode=1] '
                                                'engine-reset=on tdr=recover declared=0')

    def test_boot_arg_2_restores_od4(self):
        self.assertEqual(run(self.exe, '2'), 'mode=2 rc=0 line=[what=wedged-mode wanted=2 mode=2] '
                                             'engine-reset=off tdr=wedge declared=1')

    def test_boot_arg_0_never_wedges(self):
        self.assertEqual(run(self.exe, '0'), 'mode=0 rc=0 line=[what=wedged-mode wanted=0 mode=0] '
                                             'engine-reset=on tdr=recover declared=0')

    def test_out_of_range_keeps_default(self):
        for arg in ('3', '-1'):
            with self.subTest(arg):
                self.assertEqual(run(self.exe, arg), 'mode=1 rc=-22 line=[what=wedged-mode wanted=%s mode=1] '
                                                     'engine-reset=on tdr=recover declared=0' % arg)


if __name__ == '__main__':
    unittest.main()
