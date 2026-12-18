"""#128 X6e: build SdpWrite.c with Linux's own DIP writers pasted in and run it.

Pasted from the vendored drm-kmod tree the port compiles: hsw_infoframe_enable, hsw_dip_data_reg, hsw_dip_data_size,
hsw_write_infoframe, hsw_read_infoframe, infoframe_type_to_idx and intel_hdmi_infoframe_enable (intel_hdmi.c),
intel_write_dp_sdp and intel_dp_set_infoframes (intel_dp.c); the register macros from i915_reg.h. The text helpers
come from ../panel/predict_panel.py. Exit 0 when every check in SdpWrite.c holds.
Run: python3 -I kexts/BigSurfXe/tests/kms/sdp/predict_sdp.py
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
I915_REG = pp.KEXT / 'vendor/linux-6.14/drivers/gpu/drm/i915/i915_reg.h'
HDMI_H = pp.KEXT / 'vendor/drm-kmod/linuxkpi/bsd/include/linux/hdmi.h'


def headers():
    hdmi = pp.src(HDMI_H)
    return '\n'.join([
        pp.between(hdmi, 'enum hdmi_packet_type {', '};', True),
        pp.between(hdmi, 'enum hdmi_infoframe_type {', '};', True),
        pp.strip_includes(pp.src(pp.INC / 'drm/display/drm_dp.h')),
    ])


def code():
    hdmi = pp.src(pp.DISP / 'intel_hdmi.c')
    dp = pp.src(pp.DISP / 'intel_dp.c')
    return '\n'.join([
        *(pp.fn(hdmi, n) for n in ['hsw_infoframe_enable', 'hsw_dip_data_reg', 'hsw_dip_data_size',
                                   'hsw_write_infoframe', 'hsw_read_infoframe']),
        pp.between(hdmi, 'static const u8 infoframe_type_to_idx[]', ';', True),
        pp.fn(hdmi, 'intel_hdmi_infoframe_enable'),
        pp.fn(dp, 'intel_write_dp_sdp'), pp.fn(dp, 'intel_dp_set_infoframes'),
    ])


def register_defines(text):
    saved = pp.REG_HEADERS
    pp.REG_HEADERS = [I915_REG]
    try:
        return pp.register_defines(text)
    finally:
        pp.REG_HEADERS = saved


def build(out_dir):
    text = (HERE / 'SdpWrite.c').read_text()
    for marker, body in (('// ACTUAL_HEADERS', headers()), ('// ACTUAL_CODE', code())):
        assert marker in text, marker
        text = text.replace(marker, body)
    text = text.replace('// ---- doubles: registers', register_defines(text) + '\n// ---- doubles: registers', 1)
    fixture = Path(out_dir) / 'SdpWrite.c'
    fixture.write_text(text)
    exe = Path(out_dir) / 'sdp-write'
    r = subprocess.run(['clang', '-std=gnu11', '-g', '-fsanitize=address,undefined', '-fno-sanitize-recover=all',
                        '-Wall', '-Werror', '-Wno-unused-function', '-Wno-unused-variable', '-Wno-unused-const-variable',
                        '-ferror-limit=40', '-I' + str(HERE.parent / 'panel'), str(fixture), '-o', str(exe)],
                       capture_output=True, text=True)
    return exe, r


def main(argv):
    with tempfile.TemporaryDirectory() as d:
        exe, r = build(d)
        if r.returncode:
            sys.stderr.write(r.stderr)
            return r.returncode
        r = subprocess.run([str(exe), *argv], env=dict(os.environ, ASAN_OPTIONS='detect_leaks=0'))
        return r.returncode


if __name__ == '__main__':
    sys.exit(main(sys.argv[1:]))
