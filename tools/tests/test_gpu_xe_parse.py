"""Deploy-safety tests for tools/test-gpu-xe.py: --force-precheck never overrides the lease or boot-args
checks, and the uapi leak rules. The remote run uses a fake ssh transport (fixtures/xe/remote/scenarios.json)."""

import argparse
import contextlib
import importlib.util
import io
import json
from pathlib import Path
import plistlib
import runpy
import shlex
import struct
import tempfile
import unittest
from unittest import mock

HERE = Path(__file__).resolve().parent
ROOT = HERE.parents[1]
FIXTURES = HERE / 'fixtures/xe'
GOLDEN_UAPI = ROOT / 'kexts/BigSurfXe/tests/golden/ioreg-uapi-open-close.plist'

spec = importlib.util.spec_from_file_location('test_gpu_xe', ROOT / 'tools/test-gpu-xe.py')
xe = importlib.util.module_from_spec(spec)
spec.loader.exec_module(xe)


REMOTE = FIXTURES / 'remote'


class FakeSurface:
    """ssh stand-in driven by tools/tests/fixtures/xe/remote/scenarios.json.

    Precheck queries answer from `defaults` (+ scenario `overrides`); the sysctl write moves the scenario to
    `running` for `running_polls` polls and then to `after`. Unknown commands fail the test.
    """

    def __init__(self, test, scenario, defaults, tool, write_ok=True):
        self.test, self.s, self.tool = test, scenario, tool
        self.d = dict({'panic-list': '', 'uptime': '600\n', 'dmesg': ''}, **defaults)   # collect, --wait-uptime, dmesg
        self.host = 'owner@surface.example'
        self.sudo_password = defaults['sudo_password']
        self.phase, self.polls, self.writes, self.commands = 'before', 0, [], []
        self.write_ok = write_ok
        self.names = {command: name for name, command in xe.QUERIES.items()}

    def answer(self, name):
        value = self.s.get('overrides', {}).get(name, self.d[name])
        return (REMOTE / value[1:]).read_bytes() if value.startswith('@') else value.encode()

    def sysctl_text(self, phase):
        part = self.s['after' if phase == 'after' else 'before']
        results = part['results']
        state = f'running:{self.stage_index()}' if phase == 'running' else part['state']
        summary = ' '.join([f's{i}={results[i]}' for i in range(1, 7)] + [f'r={results[7]}'])
        return (f'state={state}\nstage={part["stage"]}\nrunning={self.stage_index() if phase == "running" else 0}\n'
                f'progress={part["progress"]}\nsummary={summary}\nwdog=0\nenv=\nuapi=\x01absent\n').encode()

    def stage_index(self):
        return xe.REMOTE_STAGES[self.s['stage']]

    def run(self, command, data=None, timeout=300, secret=False):
        self.commands.append(command)
        result = lambda out, code=0: self.tool['Result'](code, out, b'')
        if command == self.tool['READ_COMMAND']:
            if self.phase in ('requested', 'running'):
                self.polls += 1
                self.phase = 'running' if self.polls <= self.s['running_polls'] else 'after'
            return result(self.sysctl_text(self.phase))
        if command == self.tool['RESULTS_COMMAND']:
            part = self.s['after' if self.phase == 'after' else 'before']
            return result(struct.pack('<8i', *part['results']))
        if command == self.tool['LOG_RING_COMMAND']:
            return result((REMOTE / self.s['ring']).read_bytes())
        if command == self.tool['BOOT_ARGS_COMMAND']:
            return result(self.answer('boot-args'))
        if command.startswith("sudo -S -p '' /usr/sbin/sysctl -w debug.bigsurfxe_"):
            self.test.assertEqual((data, secret), (b'fixture-password\n', True))
            self.writes.append(command.rsplit('debug.bigsurfxe_', 1)[1])
            if not self.write_ok:
                return self.tool['Result'](1, b'', b'sysctl: debug.bigsurfxe_stage=2: Resource busy\n')
            if command.endswith(('stage=1', 'stage=2', 'stage=3', 'stage=4', 'stage=5', 'stage=6', 'stage=99',
                                 'rc6=1')):
                self.phase = 'requested'
            return result(b'')
        if command == xe.DMESG_COMMAND:   # after-capture: dmesg needs root (sudo -S, password on stdin)
            self.test.assertEqual((data, secret), (b'fixture-password\n', True))
            return result(self.answer('dmesg'))
        if command.startswith(f'cat {xe.PANIC_DIR}/'):   # collect: read-only copy of one panic report
            return result(self.s['panic_files'][shlex.split(command)[1].rsplit('/', 1)[1]])  # basename; Retired/ too
        name = self.names.get(command)
        self.test.assertIsNotNone(name, f'unexpected remote command {command!r}')
        if name == 'service':
            part = self.s['after' if self.phase == 'after' else 'before']
            data = (REMOTE / part['plist']).read_bytes()
            if self.phase == 'running':  # the worker publishes running:<n> while a stage runs
                root = plistlib.loads(data)
                root[0]['BigSurfXeState'] = f'running:{self.stage_index()}'
                data = plistlib.dumps(root)
            return result(data)
        if name == 'log-show':
            return result((REMOTE / self.s['log_show']).read_bytes())
        return result(self.answer(name))


class RemoteTests(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        import runpy
        cls.tool = runpy.run_path(str(ROOT / 'tools/stage-xe.py'))
        cls.data = json.loads((REMOTE / 'scenarios.json').read_text())

    def setUp(self):
        self.tmp = tempfile.TemporaryDirectory()
        self.root = Path(self.tmp.name)

    def tearDown(self):
        self.tmp.cleanup()

    def run_scenario(self, name, scenario=None, write_ok=True, **overrides):
        scenario = scenario or self.data['scenarios'][name]
        fake = FakeSurface(self, scenario, self.data['defaults'], self.tool, write_ok)
        now = [1000.0]
        args = argparse.Namespace(stage=scenario['stage'], output=self.root / name, force_precheck=False,
                                  lease_holder='D', wdog=0, sudo='password', host=None, access=None, scan_full=None)
        for key, value in overrides.items():
            setattr(args, key, value)

        def sleep(seconds):
            now[0] += seconds
        with contextlib.redirect_stdout(io.StringIO()):
            code, summary = xe.remote(ROOT, args, transport=fake, tool=self.tool, sleep=sleep, clock=lambda: now[0])
        return code, summary, fake, args.output

    def early_busy(self, **extra):
        """s2-gated-cfg-slow 136 s after boot with a busy WindowServer (the 2026-11-04 b3 run)."""
        refused = self.data['scenarios']['s2-refused-run-conditions']['overrides']
        overrides = {'clock': '{ sec = 1762247526, usec = 0 } Tue Nov  4 10:12:06 2026\n1762247662\n',
                     'windowserver-cpu': refused['windowserver-cpu'], **extra}
        return dict(self.data['scenarios']['s2-gated-cfg-slow'], overrides=overrides)

    def test_force_precheck_and_wdog_override(self):
        code, summary, fake, _ = self.run_scenario('forced-both', self.early_busy(), wdog=45,
                                                   force_precheck=['RUN-WINDOWSERVER-CPU', 'RUN-UPTIME'])
        self.assertEqual(code, 0)
        self.assertFalse(summary['run_conditions_met'])
        self.assertEqual(sorted(summary['forced_prechecks']), ['RUN-UPTIME', 'RUN-WINDOWSERVER-CPU'])
        self.assertEqual(fake.writes, ['wdog=45', 'stage=2'])
        self.assertEqual(next(r for r in summary['acceptance'] if r['check'] == 'RUN-PRECHECKS')['status'], 'forced')

    def test_force_precheck_is_selective(self):
        # Only the named check is forced; the unnamed RUN-UPTIME (136 s) still refuses with exit 3.
        code, summary, fake, out = self.run_scenario('forced-cpu', self.early_busy(),
                                                     force_precheck=['RUN-WINDOWSERVER-CPU'])
        self.assertEqual((code, fake.writes, summary['verdict']), (3, [], 'refused'))
        checks = {c['check']: c for c in json.loads((out / 'prechecks.json').read_text())}
        self.assertEqual(checks['RUN-UPTIME']['value'], 136)
        self.assertEqual((checks['RUN-WINDOWSERVER-CPU']['forced'], checks['RUN-UPTIME']['forced']), (True, False))
        self.assertEqual(summary['forced_prechecks'], ['RUN-WINDOWSERVER-CPU'])
        row = next(r for r in summary['acceptance'] if r['check'] == 'RUN-PRECHECKS')
        self.assertEqual(row['status'], 'fail')
        self.assertIn('forced: RUN-WINDOWSERVER-CPU', row['reason'])
        self.assertIn('not named: RUN-UPTIME', row['reason'])
        text = (out / 'summary.txt').read_text()
        self.assertRegex(text, r'forced RUN-WINDOWSERVER-CPU')
        self.assertRegex(text, r'\n  fail   RUN-UPTIME ')
        # Without any name nothing is forced.
        code, summary, fake, _ = self.run_scenario('forced-none', self.early_busy())
        self.assertEqual((code, fake.writes, summary['forced_prechecks']), (3, [], []))
        # Naming only the failed one runs the stage; the table marks it forced.
        cpu_only = self.early_busy(clock=self.data['defaults']['clock'])
        code, summary, fake, out = self.run_scenario('forced-cpu-only', cpu_only,
                                                     force_precheck=['RUN-WINDOWSERVER-CPU'])
        self.assertEqual((code, fake.writes, summary['forced_prechecks']), (0, ['stage=2'], ['RUN-WINDOWSERVER-CPU']))

    def test_lease_and_boot_args_never_forced(self):
        scenario = self.early_busy(lease='{"holder": "C"}\n')
        code, summary, fake, out = self.run_scenario('forced-lease', scenario,
                                                     force_precheck=['RUN-LEASE', 'RUN-UPTIME', 'RUN-WINDOWSERVER-CPU'])
        self.assertEqual((code, fake.writes), (3, []))
        checks = {c['check']: c for c in json.loads((out / 'prechecks.json').read_text())}
        self.assertFalse(checks['RUN-LEASE']['forced'])
        self.assertIn('not overridable: RUN-LEASE', next(r['reason'] for r in summary['acceptance']
                                                         if r['check'] == 'RUN-PRECHECKS'))
        every = self.data['scenarios']['s2-refused-run-conditions']['expect']['failed_prechecks']
        code, summary, fake, _ = self.run_scenario('s2-refused-run-conditions', force_precheck=every)
        self.assertEqual((code, fake.writes), (3, []))
        self.assertIn('not overridable: RUN-BOOTARGS-TLBTO, RUN-BOOTARGS-NO-V',
                      next(r['reason'] for r in summary['acceptance'] if r['check'] == 'RUN-PRECHECKS'))
        self.assertNotIn('RUN-BOOTARGS-NO-V', summary['forced_prechecks'])

    def test_force_precheck_command_line(self):
        out = str(self.root / 'cli')
        with mock.patch.object(xe, 'remote', return_value=(0, {})) as remote:
            self.assertEqual(xe.main(['remote', '--stage', '2', '--output', out, '--force-precheck',
                                      'RUN-WINDOWSERVER-CPU', '--force-precheck', 'RUN-UPTIME']), 0)
            self.assertEqual(remote.call_args.args[1].force_precheck, ['RUN-WINDOWSERVER-CPU', 'RUN-UPTIME'])
            xe.main(['remote', '--stage', '2', '--output', out])
            self.assertEqual(remote.call_args.args[1].force_precheck, [])
            for bad in (['--force-precheck'], ['--force-precheck', 'RUN-LEASE'],
                        ['--force-precheck', 'RUN-BOOTARGS-NO-V'], ['--force-precheck', 'uptime'],
                        ['--force-precheck', '--wdog', '45']):
                with self.subTest(argv=bad), contextlib.redirect_stderr(io.StringIO()), \
                        self.assertRaises(SystemExit) as raised:
                    xe.main(['remote', '--stage', '2', '--output', out, *bad])
                self.assertEqual(raised.exception.code, 2)
            self.assertEqual(remote.call_count, 2)


def d2_stats(**changes):
    """A current counter record shaped like the v2 golden, with appended v3 reset counters initially zero."""
    base = plistlib.loads(GOLDEN_UAPI.read_bytes())[0]['BigSurfXeUapi']
    stats = {k: base.get(k, 0) for k in xe.UAPI_COUNTERS}
    stats.update({'opens-live': 0, 'inflight': 0, 'umaps-live': 0, 'umap-bytes-live': 0, 'crit-over-1ms': 0})
    malloc = dict(base['malloc-inuse'])
    malloc.update(changes.pop('malloc', {}))
    stats.update(changes)
    return stats, malloc



class LeakRuleTests(unittest.TestCase):
    def stats(self, **changes):
        """A v1 record (an older kit, no suballoc counters) unless `changes` sets them."""
        stats, malloc = d2_stats(**changes)
        counted = all(k in changes for k in xe.UAPI_SA_COUNTERS)
        if not counted:
            for key in xe.UAPI_SA_COUNTERS + xe.UAPI_RESET_COUNTERS:
                stats.pop(key)
        return dict(stats, version=3 if counted else 1, **{'malloc-inuse': malloc})

    def test_steady_growth_live_nonzero(self):
        window = self.stats()
        steady = xe.leak_rule(window, [{'before': window, 'after': self.stats(ioctls=60, **{'jobs-submitted': 7,
                                                                                         'jobs-done': 7})}], 1)
        self.assertEqual(steady['status'], 'pass', steady)
        self.assertIn('pools and malloc-inuse not judged', steady['notes'][0])
        grown = xe.leak_rule(window, [{'before': window, 'after': self.stats(**{'syncobj-live': 1})}], 1)
        self.assertEqual(grown['status'], 'fail')
        self.assertIn('syncobj-live 1 != window-open 0', grown['problems'][0])
        live = xe.leak_rule(window, [{'before': window, 'after': self.stats(**{'opens-live': 1})}], 1)
        self.assertTrue(any('not quiet' in p for p in live['problems']))
        jobs = xe.leak_rule(window, [{'before': window, 'after': self.stats(**{'jobs-submitted': 9})}], 1)
        self.assertTrue(any('jobs-done' in p for p in jobs['problems']))
        records = xe.leak_rule(window, [{'before': window, 'after': self.stats(**{'lkpi-proc-records': 4,
                                                                                  'lkpi-thread-records': 14 + 65})}], 1)
        self.assertEqual(len(records['problems']), 2)
        self.assertEqual(xe.leak_rule(window, [{'before': window, 'after': None}])['status'], 'missing')
        self.assertEqual(xe.leak_rule(None, [])['status'], 'missing')

    def test_discovery_fixed_external_occupancy(self):
        base = self.stats(**{'opens-live':2, 'umaps-live':7, 'umap-bytes-live':8409088, 'bo-live':3})
        rounds = [{'before':dict(base), 'after':dict(base)} for _ in range(3)]
        self.assertTrue(xe.uapi_settled(base, base, discovery=True))
        self.assertFalse(xe.uapi_settled(base, base))
        self.assertEqual(xe.leak_rule(base, rounds, 3, discovery=True)['status'], 'pass')
        self.assertEqual(xe.leak_rule(base, rounds, 3)['status'], 'fail')
        for key in ('opens-live', 'umaps-live', 'umap-bytes-live', 'bo-live', 'inflight'):
            for side in ('before', 'after'):
                with self.subTest(key=key, side=side):
                    changed = [{'before':dict(r['before']), 'after':dict(r['after'])} for r in rounds]
                    changed[1][side][key] += 1
                    self.assertEqual(xe.leak_rule(base, changed, 3, discovery=True)['status'], 'fail')
                    self.assertFalse(xe.uapi_settled(changed[1][side], base, discovery=True))

    def test_pools_rounds(self):
        window = self.stats()
        first = self.stats(**{'ttm-pages-live': 8, 'malloc': {'drm': 70000}})
        rounds = [{'before': window, 'after': first}, {'before': first, 'after': first},
                  {'before': first, 'after': first}]
        self.assertEqual(xe.leak_rule(window, rounds, 3)['status'], 'pass')
        third = self.stats(**{'ttm-pages-live': 8, 'malloc': {'drm': 70001}})
        rounds[2]['after'] = third
        out = xe.leak_rule(window, rounds, 3)
        self.assertEqual(out['problems'], ['malloc-inuse drm not steady after rounds 2..3: [70000, 70001]'])

    # b16 (kit xe-d2-130) counter values after each round: (lkpi-proc-records, lkpi-thread-records, jobs-submitted,
    # lkpikmalloc, uma); the window opened at lkpikmalloc 5727055, uma 5456
    B16_WINDOW = (1, 25, 26, 5727055, 5456)
    B16 = {
        'store-ccs0-wc': [(1, 25, 26, 5727055, 5456), (2, 26, 29, 5727183, 6472), (3, 27, 32, 5727311, 7488),
                          (4, 28, 35, 5727439, 8504)],
        # a second thread_t reuse: the thread counter stays or drops while the task_struct is allocated
        'store-bcs0-wb': [(12, 35, 62, 5728591, 17648), (13, 36, 65, 5728719, 18664), (14, 36, 68, 5728847, 19680),
                          (15, 35, 71, 5728975, 20696)],
        'store-all': [(18, 38, 80, 5729359, 23744), (19, 39, 110, 5730639, 31672), (20, 40, 140, 5731919, 39600),
                      (21, 40, 170, 5733199, 47528)],
        'vk-coh-big': [(29, 47, 188, 5733967, 54120), (30, 59, 212, 5735247, 63896), (31, 65, 236, 5736527, 72664),
                       (32, 65, 260, 5737807, 80592)],
        # the suballocation ring wrapped in round 1 (161 entries freed at once), round 2 releases 2 held fences
        'sb-vk-coh-big': [(33, 65, 260, 5737807, 80592), (34, 66, 284, 5727503, 19016), (35, 67, 310, 5729039, 27712),
                          (36, 68, 334, 5730319, 35640)],
        'refusals': [(36, 68, 334, 5730319, 35640), (37, 69, 335, 5730383, 36272), (38, 70, 336, 5730447, 36904),
                     (39, 71, 337, 5730511, 37536)],
    }

    def b16(self, values, sa=None):
        proc, thread, jobs, kmalloc, uma = values
        counters = {} if sa is None else {'suballocs': sa[0], 'suballoc-fences': sa[1]}
        return self.stats(**{'lkpi-proc-records': proc, 'lkpi-thread-records': thread, 'jobs-submitted': jobs,
                             'jobs-done': jobs, 'malloc': {'lkpikmalloc': kmalloc, 'uma': uma}}, **counters)

    def b16_rounds(self, name, edit=None):
        points = [self.b16(v) for v in self.B16[name]]
        if edit:
            points = edit(points)
        return [{'before': b, 'after': a} for b, a in zip(points, points[1:])]

    def malloc(self, stats, **changes):
        return dict(stats, **{'malloc-inuse': dict(stats['malloc-inuse'], **changes)})

    def test_malloc_rule_b16_runs_pass(self):
        # one store: 2 suballocations (one CCS clear per BO) + one mm and one task_struct; store-all and bsxe-vk:
        # 20 suballocations, vk adds ANV's thread task_structs; refusals: one BO
        window = self.b16(self.B16_WINDOW)
        for name in self.B16:
            with self.subTest(name=name):
                out = xe.leak_rule(window, self.b16_rounds(name), 3)
                self.assertEqual(out['status'], 'pass', out)
        notes = xe.leak_rule(window, self.b16_rounds('sb-vk-coh-big'), 3)['notes']
        self.assertIn('round 2: +24 suballocation(s) waiting for the ring wrap, fence slack -2', notes)

    # b17 sandboxed bsxe-vk render (kit 130, evidence 20261105T045222): counters before round 1 and after each round;
    # rounds 1 and 2 kept 14 suballocations for 16 jobs, round 3 kept 20 for 19
    B17 = [(10, 34, 134, 5731663, 35504), (11, 42, 150, 5732559, 42304), (12, 50, 166, 5733455, 49104),
           (13, 53, 185, 5734735, 56216)]

    def b17_points(self, edit=None):
        points = [self.b16(v) for v in self.B17]
        return edit(points) if edit else points

    def test_malloc_rule_b17_round3_carry(self):
        window = self.b16(self.B16_WINDOW)
        pts = self.b17_points()
        rounds = [{'before': b, 'after': a} for b, a in zip(pts, pts[1:])]
        out = xe.leak_rule(window, rounds, 3)
        self.assertEqual(out['status'], 'pass', out)
        # without the carry round 3 alone is 20 entries for 19 jobs
        self.assertEqual(xe.sa_model(*[rounds[2]['before'], rounds[2]['after']])[2],
                         'lkpikmalloc +1280 = 20 suballocations for 19 job(s)')
        self.assertIsNone(xe.sa_model(rounds[2]['before'], rounds[2]['after'], carry=2)[2])
        # a leak still fails: one more suballocation than the carry covers, and growth every round
        extra = [dict(r) for r in rounds]
        extra[2]['after'] = self.malloc(rounds[2]['after'], lkpikmalloc=rounds[2]['after']['malloc-inuse']['lkpikmalloc']
                                        + 64 * (xe.UAPI_SA_JOB_CARRY + 1))
        self.assertEqual(xe.leak_rule(window, extra, 3)['status'], 'fail')

    def test_sa_model_b16_numbers(self):
        rounds = self.b16_rounds('vk-coh-big')
        self.assertEqual([xe.sa_model(r['before'], r['after']) for r in rounds], [(20, 0, None)] * 3)
        wrap = self.b16_rounds('sb-vk-coh-big')[0]
        self.assertEqual(xe.sa_model(wrap['before'], wrap['after']), (-161, 0, None))
        query = (self.b16((22, 41, 170, 5733199, 47776)), self.b16((23, 42, 170, 5733199, 48024)))
        self.assertEqual(xe.sa_model(*query), (0, 0, None))
        self.assertEqual(xe.UAPI_SA_RING_ENTRIES, 500)

    def test_malloc_rule_still_finds_leaks(self):
        window = self.b16(self.B16_WINDOW)

        def bump(**per_round):
            def edit(points):
                return [self.malloc(p, **{k: p['malloc-inuse'][k] + v * i for k, v in per_round.items()})
                        for i, p in enumerate(points)]
            return edit
        cases = {
            'one byte of uma per round': (bump(uma=1), 'round 2: malloc-inuse uma +1017 is not 1 mm'),
            'a fence per round': (bump(uma=384), 'round 2: malloc-inuse uma keeps 1 fence(s) of 384 B'),
            'a 64-byte kmalloc per round': (bump(lkpikmalloc=64), 'fence slack -2 in 2 of rounds 2..3'),
            'a 32-byte kmalloc per round': (bump(lkpikmalloc=32), 'is not whole 64-byte suballocations'),
            'more suballocations than jobs': (bump(lkpikmalloc=128, uma=768), '4 suballocations for 3 job(s)'),
        }
        for name, (edit, problem) in cases.items():
            with self.subTest(name=name):
                out = xe.leak_rule(window, self.b16_rounds('store-ccs0-wc', edit), 3)
                self.assertEqual(out['status'], 'fail', out)
                self.assertTrue(any(problem in p for p in out['problems']), out['problems'])
        # a type outside the model is judged steady as before
        out = xe.leak_rule(window, self.b16_rounds('store-ccs0-wc', lambda pts: pts[:3] + [self.malloc(pts[3], drm=1)]),
                           3)
        self.assertIn('malloc-inuse drm not steady', out['problems'][0])

    def test_malloc_rule_bounds_the_window_by_one_ring(self):
        # a suballocation kept per round within the job count looks like one more BO clear in each round; it can only
        # be caught once the residue grows past what the ring can hold
        window = self.b16(self.B16_WINDOW)
        extra = xe.leak_rule(window, self.b16_rounds('store-ccs0-wc', lambda pts: [
            self.malloc(p, lkpikmalloc=p['malloc-inuse']['lkpikmalloc'] + 64 * i,
                        uma=p['malloc-inuse']['uma'] + 384 * i) for i, p in enumerate(pts)]), 3)
        self.assertEqual(extra['status'], 'pass', extra)
        full = 500 * 64

        def edit(points):
            return [self.malloc(p, lkpikmalloc=p['malloc-inuse']['lkpikmalloc'] + full) for p in points]
        out = xe.leak_rule(window, self.b16_rounds('store-ccs0-wc', edit), 3)
        self.assertEqual(out['status'], 'fail')
        self.assertIn('more than a full suballocation ring', out['problems'][-1])

    # Stats v2 (E-D2-CNT-SA) values synthesized for the recorded runs from HW-MALLOC-DEFERRED: suballocs moves with
    # lkpikmalloc / 64 (40 entries at the window, 38 of them holding a fence); suballoc-fences moves with the entries
    # except where the analysis found fences held elsewhere: b16 sb-vk round 2 (24 entries, 22 fences: the
    # single-slot holders gave back two fences they kept through the wrap) and b17 round 3 (20 entries, 17 fences).
    # Contiguous runs continue each other's values (sb-vk-coh-big -> refusals).
    SA_WINDOW = (40, 38)
    B16_SA = {
        'store-ccs0-wc': [(40, 38), (42, 40), (44, 42), (46, 44)],
        'store-bcs0-wb': [(64, 62), (66, 64), (68, 66), (70, 68)],
        'store-all': [(76, 74), (96, 94), (116, 114), (136, 134)],
        'vk-coh-big': [(148, 146), (168, 166), (188, 186), (208, 206)],
        'sb-vk-coh-big': [(208, 206), (47, 45), (71, 67), (91, 87)],
        'refusals': [(91, 87), (92, 88), (93, 89), (94, 90)],
    }
    B17_SA = [(112, 110), (126, 124), (140, 138), (160, 155)]
    # b22 (kit 134) bsxe-vk big killed after 0.10 s, --rounds 3 (evidence 20261105T072453): 17 suballocations in
    # rounds 1 and 2, the ring wrapped in round 3 (-53 entries and fences, one unlinked thread record's task_struct)
    B22 = [(9, 49, 1407, 5729231, 23352), (10, 50, 1426, 5730319, 30128), (11, 51, 1445, 5731407, 36904),
           (12, 51, 1464, 5728015, 16800)]
    B22_SA = [(74, 72), (91, 89), (108, 106), (55, 53)]

    def counted_runs(self):
        runs = {name: (self.B16[name], self.B16_SA[name]) for name in self.B16}
        runs.update({'b17-sb-vk-render': (self.B17, self.B17_SA), 'b22-kill-big': (self.B22, self.B22_SA)})
        return runs

    def counted_rounds(self, name, edit=None):
        values, sa = self.counted_runs()[name]
        points = [self.b16(v, c) for v, c in zip(values, sa)]
        if edit:
            points = edit(points)
        return [{'before': b, 'after': a} for b, a in zip(points, points[1:])]

    def test_counted_malloc_rule_recorded_runs_pass(self):
        window = self.b16(self.B16_WINDOW, self.SA_WINDOW)
        for name in self.counted_runs():
            with self.subTest(name=name):
                out = xe.leak_rule(window, self.counted_rounds(name), 3)
                self.assertEqual(out['status'], 'pass', out)
                self.assertFalse(any('suballoc counters absent' in n for n in out['notes']), out['notes'])
        notes = xe.leak_rule(window, self.counted_rounds('sb-vk-coh-big'), 3)['notes']
        self.assertIn('round 2: +24 suballocation(s), +22 fence(s) held (suballoc counters)', notes)
        notes = xe.leak_rule(window, self.counted_rounds('b17-sb-vk-render'), 3)['notes']
        self.assertIn('round 3: +20 suballocation(s), +17 fence(s) held (suballoc counters)', notes)
        # the same b17 rounds without counters need the carry tolerance, and say so
        legacy = xe.leak_rule(window, [{'before': r['before'], 'after': r['after']} for r in self.b16_rounds('store-all')], 3)
        self.assertTrue(any('suballoc counters absent' in n for n in legacy['notes']), legacy['notes'])
        wrap = self.counted_rounds('b22-kill-big')[2]
        self.assertEqual(xe.sa_counted(wrap['before'], wrap['after']), (-53, -53, None))

    def test_counted_malloc_rule_finds_leaks(self):
        window = self.b16(self.B16_WINDOW, self.SA_WINDOW)

        def bump(counters=(0, 0), **per_round):
            def edit(points):
                out = []
                for i, p in enumerate(points):
                    q = self.malloc(p, **{k: p['malloc-inuse'][k] + v * i for k, v in per_round.items()})
                    q['suballocs'] += counters[0] * i
                    q['suballoc-fences'] += counters[1] * i
                    out.append(q)
                return out
            return edit
        cases = {
            'one byte of uma per round': (bump(uma=1), 'uma +1017 is not 1 mm'),
            'a fence per round outside the counter': (bump(uma=384), 'uma +1400 is not 1 mm'),
            'a 64-byte kmalloc per round': (bump(lkpikmalloc=64), 'lkpikmalloc +192 is not +2 suballocation(s)'),
            'a 32-byte kmalloc per round': (bump(lkpikmalloc=32), 'lkpikmalloc +160 is not +2 suballocation(s)'),
            'a suballocation freed without its kmalloc': (bump((-1, -1), uma=-384), 'is not +1 suballocation(s)'),
            'a counted fence whose bytes stay': (bump((0, -1)), 'uma +1016 is not 1 mm + >= 1 task record(s) + +1'),
            'a fence the counter misses': (bump((0, 1)), 'residue -384'),
        }
        for name, (edit, problem) in cases.items():
            with self.subTest(name=name):
                out = xe.leak_rule(window, self.counted_rounds('store-ccs0-wc', edit), 3)
                self.assertEqual(out['status'], 'fail', out)
                self.assertTrue(any(problem in p for p in out['problems']), out['problems'])
        # an entry kept with its fence every round is a counted suballocation, caught only by the one-ring bound
        kept = xe.leak_rule(window, self.counted_rounds('store-ccs0-wc', bump((1, 1), lkpikmalloc=64, uma=384)), 3)
        self.assertEqual(kept['status'], 'pass', kept)
        full = xe.leak_rule(window, self.counted_rounds('store-ccs0-wc', lambda pts: [
            dict(self.malloc(p, lkpikmalloc=p['malloc-inuse']['lkpikmalloc'] + 500 * 64), suballocs=p['suballocs'] + 500)
            for p in pts]), 3)
        self.assertIn('more than a full suballocation ring', full['problems'][-1])
        # a v1 record anywhere in the run (a kit before E-D2-CNT-SA) falls back to the inference, with a note
        rounds = self.counted_rounds('store-ccs0-wc')
        rounds[1]['after'] = {k: v for k, v in rounds[1]['after'].items() if k not in xe.UAPI_SA_COUNTERS}
        mixed = xe.leak_rule(window, rounds, 3)
        self.assertEqual(mixed['status'], 'pass', mixed)
        self.assertTrue(any('suballoc counters absent' in n for n in mixed['notes']), mixed['notes'])

    def test_malloc_settle_poll(self):
        a = self.b16(self.B16_WINDOW)
        self.assertFalse(xe.uapi_malloc_settled(None, a))
        self.assertTrue(xe.uapi_malloc_settled(a, dict(a)))
        self.assertFalse(xe.uapi_malloc_settled(a, self.malloc(a, uma=5072)))

    def test_record_growth_is_judged_per_run_not_per_window(self):
        # b16 HW2: the second run in a window starts with the records the first run's 3 processes kept; its own 3
        # processes add 3 more, which is within its budget although the window delta is +6
        # (each process keeps its mm and task_struct, 248 B uma)
        window = self.stats(**{'lkpi-proc-records': 1, 'lkpi-thread-records': 25, 'malloc': {'uma': 5456}})
        start = self.stats(**{'lkpi-proc-records': 4, 'lkpi-thread-records': 28, 'malloc': {'uma': 5456 + 3 * 248}})
        after = [self.stats(**{'lkpi-proc-records': 4 + i, 'lkpi-thread-records': 28 + i,
                               'malloc': {'uma': 5456 + (3 + i) * 248}}) for i in (1, 2, 3)]
        rounds = [{'before': b, 'after': a} for b, a in zip([start] + after[:2], after)]
        self.assertEqual(xe.leak_rule(window, rounds, 3)['status'], 'pass', xe.leak_rule(window, rounds, 3))
        # one record more than this run's processes still fails
        rounds[2]['after'] = dict(after[2], **{'lkpi-proc-records': 8})
        self.assertIn('lkpi-proc-records +4 for 3 process(es)', xe.leak_rule(window, rounds, 3)['problems'])

    def test_crit_window(self):
        before, after = self.stats(**{'crit-max-us': 7}), self.stats(**{'crit-max-us': 900, 'crit-over-1ms': 0})
        self.assertEqual(xe.window_crit(before, after)[0], 'pass')
        self.assertEqual(xe.window_crit(before, after)[2]['crit-max-us-window'], 900)
        self.assertIsNone(xe.window_crit(after, before)[2]['crit-max-us-window'])
        self.assertEqual(xe.window_crit(before, self.stats(**{'crit-over-1ms': 1}))[0], 'fail')
        self.assertEqual(xe.window_crit(None, after)[0], 'missing')


class UapiStatsResetCounters(unittest.TestCase):
    def record(self, version, counters):
        layout = xe.UAPI_STATS_LAYOUTS[version]
        size = xe.UAPI_STATS_SIZES[version]
        values = list(range(len(counters)))
        return layout.pack(version, size, *values, 0, 0) + bytes(xe.UAPI_MALLOC_MAX * xe.UAPI_MALLOC.size)

    def test_v3_appends_reset_outcomes_without_moving_v2(self):
        parsed = xe.parse_uapi_stats(self.record(3, xe.UAPI_COUNTERS_V3))
        self.assertEqual(parsed['engine-resets'], 33)
        self.assertEqual(parsed['engine-reset-failures'], 34)
        self.assertEqual(parsed['gt-reset-failures'], 35)
        self.assertEqual(parsed['gt-resets'], 23)
        old = xe.parse_uapi_stats(self.record(2, xe.UAPI_COUNTERS_V2))
        self.assertEqual(old['gt-resets'], 23)
        self.assertNotIn('engine-resets', old)


if __name__ == '__main__':
    unittest.main()
