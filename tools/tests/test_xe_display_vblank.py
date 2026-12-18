"""#107 S1: drm_vblank_work on LinuxKPI's kthread worker over NullMoth's taskqueue, in the selftest host harness.
Run: python3 -I tools/tests/test_xe_display_vblank.py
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
BASE = KEXT / 'tests/display'
HOST = KEXT / 'tests/selftest/host'
LKPI = KEXT / 'vendor/freebsd-src/sys/compat/linuxkpi/common'
DRM = KEXT / 'vendor/drm-kmod/drivers/gpu/drm'
FORKED = {'BSXE_SCHED_SRC': 'vendor/freebsd-src/sys/compat/linuxkpi/common/src/linux_schedule.c',
          'BSXE_TASK_SRC': 'shim/nullmoth/bsdcompat/src/nmx_task.c'}

spec = importlib.util.spec_from_file_location('fork_xe', ROOT / 'tools/fork-xe.py')
fx = importlib.util.module_from_spec(spec)
spec.loader.exec_module(fx)


def edited(rel):
    text = (KEXT / rel).read_text()
    for e in fx.load(KEXT / 'fork_edits.py'):
        if e.path == rel:
            text, _ = fx._apply_one(text, e)
    return text


def cut(text, start, end, include_end=False):
    a = text.index(start)
    b = text.index(end, a)
    return text[a:b + (len(end) if include_end else 0)]


def macro(text, name):
    """A #define and its continuation lines."""
    lines = text.split('\n')
    i = next(k for k, line in enumerate(lines) if re.match(r'#define\s+%s\(' % re.escape(name), line))
    out = [lines[i]]
    while out[-1].endswith('\\'):
        i += 1
        out.append(lines[i])
    return '\n'.join(out)


def sources():
    kth = edited('vendor/freebsd-src/sys/compat/linuxkpi/common/include/linux/kthread.h')
    kthc = edited('vendor/freebsd-src/sys/compat/linuxkpi/common/src/linux_kthread.c')
    wait = edited('vendor/freebsd-src/sys/compat/linuxkpi/common/include/linux/wait.h')
    work = edited('vendor/drm-kmod/drivers/gpu/drm/drm_vblank_work.c')
    internal = (DRM / 'drm_internal.h').read_text()
    kthread = '\n'.join([
        cut(kth, 'struct kthread_worker {', 'struct task_struct;') if 'struct task_struct;' in
        kth[kth.index('struct kthread_worker {'):kth.index('#define\tkthread_run(')] else
        cut(kth, 'struct kthread_worker {', '#define\tkthread_run('),
        'task_fn_t lkpi_kthread_work_fn;\ntask_fn_t lkpi_kthread_worker_init_fn;',
        cut(kth, '#define kthread_create_worker(', '#endif /* _LINUXKPI_LINUX_KTHREAD_H_ */'),
        cut(kthc, 'void\nlkpi_kthread_work_fn(', '\n}\n', True),
        cut(kthc, 'void\nlkpi_kthread_worker_init_fn(', '\n}\n', True)])
    waits = macro(wait, '__wait_event_common') + '\n' + macro(wait, 'wait_event_lock_irq')
    vblank = cut(internal, 'static inline bool drm_vblank_passed(', '\n}\n', True) + '\n' + \
        work[work.index('void drm_handle_vblank_works('):]
    return kthread, waits, vblank


class VblankWork(unittest.TestCase):
    def test_vblank_work_on_the_shim_taskqueue(self):
        kthread, waits, vblank = sources()
        with tempfile.TemporaryDirectory() as d:
            d = Path(d)
            defs = []
            for macro_name, rel in FORKED.items():
                copy = d / Path(rel).name
                copy.write_text(edited(rel))
                defs.append(f'-D{macro_name}="{copy}"')
            fixture = d / 'VblankWorkTests.c'
            fixture.write_text((BASE / 'VblankWorkTests.c').read_text()
                               .replace('// ACTUAL_LKPI_KTHREAD', kthread).replace('// ACTUAL_LKPI_WAIT', waits)
                               .replace('// ACTUAL_VBLANK_WORK', vblank))
            flags = ['-std=gnu11', '-g', '-fsanitize=address,undefined', '-fno-sanitize-recover=all', '-Wall',
                     '-Werror', '-Wno-unused-parameter', '-Wno-sign-compare', '-Wno-pointer-sign',
                     '-Wno-unused-function', '-I' + str(HOST / 'kinclude'), '-I' + str(HOST),
                     '-idirafter', str(KEXT / 'shim/nullmoth/bsdcompat/include'), '-DCK_USE_CC_BUILTINS=1']
            objs = []
            for src in [fixture] + [HOST / n for n in ('kenv_linux_schedule.c', 'kenv_nmx_sleep.c',
                                                         'kenv_nmx_task.c', 'hostkpi_k.c', 'host_os.c')]:
                obj = d / (src.stem + '.o')
                r = subprocess.run(['xcrun', 'clang', *flags, *defs, '-c', str(src), '-o', str(obj)],
                                   capture_output=True, text=True, cwd=HOST)
                self.assertEqual(r.returncode, 0, f'{src.name}:\n' + r.stderr[-4000:])
                objs.append(str(obj))
            exe = d / 'vblank_work'
            r = subprocess.run(['xcrun', 'clang', '-fsanitize=address,undefined', *objs, '-o', str(exe)],
                               capture_output=True, text=True)
            self.assertEqual(r.returncode, 0, r.stderr[-4000:])
            try:
                r = subprocess.run([str(exe)], capture_output=True, text=True, timeout=60,
                                   env=dict(os.environ, ASAN_OPTIONS='detect_leaks=0'))
            except subprocess.TimeoutExpired as e:
                self.fail('hung after: ' + (e.stderr.decode() if isinstance(e.stderr, bytes) else str(e.stderr))[-1500:])
            self.assertEqual(r.returncode, 0, r.stdout[-2000:] + r.stderr[-3000:])
            self.assertIn('vblank work PASS', r.stdout + r.stderr)   # hostkpi routes printf to the host log


if __name__ == '__main__':
    unittest.main()
