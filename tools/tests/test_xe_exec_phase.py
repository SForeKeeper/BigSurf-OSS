"""#416 E-EXEC-PHASE: xe_exec_ioctl's phase timing adds up and leaves the ioctl's result and call order alone.
Run: python3 -I tools/tests/test_xe_exec_phase.py

xe_exec.c (xe_exec_fn to the end; edited and pristine) and glue/xe/bsxe_exec_phase.c are compiled with the doubles
in kexts/BigSurfXe/tests/exec/ExecPhaseTests.c. Each double advances a fake mach_absolute_time by a known cost; the
vm->lock read "blocks" 3 ms and wakes on another CPU.
"""
import importlib.util
import os
import subprocess
import tempfile
import unittest
from pathlib import Path

ROOT = Path(__file__).resolve().parents[2]
KEXT = ROOT / 'kexts/BigSurfXe'
EXEC_C = 'vendor/linux-6.14/drivers/gpu/drm/xe/xe_exec.c'
SCRIPTS = ('ok', 'retry', 'no-batch', 'job-err', 'nomem')
PHASES = ('args', 'mode', 'vm-lock', 'exec-lock', 'job-create', 'deps', 'arm-push', 'unlock')

spec = importlib.util.spec_from_file_location('fork_xe', ROOT / 'tools/fork-xe.py')
fx = importlib.util.module_from_spec(spec)
spec.loader.exec_module(fx)


def exec_source(edited):
    text = (KEXT / EXEC_C).read_text()
    if edited:
        for e in fx.load(KEXT / 'fork_edits.py'):
            if e.path == EXEC_C:
                text, _ = fx._apply_one(text, e)
    return text[text.index('static int xe_exec_fn('):]


def decls():
    h = (KEXT / 'glue/include/bsxe_hooks.h').read_text()
    a = h.index('/* #416 (glue/xe/bsxe_exec_phase.c)')
    b = h.index('\n', h.index('int  bsxe_ep_format(', a))
    return h[a:b + 1]


def ep_source():
    src = (KEXT / 'glue/xe/bsxe_exec_phase.c').read_text()
    return '\n'.join(l for l in src.split('\n') if not l.startswith('#include'))


def parse(out):
    lines = out.strip().split('\n')
    r = {'rc': int(lines[0].split('=')[1]), 'trace': lines[1].split('=', 1)[1],
         'elapsed': int(lines[2].split('=')[1]), 'rows': {}}
    if len(lines) > 3:
        r['head'] = dict(t.split('=') for t in lines[3].split())
        for l in lines[4:]:
            name, rest = l.split(' ', 1)
            r['rows'][name] = dict(t.split('=') for t in rest.split())
    return r


class ExecPhase(unittest.TestCase):
    runs = {}

    @classmethod
    def setUpClass(cls):
        test = (KEXT / 'tests/exec/ExecPhaseTests.c').read_text()
        for tag in ('// ACTUAL_EP_DECLS', '// ACTUAL_EP_SOURCE', '// ACTUAL_XE_EXEC'):
            assert tag in test, tag
        with tempfile.TemporaryDirectory() as d:
            for edited in (True, False):
                src = (test.replace('// ACTUAL_EP_DECLS', decls()).replace('// ACTUAL_EP_SOURCE', ep_source())
                       .replace('// ACTUAL_XE_EXEC', exec_source(edited)))
                path = Path(d) / ('ep%d.c' % edited)
                path.write_text(src)
                exe = path.with_suffix('')
                r = subprocess.run(['xcrun', 'clang', '-std=gnu11', '-g', '-Wall', '-Werror', '-Wno-unused-function',
                                    '-Wno-unused-variable', '-fsanitize=address,undefined',
                                    '-fno-sanitize-recover=all'] + (['-DEDITED'] if edited else []) +
                                   [str(path), '-o', str(exe)], capture_output=True, text=True)
                if r.returncode:
                    raise AssertionError(r.stderr[-4000:])
                for s in (*SCRIPTS, "off", "nomem-off"):
                    p = subprocess.run([str(exe), s], capture_output=True, text=True, timeout=60,
                                       env=dict(os.environ, ASAN_OPTIONS='detect_leaks=0'))
                    if p.returncode:
                        raise AssertionError(s + p.stdout[-2000:] + p.stderr[-2000:])
                    cls.runs[(edited, s)] = parse(p.stdout)

    def test_boot_option_sets_the_clock_gate_and_registry_value(self):
        service = (KEXT / 'glue/xnu/service/BigSurfXe.cpp').read_text()
        start = service.index('static bool gpuStatsRequested(')
        configure = service.index('static void configureGpuStats(', start)
        function = service[start:service.index('\n}', configure) + 2]
        fixture = (KEXT / 'tests/exec/GpuStatsBoot.cpp').read_text().replace('// SERVICE_CONFIG', function)
        with tempfile.TemporaryDirectory() as tmp:
            path = Path(tmp) / 'boot.cpp'
            path.write_text(fixture)
            exe = path.with_suffix('')
            subprocess.run(['xcrun', 'clang++', '-std=c++17', '-Wall', '-Werror', str(path), '-o', str(exe)], check=True)
            subprocess.run([str(exe)], check=True)

    def test_disabled_exec_skips_phase_writers_and_submits_normally(self):
        off, native = self.runs[(True, 'off')], self.runs[(False, 'ok')]
        self.assertEqual((off['rc'], off['trace'], off['elapsed']), (native['rc'], native['trace'], native['elapsed']))
        self.assertEqual(off['head']['calls'], '0')
        self.assertTrue(all(row['count'] == '0' for name, row in off['rows'].items() if name != 'lock-fail'))

    def test_result_and_call_order_unchanged(self):
        for s in SCRIPTS:
            with self.subTest(s):
                e, p = self.runs[(True, s)], self.runs[(False, s)]
                self.assertEqual(e['rc'], p['rc'])
                self.assertEqual(e['trace'], p['trace'])
                self.assertEqual(e['elapsed'], p['elapsed'])
        self.assertEqual(self.runs[(True, 'ok')]['rc'], 0)
        self.assertEqual(self.runs[(True, 'job-err')]['rc'], -12)

    def test_phases_add_up_to_the_call(self):
        for s in SCRIPTS:
            with self.subTest(s):
                r = self.runs[(True, s)]
                rows = r['rows']
                total = int(rows['total']['total-ns'])
                self.assertEqual(total, r['elapsed'])
                self.assertEqual(sum(int(rows[k]['total-ns']) for k in PHASES), total)
                self.assertEqual(rows['total']['count'], '1')
                self.assertEqual(r['head']['calls'], '1')
                for k in PHASES + ('total',):
                    self.assertEqual(sum(int(x) for x in rows[k]['h'].split(',')), int(rows[k]['count']))
                self.assertEqual(rows['pm-get']['count'], '0')

    def test_phases_name_their_cost(self):
        rows = self.runs[(True, 'ok')]['rows']
        # vm-lock: the 3 ms read of vm->lock (plus userptr_check_repin), woken on another CPU
        self.assertEqual(rows['vm-lock']['total-ns'], str(3000000 + 1000))
        self.assertEqual(rows['vm-lock']['moved'], '1')
        self.assertEqual(rows['vm-lock']['over-1ms'], '1')
        self.assertEqual(rows['vm-lock']['h'].split(',')[12], '1')       # [2^21, 2^22) ns
        self.assertEqual(rows['exec-lock']['total-ns'], '800000')
        self.assertEqual(rows['exec-lock']['moved'], '0')
        self.assertEqual(rows['job-create']['total-ns'], str(1000 + 50000))   # is_closed_or_banned, job_create
        self.assertEqual(rows['mode']['total-ns'], str(1000 + 7000))          # find_exec_mode, get_mode
        self.assertTrue(int(rows['unlock']['total-ns']) >= 400000)            # drm_exec_fini
        self.assertEqual(self.runs[(True, 'ok')]['head']['calls-moved'], '1')

    def test_retry_and_errors(self):
        r = self.runs[(True, 'retry')]
        self.assertEqual(r['head']['retries'], '1')
        self.assertEqual(r['rows']['exec-lock']['total-ns'], str(2 * 800000 + 1000))   # + should_retry
        self.assertEqual(r['rows']['vm-lock']['total-ns'], str(2 * (3000000 + 1000)))
        self.assertEqual(self.runs[(True, 'job-err')]['head']['errors'], '1')
        nb = self.runs[(True, 'no-batch')]['rows']
        self.assertEqual(nb['exec-lock']['count'], '0')
        self.assertEqual(nb['vm-lock']['count'], '1')

    def test_a_validation_that_keeps_refusing_is_recorded_without_gpu_stats(self):
        # #1044: the fault is a drm_gpuvm_exec_lock that returns -ENOMEM on every call; xe retries it until
        # xe_vm_validate_should_retry's deadline (three retries here) and returns -ENOMEM to Mesa's retry loop.
        for s in ('nomem', 'nomem-off'):
            with self.subTest(s):
                r = self.runs[(True, s)]
                self.assertEqual(r['rc'], -12)
                fail = r['rows']['lock-fail']
                self.assertEqual((fail['retried'], fail['returned-enomem'], fail['returned-other']), ('3', '1', '0'))
                self.assertEqual((fail['last-step'], fail['last-err']), ('lock', '-12'))
        self.assertEqual(self.runs[(True, 'nomem-off')]['head']['calls'], '0')
        ok = self.runs[(True, 'ok')]['rows']['lock-fail']
        self.assertEqual((ok['retried'], ok['returned-enomem']), ('0', '0'))
        self.assertEqual(self.runs[(True, 'retry')]['rows']['lock-fail']['retried'], '1')


if __name__ == '__main__':
    unittest.main(verbosity=2)
