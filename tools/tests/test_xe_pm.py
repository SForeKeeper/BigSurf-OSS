"""The xe device across S4 and S0ix on the host.

kexts/BigSurfXe/tests/pm/PmTests.c gets the fork-edited xe_pm.c and xe_bo_evict.c (vendored 6.14), the glue's
glue/stages/bsxe_stage_pm.c (bsxe_sx_suspend/bsxe_sx_resume) and glue/display/bsxe_kms_pm.c (the bridge's framebuffer
GGTT nodes), all without their includes, on the device, GT, BO, GGTT and display doubles of tests/pm/pm_double.h.
Run: python3 -I tools/tests/test_xe_pm.py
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
BASE = KEXT / 'tests/pm'

spec = importlib.util.spec_from_file_location('fork_xe', ROOT / 'tools/fork-xe.py')
fx = importlib.util.module_from_spec(spec)
spec.loader.exec_module(fx)


def edited(rel):
    text = (KEXT / rel).read_text()
    for e in fx.load(KEXT / 'fork_edits.py'):
        if e.path == rel:
            text, _ = fx._apply_one(text, e)
    return text


def without_includes(text):
    return '\n'.join('' if line.startswith('#include ') else line for line in text.splitlines())


class Pm(unittest.TestCase):
    def test_gfx_pm_registration(self):
        source = (KEXT / 'glue/xnu/service/BigSurfXe.cpp').read_text()
        body = source[source.index('void BigSurfXe::pmWatchGfx()'):source.index('IOReturn BigSurfXe::setPowerState(')]
        fixture = (BASE / 'PmJoinTests.cpp').read_text()
        with tempfile.TemporaryDirectory() as d:
            src = Path(d) / 'PmJoinTests.cpp'
            src.write_text(fixture.replace('// ACTUAL_PM_JOIN', body))
            exe = Path(d) / 'pm-join-tests'
            subprocess.run(['xcrun', 'clang++', '-std=c++17', '-Wall', '-Wextra', '-Werror',
                            '-fsanitize=address,undefined', str(src), '-o', str(exe)], check=True)
            subprocess.run([str(exe)], check=True)

    def test_suspend_resume(self):
        xe_display = edited(XE + 'display/xe_display.c')
        acpi_glue = (KEXT / 'glue/display/bsxe_display_stubs.c').read_text()
        parts = {
            '// ACTUAL_TO_IDLE': xe_display[xe_display.index('static bool suspend_to_idle(void)'):
                                           xe_display.index('static void xe_display_flush_cleanup_work(')],
            '// ACTUAL_ACPI_TARGET': acpi_glue[acpi_glue.index('static uint32_t bsxe_sleep_target'):
                                             acpi_glue.index('\n/*', acpi_glue.index('uint32_t acpi_target_system_state('))],
            '// ACTUAL_XE_PM': without_includes(edited(XE + 'xe_pm.c')),
            '// ACTUAL_BO_EVICT': without_includes(edited(XE + 'xe_bo_evict.c')),
            '// ACTUAL_STAGE_PM': without_includes((KEXT / 'glue/stages/bsxe_stage_pm.c').read_text()),
            '// ACTUAL_KMS_PM': without_includes((KEXT / 'glue/display/bsxe_kms_pm.c').read_text()),
        }
        text = (BASE / 'PmTests.c').read_text()
        for key, value in parts.items():
            self.assertIn(key, text)
            text = text.replace(key, value)
        with tempfile.TemporaryDirectory() as d:
            src = Path(d) / 'PmTests.c'
            src.write_text(text)
            exe = Path(d) / 'pm-tests'
            r = subprocess.run(['xcrun', 'clang', '-std=gnu11', '-g', '-Wall', '-Wextra', '-Werror',
                                '-Wno-unused-function', '-Wno-unused-parameter', '-Wno-unused-variable',
                                '-fsanitize=address,undefined', '-fno-sanitize-recover=all',
                                '-I' + str(BASE), '-I' + str(KEXT / 'glue/include'), '-I' + str(KEXT / 'glue/stages'),
                                str(src), '-o', str(exe)], capture_output=True, text=True)
            self.assertEqual(r.returncode, 0, r.stderr[-6000:])
            r = subprocess.run([str(exe)], capture_output=True, text=True,
                               env=dict(os.environ, ASAN_OPTIONS='detect_leaks=0'))
            self.assertEqual(r.returncode, 0, (r.stdout + r.stderr)[-4000:])
            self.assertIn('pm PASS', r.stdout)


if __name__ == '__main__':
    unittest.main()
