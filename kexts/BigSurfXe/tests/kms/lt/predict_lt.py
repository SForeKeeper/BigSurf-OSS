"""#127 X4: build LtOrder.c with Linux's own end-of-training code pasted in and run it.

Pasted from the vendored drm-kmod tree the port compiles, with the fork edits (E-DISP-LTCLEAR):
intel_dp_training_pattern_set_reg, intel_dp_disable_dpcd_training_pattern, intel_dp_link_train_all_phys,
intel_dp_128b132b_link_train and intel_dp_stop_link_train (intel_dp_link_training.c); enum drm_dp_phy and the
DPCD training-pattern addresses from drm_dp.h. LtOrder.c holds the doubles: the per-phy training, the source's
DP_TP_CTL pattern and idle writes, and the AUX as one ordered event log. The text helpers come from
../panel/predict_panel.py. Exit 0 when every check holds.
Run: python3 -I kexts/BigSurfXe/tests/kms/lt/predict_lt.py [--vendored]   (--vendored: the tree without the edits)
"""
import importlib.util
import os
import re
import subprocess
import sys
import tempfile
from pathlib import Path

sys.dont_write_bytecode = True   # the host run checks that no source changes while it runs
HERE = Path(__file__).resolve().parent
spec = importlib.util.spec_from_file_location('predict_panel', HERE.parent / 'panel/predict_panel.py')
pp = importlib.util.module_from_spec(spec)
spec.loader.exec_module(pp)
LT = ['intel_dp_training_pattern_set_reg', 'intel_dp_disable_dpcd_training_pattern', 'intel_dp_link_train_all_phys',
      'intel_dp_128b132b_link_train', 'intel_dp_stop_link_train']
DP_NAMES = ['DP_TRAINING_PATTERN_SET', 'DP_TRAINING_PATTERN_DISABLE', 'DP_TRAINING_PATTERN_2', 'DP_PHY_LTTPR',
            '__DP_LTTPR1_BASE', '__DP_LTTPR2_BASE', 'DP_LTTPR_BASE', 'DP_LTTPR_REG',
            'DP_TRAINING_PATTERN_SET_PHY_REPEATER1', 'DP_TRAINING_PATTERN_SET_PHY_REPEATER']


def dp_defines():
    text = pp.src(pp.INC / 'drm/display/drm_dp.h')
    out = [pp.between(text, 'enum drm_dp_phy {', '};', True)]
    for name in DP_NAMES:
        m = re.search(r'(?m)^#\s*define\s+' + re.escape(name) + r'\b(?:[^\n]*\\\n)*[^\n]*', text)
        if not m:
            raise KeyError(name)
        out.append(m.group(0))
    return '\n'.join(out)


def code(vendored):
    path = pp.DISP / 'intel_dp_link_training.c'
    text = pp.src(path) if vendored else pp.forked(path)
    return '\n'.join(pp.fn(text, n) for n in LT)


def build(out_dir, vendored=False):
    text = (HERE / 'LtOrder.c').read_text()
    for marker, body in (('// ACTUAL_DP', dp_defines()), ('// ACTUAL_CODE', code(vendored))):
        assert marker in text, marker
        text = text.replace(marker, body)
    fixture = Path(out_dir) / 'LtOrder.c'
    fixture.write_text(text)
    exe = Path(out_dir) / 'lt-order'
    r = subprocess.run(['clang', '-std=gnu11', '-g', '-fsanitize=address,undefined', '-fno-sanitize-recover=all',
                        '-Wall', '-Werror', '-Wno-unused-function', '-ferror-limit=40', str(fixture), '-o', str(exe)],
                       capture_output=True, text=True)
    return exe, r


def main(argv):
    vendored = '--vendored' in argv
    with tempfile.TemporaryDirectory() as d:
        exe, r = build(d, vendored)
        if r.returncode:
            sys.stderr.write(r.stderr[-6000:])
            return r.returncode
        r = subprocess.run([str(exe)], env=dict(os.environ, ASAN_OPTIONS='detect_leaks=0'))
        return r.returncode


if __name__ == '__main__':
    sys.exit(main(sys.argv[1:]))
