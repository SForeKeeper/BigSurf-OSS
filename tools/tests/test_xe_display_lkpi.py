"""#107 xe display: LinuxKPI headers the display code is the first user of, with the build's fork edits applied,
under the display code's own callers. Run: python3 -I tools/tests/test_xe_display_lkpi.py

iosys-map.h (E-LKPI-IOSYS) runs xe/display/xe_dsb_buffer.c's accessors; iopoll.h (E-LKPI-IOPOLL) runs
drm_dp_helper.c's drm_dp_dpcd_poll_act_handled. Doubles live in kexts/BigSurfXe/tests/display/stubs.
"""
import importlib.util
import os
import subprocess
import tempfile
import unittest
from pathlib import Path

ROOT = Path(__file__).resolve().parents[2]
KEXT = ROOT / 'kexts/BigSurfXe'
BASE = KEXT / 'tests/display'
LKPI_INC = 'vendor/freebsd-src/sys/compat/linuxkpi/common/include/linux/'

spec = importlib.util.spec_from_file_location('fork_xe', ROOT / 'tools/fork-xe.py')
fx = importlib.util.module_from_spec(spec)
spec.loader.exec_module(fx)


def edited(rel, apply=True):
    """The vendored file at kext-relative `rel` with every fork edit for it applied (or pristine)."""
    text = (KEXT / rel).read_text()
    if apply:
        for e in fx.load(KEXT / 'fork_edits.py'):
            if e.path == rel:
                text, _ = fx._apply_one(text, e)
    return text


def between(text, start, end):
    a = text.index(start)
    return text[a:text.index(end, a) + len(end)]


def build(d, test, header, header_text, actual_marker, actual, extra=()):
    inc = Path(d) / 'inc/linux'
    inc.mkdir(parents=True)
    (inc / header).write_text(header_text)
    src = (BASE / test).read_text().replace(actual_marker, actual)
    fixture = Path(d) / test
    fixture.write_text(src)
    exe = fixture.with_suffix('')
    return subprocess.run(['clang', '-std=gnu11', '-g', '-fsanitize=address,undefined', '-fno-sanitize-recover=all',
                           '-Wall', '-Werror', '-Wno-unused-function', *extra, '-I' + str(inc.parent),
                           '-I' + str(BASE / 'stubs'), str(fixture), '-o', str(exe)],
                          capture_output=True, text=True), exe


def run(exe):
    return subprocess.run([str(exe)], capture_output=True, text=True, env=dict(os.environ, ASAN_OPTIONS='detect_leaks=0'))


class IosysMap(unittest.TestCase):
    def dsb(self):
        text = (KEXT / 'vendor/linux-6.14/drivers/gpu/drm/xe/display/xe_dsb_buffer.c').read_text()
        a = text.index('u32 intel_dsb_buffer_ggtt_offset(')
        return text[a:text.index('\n}\n', text.index('void intel_dsb_buffer_memset(')) + 3]

    def test_dsb_words_reach_the_buffer(self):
        with tempfile.TemporaryDirectory() as d:
            result, exe = build(d, 'IosysMapTests.c', 'iosys-map.h', edited(LKPI_INC + 'iosys-map.h'),
                                '// ACTUAL_DSB_BUFFER', self.dsb())
            self.assertEqual(result.returncode, 0, result.stderr[-3000:])
            r = run(exe)
            self.assertEqual(r.returncode, 0, r.stderr[-3000:])
            self.assertIn('iosys map PASS', r.stdout)

    def test_pristine_macro_self_initialises(self):
        """Control: the unedited header makes intel_dsb_buffer_write read its own uninitialised temporary."""
        with tempfile.TemporaryDirectory() as d:
            result, _ = build(d, 'IosysMapTests.c', 'iosys-map.h', edited(LKPI_INC + 'iosys-map.h', apply=False),
                              '// ACTUAL_DSB_BUFFER', self.dsb())
            self.assertNotEqual(result.returncode, 0)
            self.assertIn('uninitialized when used within its own initialization', result.stderr)


class Iopoll(unittest.TestCase):
    def test_act_poll(self):
        text = (KEXT / 'vendor/drm-kmod/drivers/gpu/drm/display/drm_dp_helper.c').read_text()
        actual = between(text, 'int drm_dp_dpcd_poll_act_handled(', '\nEXPORT_SYMBOL(drm_dp_dpcd_poll_act_handled);')
        with tempfile.TemporaryDirectory() as d:
            result, exe = build(d, 'IopollTests.c', 'iopoll.h', edited(LKPI_INC + 'iopoll.h'),
                                '// ACTUAL_ACT_POLL', actual)
            self.assertEqual(result.returncode, 0, result.stderr[-3000:])
            r = run(exe)
            self.assertEqual(r.returncode, 0, r.stderr[-3000:])
            self.assertIn('iopoll PASS', r.stdout)


if __name__ == '__main__':
    unittest.main()
