#!/usr/bin/env python3
"""workload-run.py (#757): the run's up times, the params file protocol.sh sources, and the split of a fetched
Surface tree into R11's run-dir files (R11/b1/s4a's raw inputs against the files R11's fetch.sh and xe.sh made)."""
import argparse
import importlib.util
import io
import os
from pathlib import Path
import shutil
import subprocess
import tarfile
import tempfile
import unittest
from unittest.mock import patch

ROOT = Path(__file__).resolve().parents[2]
spec = importlib.util.spec_from_file_location('workload_run', ROOT / 'tools' / 'workload-run.py')
wr = importlib.util.module_from_spec(spec)
spec.loader.exec_module(wr)
R11 = ROOT / 'private/lane-c/run-20261116/R11/b1/s4a'


class ParkedScene(unittest.TestCase):
    def test_scene_setup_uses_current_uptime_and_always_restores(self):
        for cleanup_rc, up, run_rc, want in ((0, 215, 0, 0), (0, 215, 6, 6), (0, 371, 0, 5), (2, 215, 0, 5)):
            with self.subTest(cleanup=cleanup_rc, up=up, run=run_rc), tempfile.TemporaryDirectory() as directory:
                args = argparse.Namespace(park_textedit=True, n=420, latest_start=50, out=directory)
                calls = []

                def gui(command, **kwargs):
                    if command[-1] == '--park-relaunched':
                        self.assertEqual(kwargs['timeout'], 190)
                        self.assertEqual(command[-2:], ['quit-user-apps', '--park-relaunched'])
                        calls.append('park')
                        return subprocess.CompletedProcess(command, cleanup_rc)
                    self.assertEqual(command[-1], 'restore-windows')
                    calls.append('restore')
                    return subprocess.CompletedProcess(command, 0)

                def workload(a, start_up):
                    self.assertEqual(start_up, up)
                    calls.append('run')
                    return run_rc

                with (patch.dict(os.environ, MEASURED_UP_START='180'), patch.object(wr, 'load_surface') as surface,
                      patch.object(wr.subprocess, 'run', side_effect=gui), patch.object(wr, 'run_workload', side_effect=workload)):
                    surface.return_value.console_reading.return_value = (up, 'unlocked')
                    self.assertEqual(wr.cmd_run(args), want)
                self.assertEqual(calls, ['park', 'restore'] if want == 5 else ['park', 'run', 'restore'])


class OutputDirectory(unittest.TestCase):
    def test_run_creates_fresh_nested_output_before_opening_fetch_log(self):
        with tempfile.TemporaryDirectory() as d:
            out = Path(d) / 'new' / 'boot2' / 'everyday'
            args = argparse.Namespace(out=str(out), label='w1', status_file=str(Path(d) / 'status'))
            self.assertFalse(out.exists())
            run = wr.Run(args)  # real constructor and real file open; no process or remote operation
            try:
                self.assertTrue(out.is_dir())
                self.assertTrue((out / 'w1.fetch.log').is_file())
                run.note('fresh nested output')
            finally:
                run.log.close()
            # Existing output directories remain supported; the log is append-only.
            again = wr.Run(args)
            again.log.close()


class CurrentRunPoll(unittest.TestCase):
    def test_previous_run_done_cannot_finish_the_current_run(self):
        run = unittest.mock.Mock()
        run.a = argparse.Namespace(n=360, trace_for=180, label='current')
        run.run = Path('/not-accessed')
        responses = [
            b'old\n---\ndone rc=0\n---\nold status\n',
            b'current\n---\npre-reads\n---\nlive status\n',
            b'current\n---\ndone rc=2\n---\nlive status\n',
        ]
        with (patch.object(wr, 'ssh', side_effect=[subprocess.CompletedProcess([], 0, v) for v in responses]) as ssh,
              patch.object(wr.time, 'sleep'), patch.object(wr, 'stage_status')):
            self.assertEqual(wr.poll(run, None, 'host', 180, 'current'), (2, True))
        self.assertEqual(ssh.call_count, 3)
        run.st.assert_called_once_with('live status')

    def test_later_snapshot_is_not_split_into_current_evidence(self):
        data = io.BytesIO()
        with tarfile.open(fileobj=data, mode='w') as archive:
            tag = b'newer\n'
            item = tarfile.TarInfo('workload-run/run-id')
            item.size = len(tag)
            archive.addfile(item, io.BytesIO(tag))
        with tempfile.TemporaryDirectory() as directory:
            run = unittest.mock.Mock()
            run.out = Path(directory)
            run.a = argparse.Namespace(label='current', keep_raw=False)
            reply = subprocess.CompletedProcess([], 0, data.getvalue())
            with patch.object(wr, 'ssh', return_value=reply), patch.object(wr, 'split') as split:
                self.assertFalse(wr.fetch(run, 'host', 'current'))
            split.assert_not_called()


class Schedule(unittest.TestCase):
    def test_defaults_are_r11_times(self):
        # mbootc11.sh/run007m.sh/mid-clock11.sh/cpuclk11.sh with N=480 (R11/ba-b1.txt).
        t = wr.schedule(480)
        want = {'T_LATEST_START': 335, 'T_LATEST_RUN': 430, 'T_CAFF_END': 620, 'T_TEXTEDIT': 435, 'T_SPACE': 440,
                'T_WINDOWS': 460, 'T_WSCPU': 479, 'WSCPU_COUNT': 92, 'T_SAMPLES': 479, 'T_ICPU': 479.5,
                'T_ICONS_SAMPLE': 480.4, 'T_SETTINGS': 480.5, 'T_THEME': 487, 'T_RINGS': 490, 'RINGS_FOR': 90,
                'T_POLL_START': 492, 'T_KTRACE': 495, 'KTRACE_FOR': 60, 'T_WORKLOAD': 498, 'T_READ_FIRST': 498,
                'T_READ_END': 550, 'T_VBLANK': 556, 'T_POLL_END': 565, 'T_STOP': 585}
        for k, v in want.items():
            self.assertEqual(wr.fmt(t[k]), wr.fmt(v), k)

    def test_offsets_move_their_dependants(self):
        t = wr.schedule(360, trace_for=120, workload=25, settings=2)
        self.assertEqual((t['T_WORKLOAD'], t['T_KTRACE'], t['T_READ_END'], t['T_POLL_START'], t['T_POLL_END']),
                         (385, 382, 437, 379, 452))
        self.assertEqual((t['T_SAMPLES'], t['T_THEME']), (360.5, 368.5))
        self.assertEqual((t['T_STOP'], t['RINGS_FOR'], t['WSCPU_COUNT'], t['T_CAFF_END']), (495, 120, 122, 530))

    def test_overlapping_steps_are_refused(self):
        for kw in ({'textedit': -10}, {'textedit': -24}, {'workload': 15}, {'latest_run': 40},
                   {'workload': 80}):
            with self.assertRaises(wr.ScheduleError, msg=str(kw)):
                wr.schedule(480, **kw)


class BootProfiles(unittest.TestCase):
    def test_return_to_everyday_preserves_live_stack_and_removes_only_diagnostics(self):
        everyday = (ROOT / 'config/everyday-args.txt').read_text().strip()
        live = 'bigsurf-audio=1 s0ix=1 bigsurf-metal-opt=0xffff unrelated=tracephyreadus'
        self.assertEqual(wr.profile_boot_args(everyday, 'everyday'), everyday)
        old = live + ' bigsurf-present-trace=0 phyreadmaxus=1 tracephyreadus=1000 bigsurf-drm-diag=1'
        fixed = wr.profile_boot_args('boot-args\t' + old, 'fixed')
        self.assertNotIn('bigsurf-present-trace=0', fixed.split())
        self.assertEqual(wr.profile_boot_args(fixed, 'everyday'), live)
        self.assertEqual(wr.profile_boot_args(live, 'stats'), live + ' bigsurf-gpu-stats=1')
        args = ['run', '--n', '360', '--out', '/tmp/workload-profile']
        self.assertFalse(wr.preflight(args, fixed, 180))
        for token in wr.fixed_tokens(360, 90):
            self.assertTrue(wr.preflight(args, fixed.replace(token, ''), 180), token)
        self.assertTrue(wr.preflight(args, fixed + ' bigsurf-present-trace=0', 180))


class Params(unittest.TestCase):
    def test_bash_reads_the_values(self):
        a = argparse.Namespace(n=360, trace_for=90, textedit=-45, settings=0.5, workload=18, latest_start=145,
                               latest_run=50, label='w1', user='owner', sched=False, pass_away=wr.pass_away('4,1'),
                               top=True, token=['bsp-policy=turbo=1,pepp=0,eepp=0,sample=100'], route='nir',
                               settle=90)
        with tempfile.TemporaryDirectory() as d:
            p = Path(d) / 'params.sh'
            p.write_text(wr.params_text(a, 205))
            out = subprocess.run(['bash', '-c', '. "$1"; echo "$WR_MB|$WR_PASS_AWAY|$WR_TOKENS|$T_SETTINGS|$WR_SCHED"',
                                  'x', str(p)], capture_output=True, text=True).stdout.strip()
        self.assertEqual(out, ('205|1 4|bigsurf-present-trace=1 bigsurf-gpu-stats=1 -bsp-telemetry '
                               'bigsurf-present-trace-after=360 bigsurf-present-trace-for=90 '
                               'bsp-policy=turbo=1,pepp=0,eepp=0,sample=100|360.5|0'))

    def test_pass_away_range(self):
        self.assertEqual(wr.pass_away('none'), [])
        with self.assertRaises(argparse.ArgumentTypeError):
            wr.pass_away('0,6')


# Every file SplitR11 copies in or compares with; the nvmtl logs are globbed.
R11_FILES = ('workload-reply.json', 'rings-s4a.csv', 'xe-before.bin', 'xe-end.bin', 'workload.jsonl', 'plugin-icons.log',
             'xe-before.txt', 'xe-end.txt', 'agent-logs/nvmtl-1.log')


@unittest.skipUnless(all((R11 / name).is_file() for name in R11_FILES), 'R11 run files not present')
class SplitR11(unittest.TestCase):
    def test_r11_inputs_give_r11_files(self):
        with tempfile.TemporaryDirectory() as d:
            raw, run = Path(d) / 'raw', Path(d) / 's4a'
            (raw / 'pre').mkdir(parents=True)
            (raw / 'cap' / 'agent-logs').mkdir(parents=True)
            shutil.copy2(R11 / 'workload-reply.json', raw / 'cap')
            shutil.copy2(R11 / 'rings-s4a.csv', raw / 'cap' / 'rings.csv')
            for p in (R11 / 'agent-logs').glob('nvmtl-*.log'):
                shutil.copy2(p, raw / 'cap' / 'agent-logs')
            for tag in ('before', 'end'):
                shutil.copy2(R11 / ('xe-%s.bin' % tag), raw / 'pre')
            wr.split(raw, run, 's4a')
            for name in ('workload.jsonl', 'rings-s4a.csv', 'plugin-icons.log', 'xe-before.txt', 'xe-end.txt'):
                self.assertEqual((run / name).read_bytes(), (R11 / name).read_bytes(), name)
            self.assertFalse((run / 'rings.csv').exists())


class CliAndScheduleValidation(unittest.TestCase):
    def test_trace_after_aliases_n_and_no_sched_toggles_flag(self):
        ap = wr.parser()
        a = ap.parse_args(['run', '--trace-after', '480', '--out', '/tmp/o', '--no-sched', '--no-ktrace', '--no-cpuclk'])
        self.assertEqual(a.n, 480)
        self.assertFalse(a.sched)
        self.assertTrue(a.no_ktrace)
        self.assertFalse(a.cpuclk)
        text = wr.params_text(a, mb=100, run_id='rid-1')
        self.assertIn('WR_N=480\n', text)
        self.assertIn('WR_SCHED=0\n', text)
        self.assertIn('WR_KTRACE=0\n', text)
        self.assertIn('WR_CPUCLK=0\n', text)
        self.assertTrue(text.startswith('# ktrace: off\n'))

        b = ap.parse_args(['boot-args', 'fixed', '--from', '/dev/null', '--trace-after', '480', '--trace-for', '120'])
        self.assertEqual((b.n, b.trace_for), (480, 120))

        import contextlib
        import io
        with contextlib.redirect_stderr(io.StringIO()):
            with self.assertRaises(SystemExit):
                ap.parse_args(['run', '--n', '480', '--out', '/tmp/o', '--sched', '--no-sched'])
            with self.assertRaises(SystemExit):
                ap.parse_args(['run', '--n', '480', '--out', '/tmp/o', '--ktrace', '--no-ktrace'])

    def test_ktrace_and_cpuclk_window_alignment_checks(self):
        # ktrace window extending past T_STOP (N+trace_for+15 = 585) is refused unless --trace-for expands it.
        with self.assertRaises(wr.ScheduleError):
            wr.schedule(480, ktrace_for=120)
        t = wr.schedule(480, trace_for=120, ktrace_for=90, poll_start=-10, poll_end=90, poll_interval=0.5)
        self.assertEqual((t['KTRACE_FOR'], t['T_POLL_START'], t['T_POLL_END']), (90, 488, 588))

        with self.assertRaises(wr.ScheduleError):
            wr.schedule(480, ktrace_offset=0, no_ktrace=True)
        for bad in (
            {'trace_for': 0},
            {'ktrace_for': 0},
            {'poll_interval': 0},
            {'poll_start': -80},   # before T_LATEST_RUN (430 vs W=498 -> W-80=418)
            {'poll_end': -10},     # before poll_start=-6
            {'poll_end': 100},     # past T_STOP=585
        ):
            with self.assertRaises(wr.ScheduleError, msg=str(bad)):
                wr.schedule(480, **bad)
        # Disabling CPU-clock sampling skips poll-window alignment checks.
        t_nocpu = wr.schedule(480, cpuclk=False, poll_start=-80, poll_end=100)
        self.assertEqual(t_nocpu['T_WORKLOAD'], 498)

    def test_preflight_accepts_trace_after_and_rejects_mismatches(self):
        good = 'keepsyms=1 bigsurf-present-trace=1 bigsurf-gpu-stats=1 -bsp-telemetry bigsurf-present-trace-after=480 bigsurf-present-trace-for=90'
        self.assertEqual(
            wr.preflight(['run', '--trace-after', '480', '--out', '/tmp/o', '--no-sched'], good, at_uptime=200),
            [],
        )
        reasons = wr.preflight(
            ['run', '--trace-after', '480', '--trace-for', '120', '--token', 'extra=1', '--out', '/tmp/o'],
            good,
            at_uptime=340,
        )
        self.assertTrue(any('extra=1' in r for r in reasons), reasons)
        self.assertTrue(any('latest start' in r for r in reasons), reasons)

    def test_profile_boot_args_rejects_invalid_and_updates_fixed_tokens(self):
        with self.assertRaises(ValueError):
            wr.profile_boot_args('', 'fixed')
        with self.assertRaises(ValueError):
            wr.profile_boot_args('kern.bootargs: x', 'fixed')
        out = wr.profile_boot_args('boot-args\tkeepsysms=1 -bsp-c1 bigsurf-present-trace-after=360', 'fixed', n=480, seconds=120)
        self.assertEqual(out.count('bigsurf-present-trace-after='), 1)
        self.assertIn('bigsurf-present-trace-after=480', out)
        self.assertIn('bigsurf-present-trace-for=120', out)
        self.assertIn('-bsp-c1', out)


class TransportAndBundle(unittest.TestCase):
    def test_upload_bundle_contains_scripts_awk_and_params(self):
        import io
        import tarfile
        import tempfile
        with tempfile.TemporaryDirectory() as td:
            p = Path(td) / 'params.sh'
            p.write_text('WR_N=480\n')
            data = wr._upload_bundle(wr.upload_files(), p)
        with tarfile.open(fileobj=io.BytesIO(data), mode='r:') as tf:
            names = set(tf.getnames())
            self.assertIn('params.sh', names)
            self.assertTrue({'protocol.sh', 'run007.sh', 'mid-clock.sh', 'cpuclk.sh', 'gtfreq.py', 'settings.sh', 'launch.sh', 'win.awk'} <= names)
            self.assertEqual(tf.extractfile('params.sh').read(), b'WR_N=480\n')

    def test_pick_host_respects_on_device_local_transport(self):
        import types
        from unittest import mock
        called = []
        fake_surface = mock.Mock()
        fake_surface.target.return_value = 'localhost'
        fake_lib = {
            'read_access': lambda: {'on_device': True, 'host': 'localhost'},
            'kind_of': lambda acc: 'local',
        }
        with mock.patch.object(wr, '_transport_mod', return_value=fake_lib), \
                mock.patch.object(wr, 'ssh', side_effect=lambda h, cmd, timeout=60: (called.append(h), types.SimpleNamespace(returncode=1 if h == 'localhost' else 0))[1]):
            self.assertIsNone(wr.pick_host(fake_surface))
        self.assertEqual(called, ['localhost'])

        called.clear()
        fake_lib_ssh = {
            'read_access': lambda: {'host': 'surface-macos'},
            'kind_of': lambda acc: 'ssh',
        }
        fake_surface.target.return_value = 'surface-macos'
        with mock.patch.object(wr, '_transport_mod', return_value=fake_lib_ssh), \
                mock.patch.object(wr, 'ssh', side_effect=lambda h, cmd, timeout=60: (called.append(h), types.SimpleNamespace(returncode=0 if h == 'surface-macos-lan' else 1))[1]):
            self.assertEqual(wr.pick_host(fake_surface), 'surface-macos-lan')
        self.assertEqual(called, ['surface-macos', 'surface-macos-lan'])


class DeviceHelpersDoubles(unittest.TestCase):
    """Exercise tracked device shell helpers against Surface double fixtures and guard failures."""

    @staticmethod
    def _write_nondevice_stubs(bindir):
        bindir.mkdir(parents=True, exist_ok=True)
        stubs = {
            'sudo': '#!/bin/sh\nwhile [ "$#" -gt 0 ]; do case "$1" in -u|-p) shift 2;; -n|-S|-H) shift;; *) break;; esac; done\nexec "$@"\n',
            'pgrep': '#!/bin/sh\nif [ "$1" = "-x" ] && [ "$2" = "WindowServer" ]; then echo 101; fi\n',
            'ktrace': '#!/bin/sh\necho "ktrace $*"\n',
            'dmesg': '#!/bin/sh\necho "dmesg-ok"\n',
            'open': '#!/bin/sh\nexit 0\n',
            'killall': '#!/bin/sh\nexit 0\n',
            'osascript': '#!/bin/sh\nexit 0\n',
            'powermetrics': '#!/bin/sh\nexit 0\n',
            'sched_test': '#!/bin/sh\necho "sched $*"\n',
            'sleep': '#!/bin/sh\nexit 0\n',
            'gui_stub': '#!/bin/sh\necho \'{"ok":true,"windows":[]}\'\n',
            'system_profiler': '#!/bin/sh\necho "SPDisplaysDataType"\n',
            'sample': '#!/bin/sh\nexit 0\n',
            'top': '#!/bin/sh\necho "2026/11/28 12:00:00"\necho "101 WindowServer 0.0"\n',
            'ps': '#!/bin/sh\necho "  101 0:00.01 WindowServer"\n',
        }
        for name, body in stubs.items():
            p = bindir / name
            p.write_text(body)
            p.chmod(0o755)

    @staticmethod
    def _write_params(path, out, bindir, tmp, overrides=()):
        import getpass
        a = wr.argparse.Namespace(
            label='t1', n=480, trace_for=90, textedit=-45, settings=0.5, workload=18,
            latest_start=145, latest_run=50, ktrace_offset=None, ktrace_for=60,
            cpuclk=False, poll_start=-6, poll_end=67, poll_interval=0.01, no_ktrace=True,
            user=getpass.getuser(), sched=False, pass_away=[], top=False, token=[],
            route='nir', settle=0, power_boost=False,
        )
        base = wr.params_text(a, mb=30, run_id='run-double-1')
        (tmp / 'd4a.txt').write_text('hello\n')
        (tmp / 'nvmtl.log').write_text('')
        lines = [
            f'WR_OUT="{out}"',
            f'WR_GUI="{bindir}/gui_stub"',
            f'WR_SCHED_BIN="{bindir}/sched_test"',
            f'WR_NVMTL_LOG="{tmp}/nvmtl.log"',
            f'WR_SPOOL_GLOB="{tmp}/spool-*.log"',
            f'WR_SETMODE="{bindir}/gui_stub"',
            f'WR_DOC="{tmp}/d4a.txt"',
            f'WR_PASSTIME_REQ="{tmp}/pt-req"',
            'T_CAFF_END=0', 'T_TEXTEDIT=0', 'T_SPACE=0', 'T_WINDOWS=0', 'T_WSCPU=0', 'WSCPU_COUNT=1',
            'T_SAMPLES=0', 'T_ICPU=0', 'T_ICONS_SAMPLE=0', 'T_SETTINGS=0', 'T_THEME=0',
            'T_RINGS=0', 'RINGS_FOR=1', 'T_POLL_START=0', 'T_POLL_END=0.02',
            'T_KTRACE=0', 'KTRACE_FOR=1', 'T_TOUCHER=0', 'T_WORKLOAD=0',
            'T_READ_FIRST=0', 'T_READ_END=0', 'T_VBLANK=0', 'T_STOP=0',
        ]
        for k, v in overrides.items() if isinstance(overrides, dict) else overrides:
            lines.append(f'{k}="{v}"')
        path.write_text(base + '\n'.join(lines) + '\n')

    def test_protocol_and_midclock_and_run007_against_real_surface_doubles(self):
        import os
        import subprocess
        import sys
        import tempfile
        sys.path.insert(0, str(ROOT / 'tools'))
        import surface_doubles as sd

        with tempfile.TemporaryDirectory() as td:
            tmp = Path(td)
            bindir = tmp / 'stubs'
            self._write_nondevice_stubs(bindir)
            bundle = tmp / 'bundle'
            bundle.mkdir()
            for f in wr.SURFACE_DIR.iterdir():
                if f.suffix in ('.sh', '.awk'):
                    (bundle / f.name).write_text(f.read_text())

            # 1) mid-clock.sh serves recorded b1-v2-watchdog.txt and writes cpuclk-off marker cleanly.
            out_mid = tmp / 'out_mid'
            out_mid.mkdir()
            p_mid = bundle / 'params-mid.sh'
            self._write_params(p_mid, out_mid, bindir, tmp, {'WR_CPUCLK': '0', 'WR_KTRACE': '0'})
            log_mid = tmp / 'mid.log'
            env = dict(os.environ, PATH=f"{bindir}:{os.environ.get('PATH', '')}")
            proc = subprocess.run(
                [sys.executable, '-I', str(ROOT / 'tools/surface_doubles.py'), 'run', '--log', str(log_mid), '--',
                 str(bundle / 'mid-clock.sh'), str(p_mid)],
                cwd=ROOT, env=env, text=True, capture_output=True,
            )
            self.assertEqual(proc.returncode, 0, proc.stderr)
            ev, probs = sd.evidence(log_mid.read_text())
            self.assertEqual(probs, [])
            self.assertIn('b1-v2-watchdog.txt', [f['name'] for f in ev['fixtures']])
            wd = (ROOT / 'tools/tests/fixtures/surface/b1-v2-watchdog.txt').read_text()
            self.assertEqual((out_mid / 'a1mid/first.wd.txt').read_text(), wd)
            self.assertIn('cpuclk: off', (out_mid / 'cpuclk/t.txt').read_text())
            self.assertIn('all done', (out_mid / 'a1mid/t.txt').read_text())

            # 2) protocol.sh serves b1-v2-bootsessionuuid.txt and nvram-boot-args.txt, then stops rc=1 on unserved kern.bootargs.
            out_p = tmp / 'out_p'
            p_prot = bundle / 'params-prot.sh'
            self._write_params(p_prot, out_p, bindir, tmp)
            log_p = tmp / 'prot.log'
            proc_p = subprocess.run(
                [sys.executable, '-I', str(ROOT / 'tools/surface_doubles.py'), 'run', '--log', str(log_p),
                 '--use', 'nvram-boot-args', '--', str(bundle / 'protocol.sh'), str(p_prot)],
                cwd=ROOT, env=env, text=True, capture_output=True,
            )
            self.assertEqual(proc_p.returncode, 1)
            ev_p, _ = sd.evidence(log_p.read_text())
            names_p = [f['name'] for f in ev_p['fixtures']]
            self.assertIn('b1-v2-bootsessionuuid.txt', names_p)
            self.assertIn('nvram-boot-args.txt', names_p)
            self.assertEqual((out_p / 'state').read_text().strip(), 'done rc=1')
            self.assertIn('00000000-0000-0000-0000-000000000000', (out_p / 'pre/boot-pre.txt').read_text())

            # 3) protocol.sh T_LATEST_START guard -> rc=5.
            out_late = tmp / 'out_late'
            p_late = bundle / 'params-late.sh'
            self._write_params(p_late, out_late, bindir, tmp, {'WR_MB': '500', 'T_LATEST_START': '335'})
            proc_late = subprocess.run(
                [sys.executable, '-I', str(ROOT / 'tools/surface_doubles.py'), 'run', '--log', str(tmp / 'late.log'), '--',
                 str(bundle / 'protocol.sh'), str(p_late)],
                cwd=ROOT, env=env, text=True, capture_output=True,
            )
            self.assertEqual(proc_late.returncode, 5)
            self.assertEqual((out_late / 'state').read_text().strip(), 'done rc=5')

            # 4) run007.sh serves b1-v2-bootsessionuuid.txt and b1-v2-ioreg-root.txt cleanly.
            out_r = tmp / 'out_r'
            p_r = bundle / 'params-run007.sh'
            self._write_params(p_r, out_r, bindir, tmp)
            log_r = tmp / 'run007.log'
            proc_r = subprocess.run(
                [sys.executable, '-I', str(ROOT / 'tools/surface_doubles.py'), 'run', '--log', str(log_r), '--',
                 str(bundle / 'run007.sh'), str(p_r)],
                cwd=ROOT, env=env, text=True, capture_output=True,
            )
            self.assertEqual(proc_r.returncode, 0, proc_r.stderr)
            ev_r, _ = sd.evidence(log_r.read_text())
            self.assertEqual([f['name'] for f in ev_r['fixtures']], ['b1-v2-bootsessionuuid.txt', 'b1-v2-ioreg-root.txt'])
            self.assertIn('start boot=2 uuid=00000000-0000-0000-0000-000000000000', (out_r / 'cap/run.log').read_text())

    def test_protocol_token_duplicate_and_ws_route_and_locked_guards(self):
        import os
        import subprocess
        import sys
        import tempfile
        sys.path.insert(0, str(ROOT / 'tools'))
        import surface_doubles as sd

        base_args = (ROOT / 'tools/tests/fixtures/surface/nvram-boot-args.txt').read_text().split('\t', 1)[1].strip()
        with tempfile.TemporaryDirectory() as td:
            tmp = Path(td)
            dbl_root = sd.tree(tmp / 'dbl')
            bindir = tmp / 'stubs'
            self._write_nondevice_stubs(bindir)
            # Layer a test sysctl wrapper on top of the surface_doubles tree only for kern.boottime and kern.bootargs.
            sysctl_wrap = bindir / 'sysctl'
            sysctl_wrap.write_text(
                '#!/bin/sh\n'
                'if [ "$1" = "-n" ] && [ "$2" = "kern.boottime" ]; then echo "{ sec = 1000, usec = 0 }"; exit 0; fi\n'
                'if [ "$1" = "-n" ] && [ "$2" = "kern.bootargs" ]; then echo "$TEST_BOOTARGS"; exit 0; fi\n'
                f'exec "{dbl_root / "sysctl"}" "$@"\n'
            )
            sysctl_wrap.chmod(0o755)
            bundle = tmp / 'bundle'
            bundle.mkdir()
            for f in wr.SURFACE_DIR.iterdir():
                if f.suffix in ('.sh', '.awk'):
                    (bundle / f.name).write_text(f.read_text())

            def run_prot(bootargs, ws_route_line=None, extra_env=None, overrides=None, out_name='out_g'):
                out = tmp / out_name
                p = bundle / 'params.sh'
                ov = {'REQ': 'bigsurf-present-trace=1 bigsurf-present-trace-after=360',
                      'WR_TOKENS': 'bigsurf-present-trace=1 bigsurf-present-trace-after=360',
                      'WR_ROUTE': 'nir', 'WR_MB': '30'}
                if overrides:
                    ov.update(overrides)
                self._write_params(p, out, bindir, tmp, ov)
                (tmp / 'nvmtl.log').write_text(ws_route_line or '')
                env = dict(os.environ, PATH=f"{bindir}:{dbl_root}:/usr/bin:/bin",
                           SURFACE_DOUBLE_ROOT=str(tmp / 'dbl'), TEST_BOOTARGS=bootargs)
                if extra_env:
                    env.update(extra_env)
                proc = subprocess.run(['bash', str(bundle / 'protocol.sh'), str(p)], cwd=ROOT, env=env, text=True, capture_output=True)
                return proc.returncode, (out / 'state').read_text().strip(), (out / 'status.txt').read_text()

            # Conflicting duplicate token in running boot-args fails with rc=9 even though the right value is last.
            rc, st, msg = run_prot(base_args + ' bigsurf-present-trace-after=480', out_name='out_dup')
            self.assertEqual(rc, 9, msg)
            self.assertEqual(st, 'done rc=9')
            self.assertIn('bigsurf-present-trace-after=360', msg)

            # Valid tokens but WindowServer start line lacks route=nir -> stops rc=2.
            rc2, st2, msg2 = run_prot(base_args, 'pid 101 BigSurfMTLDevice +load route=metal\n' * 3, out_name='out_route')
            self.assertEqual(rc2, 2, msg2)
            self.assertEqual(st2, 'done rc=2')
            self.assertIn('no route=nir', msg2)

            # Locked session stops both protocol.sh (rc=4) and run007.sh (workload-reply.json) cleanly.
            import getpass
            stat_wrap = bindir / 'stat'
            stat_wrap.write_text(
                f'#!/bin/sh\nif [ "$*" = "-f %Su /dev/console" ]; then echo "{getpass.getuser()}"; exit 0; fi\nexec /usr/bin/stat "$@"\n'
            )
            stat_wrap.chmod(0o755)
            ioreg_wrap = bindir / 'ioreg'
            locked_root = (ROOT / 'tools/tests/fixtures/surface/b1-v2-ioreg-root.txt').read_text().replace(
                '<key>CGSSessionUniqueSessionUUID</key>',
                '<key>CGSSessionScreenIsLocked</key>\n\t\t\t<true/>\n\t\t\t<key>CGSSessionUniqueSessionUUID</key>',
            )
            (tmp / 'locked-root.plist').write_text(locked_root)
            ioreg_wrap.write_text(
                f'#!/bin/sh\nif [ "$1" = "-n" ] && [ "$2" = "Root" ]; then cat "{tmp / "locked-root.plist"}"; exit 0; fi\n'
                f'exec "{dbl_root / "ioreg"}" "$@"\n'
            )
            ioreg_wrap.chmod(0o755)
            rc3, st3, msg3 = run_prot(base_args, 'pid 101 BigSurfMTLDevice +load route=nir\n' * 3, out_name='out_locked')
            self.assertEqual(rc3, 4, msg3)
            self.assertEqual(st3, 'done rc=4')
            out_r_locked = tmp / 'out_r_locked'
            p_rl = bundle / 'params-r-locked.sh'
            self._write_params(p_rl, out_r_locked, bindir, tmp)
            env_l = dict(os.environ, PATH=f"{bindir}:{dbl_root}:/usr/bin:/bin", SURFACE_DOUBLE_ROOT=str(tmp / 'dbl'))
            proc_rl = subprocess.run(['bash', str(bundle / 'run007.sh'), str(p_rl)], cwd=ROOT, env=env_l, text=True, capture_output=True)
            self.assertEqual(proc_rl.returncode, 0, proc_rl.stderr)
            self.assertIn('the session is locked', (out_r_locked / 'cap/workload-reply.json').read_text())


class SplitCleanAndReportParity(unittest.TestCase):
    def test_clean_plugin_log_splices_interleaved_nvlog_and_drops_truncated(self):
        import tempfile
        with tempfile.TemporaryDirectory() as td:
            d = Path(td)
            raw = (
                'BigSurfEncode draws=3 reuse=1 pid 55 NVMTL: interleaved log line\n'
                'park_inel_bytes=0 pid=10\n'
                'BigSurfCompile layer=rps hit=1 ns=1200 tick=50\n'
                'BigSurfPso vs=1 fs=2 fname=abc fbytes=64 pid=10\n'
            )
            (d / 'plugin.log').write_text(raw)
            summary = wr.clean_plugin_log(d)
            self.assertEqual(summary, [
                'spliced nvlog insertions 1 dropped malformed records 1',
                '   BigSurfCompile layer=rps hit=1 ns=1200 tick=50',
            ])
            self.assertTrue((d / 'plugin-raw.log').is_file())
            self.assertEqual((d / 'plugin.log').read_text().splitlines(), [
                'BigSurfEncode draws=3 reuse=1 park_inel_bytes=0 pid=10',
                'BigSurfPso vs=1 fs=2 fname=abc fbytes=64 pid=10',
            ])

    def test_f3_watts_uses_state_brackets_and_handles_rapl_wrap(self):
        import tempfile
        with tempfile.TemporaryDirectory() as td:
            d = Path(td)
            (d / 'cpuclk').mkdir()
            # energy_raw wraps 32-bit unsigned (delta=200 ticks); unit shift 0 -> 1 J/tick; state bracket is 10 s vs poll bracket 5 s.
            (d / 'cpuclk/power.txt').write_text(
                '== state before up 100.0\n'
                '"BigSurfPowerPackage" = "rapl_unit_raw=000000 energy_raw=4294967200"\n'
                '== poll 0 up 102.0\n'
                '== poll 1 up 107.0\n'
                '== state after up 110.0\n'
                '"BigSurfPowerPackage" = "rapl_unit_raw=000000 energy_raw=104"\n'
            )
            w = wr._f3_watts(d)
            self.assertIsNotNone(w)
            watts, dt, joules = w
            self.assertAlmostEqual(dt, 10.0)
            self.assertAlmostEqual(joules, 200.0)
            self.assertAlmostEqual(watts, 20.0)

    def test_split_report_flag_runs_offline_from_recorded_raw_tree(self):
        import subprocess
        import sys
        import tempfile
        with tempfile.TemporaryDirectory() as td:
            tmp = Path(td)
            raw = tmp / 'raw'
            (raw / 'pre').mkdir(parents=True)
            (raw / 'cap').mkdir(parents=True)
            (raw / 'pre/windows-at-unlock.json').write_text('{"windows":[{"owner":"Finder","name":"Desktop","layer":0,"frame":[0,0,100,100]},{"owner":"Dock","name":"D","layer":20,"frame":[]}]}')
            (raw / 'pre/boot-pre.txt').write_text('up=10\nwindows-at-unlock @windows-at-unlock.json\n')
            (raw / 'cap/workload-reply.json').write_text('{"ok":false,"error":"locked"}')
            (raw / 'cap/plugin.log').write_text('BigSurfPso vs=1 fs=2 fname=f fbytes=4 pid=9\n')
            run_dir = tmp / 'out/r1'
            p = subprocess.run(
                [sys.executable, '-I', str(ROOT / 'tools/workload-run.py'), 'split', str(raw), str(run_dir),
                 '--label', 'r1', '--report', '--no-ktrace'],
                cwd=ROOT, capture_output=True, text=True,
            )
            self.assertEqual(p.returncode, 0, p.stderr)
            self.assertIn("('Finder', 'Desktop', 0, [0, 0, 100, 100])", (run_dir / 'boot-pre.txt').read_text())
            self.assertNotIn('Dock', (run_dir / 'boot-pre.txt').read_text())
            self.assertIn('workload did not start', (tmp / 'out/r1.f3read.txt').read_text())
            self.assertIn('r1 ktrace: off', (tmp / 'out/r1.f3read.txt').read_text())

    @unittest.skipUnless(
        (ROOT / 'private/nov24-fixed-880-run/fixed/plugin-raw.log').is_file()
        and (ROOT / 'private/nov24-fixed-880-run/fixed.f3read.txt').is_file(),
        'nov24 run files not present',
    )
    def test_report_matches_nov24_outputs(self):
        import shutil
        import tempfile
        orig = ROOT / 'private/nov24-fixed-880-run'
        with tempfile.TemporaryDirectory() as td:
            tmp = Path(td)
            run = tmp / 'fixed'
            shutil.copytree(orig / 'fixed', run)
            for name in ('clean.txt', 'compcost.txt', 'settingsrec.txt', 'icons-table.txt'):
                (run / name).unlink(missing_ok=True)
            shutil.copy2(run / 'plugin-raw.log', run / 'plugin.log')
            (run / 'plugin-raw.log').unlink()
            out = tmp / 'out'
            rc = wr.generate_report(run, out_dir=out, label='fixed', no_ktrace=False)
            self.assertEqual(rc, 0)
            for name in ('clean.txt', 'compcost.txt', 'settingsrec.txt', 'icons-table.txt',
                         'plugin.log', 'window.txt', 'passtime.txt'):
                self.assertEqual((run / name).read_text(), (orig / 'fixed' / name).read_text(), name)
            self.assertEqual((out / 'fixed.f3read.txt').read_text(), (orig / 'fixed.f3read.txt').read_text())
            self.assertTrue((out / 'fixed.post.txt').read_text().startswith((orig / 'fixed.post.txt').read_text()))
            self.assertIn('== felt lag\n', (out / 'fixed.post.txt').read_text())

    @unittest.skipUnless(
        all((R11 / name).is_file() for name in ('workload.jsonl', 'rings-s4a.csv', 'slow-s4a.md', 'cpu-clock-s4a.json'))
        and (R11.parent / 's4a.f3read.txt').is_file(),
        'R11 report files not present',
    )
    def test_report_matches_r11_phase_metrics_and_handles_missing_power_ktrace(self):
        import shutil
        import tempfile
        with tempfile.TemporaryDirectory() as td:
            tmp = Path(td)
            run = tmp / 's4a'
            shutil.copytree(R11, run)
            out = tmp / 'out'
            rc = wr.generate_report(run, out_dir=out, label='s4a', no_ktrace=False)
            self.assertEqual(rc, 0)
            self.assertEqual((out / 'schedon-end.txt').read_text(), (R11.parent / 'schedon-end.txt').read_text())
            self.assertEqual((run / 'icons-table.txt').read_text(), (R11 / 'icons-table.txt').read_text())
            self.assertEqual((run / 'compcost.txt').read_text(), (R11 / 'compcost.txt').read_text())
            f3 = (out / 's4a.f3read.txt').read_text()
            for expected in (
                's4a    drag            ontime  99.3% (307)  cpu/frame  2.74 ms  onP  99.1%  most-used CPU2  26.9%  MHz 3587',
                's4a    sweep           ontime 100.0% (96)  cpu/frame  2.16 ms  onP  97.2%  most-used CPU2  29.9%  MHz 3541',
                's4a    mission_control ontime  98.4% (1898)  cpu/frame  2.20 ms  onP  99.7%  most-used CPU3  26.4%  MHz 3640',
                's4a    space_switch    ontime  90.4% (1277)  cpu/frame  4.40 ms  onP  99.9%  most-used CPU0  27.4%  MHz 3730',
                's4a ring records lost: 0',
                's4a self-off 0',
            ):
                self.assertIn(expected, f3)
            post = (out / 's4a.post.txt').read_text()
            for expected in (
                'poll end 565.234 polls 251',
                'jobs-submitted=15720 jobs-done=15720',
                's4a    drag            ontime  305/ 307  99.3%  main   2.74 ms/frame  onP 99.1 % MHz all/P/E 3587/3588/3414',
            ):
                self.assertIn(expected, post)


if __name__ == '__main__':
    unittest.main()
