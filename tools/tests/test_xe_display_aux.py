"""#107 S1: I2C over DP AUX through LinuxKPI's i2c_transfer and drm_dp_helper.c's algorithm, against a sink double.
Run: python3 -I tools/tests/test_xe_display_aux.py
"""
import os
import re
import subprocess
import tempfile
import unittest
from pathlib import Path

ROOT = Path(__file__).resolve().parents[2]
KEXT = ROOT / 'kexts/BigSurfXe'
BASE = KEXT / 'tests/display'
I2C_H = KEXT / 'vendor/freebsd-src/sys/compat/linuxkpi/common/include/linux/i2c.h'
DP_HELPER = KEXT / 'vendor/drm-kmod/drivers/gpu/drm/display/drm_dp_helper.c'


def cut(text, start, end, include_end=False):
    a = text.index(start)
    b = text.index(end, a)
    return text[a:b + (len(end) if include_end else 0)]


def lkpi_i2c():
    t = I2C_H.read_text()
    defines = '\n'.join(l for l in t.splitlines() if re.match(r'#define\s+I2C_(M|FUNC|MAX)_', l))
    return '\n'.join([defines, cut(t, 'struct i2c_adapter {', 'int lkpi_i2c_add_adapter('),
                      cut(t, 'static inline int\ndo_i2c_transfer(', '/* Unlocked version of i2c_transfer */')])


def dp_i2c():
    t = DP_HELPER.read_text()
    return '\n'.join([cut(t, 'static u32 drm_dp_i2c_functionality(', 'static const struct i2c_lock_operations drm_dp_i2c_lock_ops = {'),
                      cut(t, 'static const struct i2c_lock_operations drm_dp_i2c_lock_ops = {', '\n};\n', True),
                      cut(t, 'void drm_dp_aux_init(struct drm_dp_aux *aux)', 'EXPORT_SYMBOL(drm_dp_aux_init);')])


class AuxI2c(unittest.TestCase):
    def test_edid_reads_over_aux(self):
        with tempfile.TemporaryDirectory() as d:
            fixture = Path(d) / 'AuxI2cTests.c'
            fixture.write_text((BASE / 'AuxI2cTests.c').read_text()
                               .replace('// ACTUAL_LKPI_I2C', lkpi_i2c()).replace('// ACTUAL_DP_I2C', dp_i2c()))
            exe = fixture.with_suffix('')
            subprocess.run(['clang', '-std=gnu11', '-g', '-fsanitize=address,undefined', '-fno-sanitize-recover=all',
                            '-Wall', '-Werror', '-Wno-unused-function', '-I' + str(BASE / 'stubs'),
                            '-I' + str(KEXT / 'vendor/drm-kmod/include'), str(fixture), '-o', str(exe)], check=True)
            r = subprocess.run([str(exe)], capture_output=True, text=True, env=dict(os.environ, ASAN_OPTIONS='detect_leaks=0'))
            self.assertEqual(r.returncode, 0, r.stderr[-3000:])
            self.assertIn('aux i2c PASS', r.stdout)


if __name__ == '__main__':
    unittest.main()
