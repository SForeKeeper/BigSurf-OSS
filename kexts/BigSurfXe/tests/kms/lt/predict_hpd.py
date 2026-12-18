"""#127 X4: build HpdBlock.c with Linux's own HPD pulse dispatch and link-training entry/exit pasted in, and run it.

Pasted from the vendored drm-kmod tree the port compiles, with the fork edits (E-DISP-HPDBLOCK*):
struct intel_hotplug (intel_display_core.h), enum hpd_pin (intel_display_limits.h), for_each_hpd_pin
(intel_display.h), from intel_hotplug.c the pulse dispatch (intel_hpd_irq_handler, i915_digport_work_func,
intel_hpd_trigger_irq) and, when present, the block helpers and queue_work_for_missed_irqs, and from
intel_dp_link_training.c intel_dp_start_link_train and intel_dp_stop_link_train. HpdBlock.c holds the doubles:
the work queue run by the test at the points the dp_wq thread could run, the sink's pulse handler, the LTTPR mode
write of intel_dp_init_lttpr_and_dprx_caps and the training itself, logged in one sequence. Exit 0 when every check
holds. Run: python3 -I kexts/BigSurfXe/tests/kms/lt/predict_hpd.py [--vendored]   (--vendored: without the edits)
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
HOTPLUG = ['intel_encoder_has_hpd_pulse', 'hpd_pin_has_pulse', 'hpd_pin_is_blocked', 'get_blocked_hpd_pin_mask',
           'i915_digport_work_func', 'intel_hpd_trigger_irq', 'intel_hpd_irq_handler', 'queue_work_for_missed_irqs',
           'block_hpd_pin', 'unblock_hpd_pin', 'intel_hpd_block', 'intel_hpd_unblock', 'intel_hpd_clear_and_unblock']
LT = ['intel_dp_start_link_train', 'intel_dp_stop_link_train']


def text(path, vendored):
    return pp.src(path) if vendored else pp.forked(path)


def types(vendored):
    core = text(pp.DISP / 'intel_display_core.h', vendored)
    limits = pp.src(pp.DISP / 'intel_display_limits.h')
    disp = pp.src(pp.DISP / 'intel_display.h')
    return '\n'.join([pp.between(limits, 'enum hpd_pin {', '};', True),
                      pp.defines(disp, ['for_each_hpd_pin']),
                      pp.between(core, 'struct intel_hotplug {', '\n};', True)])


def code(vendored):
    hp = text(pp.DISP / 'intel_hotplug.c', vendored)
    lt = text(pp.DISP / 'intel_dp_link_training.c', vendored)
    out = []
    for n in HOTPLUG:
        try:
            out.append(pp.fn(hp, n))
        except KeyError:
            if not vendored:
                raise
    out += [pp.fn(lt, n) for n in LT]
    return '\n'.join(out)


def build(out_dir, vendored=False):
    src = (HERE / 'HpdBlock.c').read_text()
    for marker, body in (('// ACTUAL_TYPES', types(vendored)), ('// ACTUAL_CODE', code(vendored))):
        assert marker in src, marker
        src = src.replace(marker, body)
    fixture = Path(out_dir) / 'HpdBlock.c'
    fixture.write_text(src)
    exe = Path(out_dir) / 'hpd-block'
    r = subprocess.run(['clang', '-std=gnu11', '-g', '-fsanitize=address,undefined', '-fno-sanitize-recover=all',
                        '-Wall', '-Werror', '-Wno-unused-function', '-Wno-unused-variable', '-ferror-limit=40',
                        str(fixture), '-o', str(exe)], capture_output=True, text=True)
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
