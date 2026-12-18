"""#107 S1: intel_dmc.c's parser on the DMC blob profile disp embeds. Run: python3 -I tools/tests/test_xe_display_dmc.py

The blob is read as data from refs/linux-firmware at the path, size and SHA-256 of
kexts/BigSurfXe/firmware-disp/firmware.lock; the parser is pasted from the vendored intel_dmc.c and built with the
real intel_dmc_regs.h/i915_reg_defs.h and the doubles in kexts/BigSurfXe/tests/display.
"""
import hashlib
import os
import subprocess
import tempfile
import unittest
from pathlib import Path

ROOT = Path(__file__).resolve().parents[2]
KEXT = ROOT / 'kexts/BigSurfXe'
BASE = KEXT / 'tests/display'
DISPLAY = KEXT / 'vendor/drm-kmod/drivers/gpu/drm/i915/display'
I915 = KEXT / 'vendor/linux-6.14/drivers/gpu/drm/i915'


def lock_row(name):
    rows = (KEXT / 'firmware-disp/firmware.lock').read_text().splitlines()
    header = rows[0].split('\t')
    for line in rows[1:]:
        row = dict(zip(header, line.split('\t')))
        if row['name'] == name:
            return row
    raise KeyError(name)


def cut(text, start, end):
    a = text.index(start)
    return text[a:text.index(end, a)]


def parser_source():
    t = (DISPLAY / 'intel_dmc.c').read_text()
    return '\n'.join([
        cut(t, 'enum intel_dmc_id {', 'static const char *dmc_firmware_param('),
        cut(t, '#define DMC_VERSION(major, minor)', '#define DMC_PATH(platform)'),
        cut(t, '#define DMC_DEFAULT_FW_OFFSET', 'static void gen9_set_dc_state_debugmask('),
        cut(t, 'static bool is_dmc_evt_ctl_reg(', 'void intel_dmc_load_program('),
        cut(t, 'static bool fw_info_matches_stepping(', 'static void intel_dmc_runtime_pm_get('),
    ])


class DmcParse(unittest.TestCase):
    def test_pinned_xe2lpd_blob(self):
        row = lock_row('i915/xe2lpd_dmc.bin')
        blob = ROOT / 'refs' / row['ref'] / row['path']
        if not blob.is_file():
            self.skipTest('refs/linux-firmware not fetched')
        data = blob.read_bytes()
        self.assertEqual((len(data), hashlib.sha256(data).hexdigest()), (int(row['size']), row['sha256']))
        with tempfile.TemporaryDirectory() as d:
            fixture = Path(d) / 'DmcParseTests.c'
            fixture.write_text((BASE / 'DmcParseTests.c').read_text().replace('// ACTUAL_DMC_PARSE', parser_source()))
            exe = fixture.with_suffix('')
            subprocess.run(['clang', '-std=gnu11', '-g', '-fsanitize=address,undefined', '-fno-sanitize-recover=all',
                            '-Wall', '-Werror', '-Wno-unused-function', '-I' + str(BASE / 'stubs'),
                            '-I' + str(DISPLAY), '-I' + str(I915), str(fixture), '-o', str(exe)], check=True)
            # LNL display steppings (intel_step.c); '*'-entries in the package cover the rest
            for step in ('A0', 'B0', 'C0'):
                with self.subTest(step=step):
                    r = subprocess.run([str(exe), str(blob), step], capture_output=True, text=True,
                                       env=dict(os.environ, ASAN_OPTIONS='detect_leaks=0'))
                    self.assertEqual(r.returncode, 0, r.stderr[-2000:])
                    self.assertIn('dmc parse PASS', r.stdout)


if __name__ == '__main__':
    unittest.main()
