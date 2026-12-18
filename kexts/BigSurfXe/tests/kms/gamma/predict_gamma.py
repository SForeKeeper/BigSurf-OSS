"""#604: build GammaLut.c with Linux's own colour code pasted in and run it.

Pasted from the vendored drm-kmod tree the port compiles (intel_color.c, intel_crtc.c, intel_display_types.h,
drm_color_mgmt.h; intel_color_load_luts with the fork edits), the bridge's table fill (glue/xe/bsxe_kms_bridge.c)
and the #617 LUT record (glue/xe/bsxe_display_xe.c); the register macros from
intel_color_regs.h. The text helpers come from ../panel/predict_panel.py. Exit 0 when every check holds.
Run: python3 -I kexts/BigSurfXe/tests/kms/gamma/predict_gamma.py
"""
import importlib.util
import os
import subprocess
import sys
import tempfile
from pathlib import Path

sys.dont_write_bytecode = True   # the host run checks that no source changes while it runs
HERE = Path(__file__).resolve().parent
spec = importlib.util.spec_from_file_location('predict_panel', HERE.parent / 'panel/predict_panel.py')
pp = importlib.util.module_from_spec(spec)
spec.loader.exec_module(pp)
COLOR = ['lut_is_legacy', 'icl_gamma_mode', 'check_lut_size', 'intel_color_lut_pack', 'ilk_lut_10',
         'ilk_lut_10_pack', 'ilk_lut_write', 'ilk_lut_write_indexed', 'bdw_load_lut_10', 'ivb_load_lut_ext_max',
         'glk_load_lut_ext2_max', 'icl_load_luts', 'ivb_lut_10_size', 'bdw_read_lut_10', 'icl_has_post_csc_lut',
         'icl_has_pre_csc_lut', 'icl_read_luts']


def code():
    color = pp.src(pp.DISP / 'intel_color.c')
    crtc = pp.src(pp.DISP / 'intel_crtc.c')
    types = pp.src(pp.DISP / 'intel_display_types.h')
    mgmt = pp.src(pp.INC / 'drm/drm_color_mgmt.h')
    return '\n'.join([pp.fn(mgmt, 'drm_color_lut_extract'), pp.fn(types, 'intel_crtc_needs_color_update'),
                      *(pp.fn(color, n) for n in COLOR), pp.fn(crtc, 'intel_crtc_needs_vblank_work'),
                      pp.fn(pp.forked(pp.DISP / 'intel_color.c'), 'intel_color_load_luts')])   # #617 E-DISP-LUTLOADED


def lut_record():
    return pp.between(pp.src(pp.KEXT / 'glue/xe/bsxe_display_xe.c'),
                      '/* #617 record (pasted into tests/kms/gamma/GammaLut.c) */', '/* end of the #617 record */')


def bridge_fill():
    return pp.between(pp.src(pp.KEXT / 'glue/xe/bsxe_kms_bridge.c'),
                      '/* #604 fill (pasted into tests/kms/gamma/GammaLut.c) */', '/* end of the #604 fill */')


def build(out_dir):
    text = (HERE / 'GammaLut.c').read_text()
    for marker, body in (('// ACTUAL_LUT_RECORD', lut_record()), ('// ACTUAL_CODE', code()),
                         ('// ACTUAL_BRIDGE_FILL', bridge_fill())):
        assert marker in text, marker
        text = text.replace(marker, body)
    saved = pp.REG_HEADERS
    pp.REG_HEADERS = [pp.DISP / 'intel_color_regs.h']
    try:
        defs = pp.register_defines(text)
    finally:
        pp.REG_HEADERS = saved
    text = text.replace('#define LEGACY_LUT_LENGTH 256\n', '#define LEGACY_LUT_LENGTH 256\n' + defs + '\n', 1)
    fixture = Path(out_dir) / 'GammaLut.c'
    fixture.write_text(text)
    exe = Path(out_dir) / 'gamma-lut'
    r = subprocess.run(['clang', '-std=gnu11', '-g', '-fsanitize=address,undefined', '-fno-sanitize-recover=all',
                        '-Wall', '-Werror', '-Wno-unused-function', '-Wno-unused-variable', '-Wno-unused-const-variable',
                        '-ferror-limit=40', '-I' + str(HERE.parent / 'panel'), '-I' + str(pp.KEXT / 'glue/include'), str(fixture), '-o', str(exe)],
                       capture_output=True, text=True)
    return exe, r


def main(argv):
    with tempfile.TemporaryDirectory() as d:
        exe, r = build(d)
        if r.returncode:
            sys.stderr.write(r.stderr[-6000:])
            return r.returncode
        r = subprocess.run([str(exe), *argv], env=dict(os.environ, ASAN_OPTIONS='detect_leaks=0'))
        return r.returncode


if __name__ == '__main__':
    sys.exit(main(sys.argv[1:]))
