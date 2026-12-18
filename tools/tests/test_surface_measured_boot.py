#!/usr/bin/env python3
"""measured-boot (tools/surface.py): boot-args readback, Boot0080, the lock retry and the workload gate.

The lock timings match a representative boot trace: every boot unlocked at
about up 110 s and locked at about up 210 s.
"""
import contextlib
import importlib.util
import inspect
import io
import json
import os
from pathlib import Path
import shlex
import subprocess
import tempfile
from unittest import mock
import unittest

ROOT = Path(__file__).resolve().parents[2]
ARGS = 'debug=0x100 bigsurf-metal-opt=0x1f'


def load_esp_tests():
    spec = importlib.util.spec_from_file_location('surface_esp_fixtures', ROOT / 'tools/tests/test_surface_esp.py')
    module = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(module)
    return module


ESP = load_esp_tests()
BOOT0080_VAR = '8BE4DF61-93CA-11D2-AA0D-00E098032B8C:Boot0080'
BOOT_PATH_VAR = '4D1FDA02-38C7-4A6A-9CC6-4BCCA8B30102:boot-path'
# Boot0080 as the firmware's path to the external disk was captured in 2026 (Pci(0xD,0x0)), and
# as run-20261115T094934Z-strict read it, behind the USB hub on Pci(0x14,0x0).
CAPTURED = (ESP.FIX / 'nvram-boot0080.txt').read_text()
HUB = 'PciRoot(0x0)/Pci(0x14,0x0)/USB(0x8,0x0)/USB(0x0,0x0)/USB(0x3,0x0)'
HUB_BOOT0080 = ESP.with_hardware(CAPTURED, ESP.ACPI + ESP.PCI(0x14, 0) + ESP.USB(8, 0) + ESP.USB(0, 0) + ESP.USB(3, 0))
BLESS_BOOT0080 = ESP.with_hardware(CAPTURED, ESP.ACPI + ESP.PCI(0x14, 0) + ESP.USB(0, 0))


def boot_path(hardware):
    return f'{BOOT_PATH_VAR}\t{hardware}/HD(1,GPT,{ESP.EXT_ESP},0x28,0x64000)/\\EFI\\OC\\OpenCore.efi%00\n'


def boot_lines(boot0080, path):
    return {BOOT0080_VAR: boot0080, BOOT_PATH_VAR: path}


def load_surface():
    spec = importlib.util.spec_from_file_location('surface_under_test', ROOT / 'tools/surface.py')
    module = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(module)
    return module


class FakeSurface:
    """Uptime advances with time.sleep; a reboot starts a new boot at up 40 (when wait returns)."""

    def __init__(self, sessions, stored=ARGS, boot=None):
        self.sessions = sessions          # per boot: function up -> 'locked' | 'unlocked' | 'unknown'
        self.stored = stored
        self.boot = boot or boot_lines(HUB_BOOT0080, boot_path(HUB))
        self.boots = -1
        self.up = 0
        self.reboots = 0
        self.workload_up = None
        self.stall_calls = []
        self.cookie, self.cookie_reads = '0', 0
        self.stall_order = []
        self.awake, self.awake_with = [], []
        self.stall_trace_ok = True
        self.stall_teardown_ok = True

    def sleep(self, seconds):
        self.up += seconds

    def wait(self, timeout=900):
        self.boots += 1
        self.up = 40

    def request_reboot(self):
        self.reboots += 1

    def console(self):
        return self.up, self.sessions[min(self.boots, len(self.sessions) - 1)](self.up)

    def ssh_run(self, command, data=None, timeout=300):
        out = f'boot-args\t{self.stored}\n' if command == 'nvram boot-args' else ''
        if 'autoLoginUserScreenLocked' in command:
            self.cookie_reads += 1
            out = f'{self.cookie}\n'
        if 'caffeinate' in command:
            self.awake.append('start' if '-d -t' in command else 'stop')
            if self.awake[-1] == 'start':
                self.awake_with.append(list(self.stall_order))
            out = '4321\n' if '-d -t' in command else ''
        return subprocess.CompletedProcess(command, 0, out.encode(), b'')

    quit_rc, quit_up, workload_up = 0, None, None

    def quit_apps(self, keep, out):
        self.quit_up, self.quit_keep = self.up, keep
        self.up += 20
        return self.quit_rc

    def workload(self, command, out, up_start):
        self.workload_up = up_start
        self.stall_order.append('workload')
        self.up += 60
        return 0


def unlocked(up):
    return 'unknown' if up < 110 else 'unlocked'


def locked(up):
    return 'unknown' if up < 110 else 'locked'


def run_e(up):
    return 'unknown' if up < 110 else 'unlocked' if up < 210 else 'locked'


class MeasuredBoot(unittest.TestCase):
    def run_boot(self, fake, **kwargs):
        surface = load_surface()
        patches = [
            mock.patch.object(surface, 'read_lease', lambda: {'holder': 'test'}),
            mock.patch.object(surface, 'helper', lambda *a, check=True: b''),
            # the live config's half of the write is test_surface_everyday_args.SetBootArgs
            mock.patch.object(surface, 'write_boot_args', lambda value, run=False, current=None, check=True: b''),
            mock.patch.object(surface, 'ssh_run', fake.ssh_run),
            mock.patch.object(surface, 'read_boot_lines', lambda: fake.boot),
            mock.patch.object(surface, 'request_reboot', fake.request_reboot),
            mock.patch.object(surface, 'wait', fake.wait),
            mock.patch.object(surface, 'boot_probe', lambda timeout=8: [f'uuid-{fake.boots}', 'x']),
            mock.patch.object(surface, 'console_reading', fake.console),
            mock.patch.object(surface, 'run_workload', fake.workload),
            mock.patch.object(surface, 'windowserver_pid', lambda: 400),
            mock.patch.object(surface, 'diag_reports', lambda: set()),
            mock.patch.object(surface.time, 'sleep', fake.sleep),
            mock.patch.object(surface, 'run_quit_user_apps', fake.quit_apps),
            # measured_boot registers display_awake_stop with atexit; left registered, it would run at interpreter
            # exit, after these patches are gone, as a real ssh to the host in private/surface-access.json.
            mock.patch.object(surface.atexit, 'register', lambda *a, **k: None),
            mock.patch.object(surface, 'stall_collect',
                              lambda out, f, t=60, w2='after-window1', w2s=60: (
                                  fake.stall_calls.append((f, t, w2, w2s)) or fake.stall_order.append('stall')
                                                   or {'files': ['early.ktrace'], 'trace_ok': fake.stall_trace_ok,
                                                       'trace_bytes': 128, 'teardown_ok': fake.stall_teardown_ok,
                                                       'collect_rc': 0, 'info': ''})),
        ]
        with tempfile.TemporaryDirectory() as out, contextlib.ExitStack() as stack:
            for p in patches:
                stack.enter_context(p)
            stack.enter_context(contextlib.redirect_stdout(io.StringIO()))
            return surface.measured_boot(kwargs.pop('boot_args', ARGS), 'T', out, **kwargs)

    def test_a_boot_args_readback_mismatch_fails_before_any_reboot(self):
        fake = FakeSurface([unlocked], stored='debug=0x100')
        summary = self.run_boot(fake)
        self.assertEqual((summary['result'], summary['rc'], fake.reboots), ('boot-args-mismatch', 1, 0))

    def test_boot0080_on_the_booted_usb_disk_reboots(self):
        fake = FakeSurface([unlocked], boot=boot_lines(HUB_BOOT0080, boot_path(HUB)))
        summary = self.run_boot(fake, workload='true')
        self.assertEqual((summary['result'], fake.reboots), ('ok', 1))
        self.assertIn(f'is on the booted disk {HUB}', summary['boots'][0]['boot0080'])

    def test_the_pci_d_form_is_accepted_as_boot_check_accepts_it(self):
        ext = 'PciRoot(0x0)/Pci(0xD,0x0)/USB(0x1,0x0)'
        for boot in (boot_lines(CAPTURED, None), boot_lines(CAPTURED, boot_path(ext))):
            fake = FakeSurface([unlocked], boot=boot)
            summary = self.run_boot(fake, workload='true')
            self.assertEqual((summary['result'], fake.reboots), ('ok', 1), summary['boots'][0]['boot0080'])

    def test_a_boot0080_off_the_booted_disk_fails_before_any_reboot(self):
        for boot in (boot_lines(BLESS_BOOT0080, boot_path(HUB)), boot_lines(CAPTURED, boot_path(HUB)),
                     boot_lines(HUB_BOOT0080, None)):
            fake = FakeSurface([unlocked], boot=boot)
            summary = self.run_boot(fake)
            self.assertEqual((summary['result'], summary['rc'], fake.reboots), ('boot0080-wrong', 1, 0))

    def test_attended_picker_skips_only_the_boot0080_check(self):
        stale = boot_lines(BLESS_BOOT0080, boot_path(HUB))
        fake = FakeSurface([unlocked], boot=stale)
        summary = self.run_boot(fake, workload='true', attended_picker=True)
        self.assertEqual((summary['result'], fake.reboots), ('ok', 1))
        self.assertIn('--attended-picker', summary['boots'][0]['boot0080'])
        # Every other guard still refuses before any reboot.
        fake = FakeSurface([unlocked], stored='debug=0x100', boot=stale)
        summary = self.run_boot(fake, attended_picker=True)
        self.assertEqual((summary['result'], fake.reboots), ('boot-args-mismatch', 0))
        fake = FakeSurface([unlocked], boot=stale)
        surface = load_surface()
        with mock.patch.object(surface, 'read_lease', lambda: None), \
                tempfile.TemporaryDirectory() as out:
            summary = surface.measured_boot(ARGS, 'T', out, attended_picker=True)
        self.assertEqual((summary['result'], fake.reboots), ('no-lease', 0))

    def test_a_missing_boot0080_fails_before_any_reboot(self):
        fake = FakeSurface([unlocked], boot=boot_lines(None, boot_path(HUB)))
        summary = self.run_boot(fake)
        self.assertEqual((summary['result'], fake.reboots), ('boot0080-wrong', 0))
        self.assertIn('Boot0080 is missing', summary['boots'][0]['boot0080'])

    def test_locked_at_the_first_console_reading_reboots_once(self):
        fake = FakeSurface([locked, unlocked])
        summary = self.run_boot(fake, workload='true')
        self.assertEqual((summary['result'], fake.reboots), ('ok', 2))
        self.assertEqual([b['console_first'] for b in summary['boots']], ['locked', 'unlocked'])

    def test_locked_at_login_on_every_boot_stops_after_the_retries(self):
        fake = FakeSurface([locked])
        summary = self.run_boot(fake)
        self.assertEqual((summary['result'], summary['rc'], fake.reboots), ('locked-at-login', 4, 2))

    def test_a_lock_after_the_unlock_is_a_result_not_a_reboot(self):
        fake = FakeSurface([run_e])
        summary = self.run_boot(fake, workload='true', at_uptime=300)
        self.assertEqual((summary['result'], fake.reboots), ('locked-after-unlock', 1))
        self.assertIsNone(fake.workload_up)

    def test_a_pending_cookie_lock_is_locked_before_any_workload_step(self):
        fake = FakeSurface([unlocked])
        fake.cookie = '1'
        summary = self.run_boot(fake, workload='true', hold=30)
        self.assertEqual((summary['result'], summary['rc']), ('locked-at-login', 4))
        self.assertIn('cookie lock pending', summary['note'])
        self.assertEqual((fake.workload_up, fake.awake, fake.reboots), (None, [], 1))

    def test_a_clear_cookie_lock_proceeds_to_the_workload(self):
        fake = FakeSurface([unlocked])
        summary = self.run_boot(fake, workload='true')
        self.assertEqual((summary['result'], fake.cookie_reads), ('ok', 1))
        self.assertIsNotNone(fake.workload_up)

    def test_the_workload_starts_at_the_at_uptime_gate(self):
        fake = FakeSurface([unlocked])
        summary = self.run_boot(fake, workload='true')
        self.assertEqual(summary['up_start'], 180)
        self.assertEqual(fake.workload_up, 180)

    def test_the_display_assertion_is_held_across_the_workload_and_released(self):
        fake = FakeSurface([unlocked])
        self.run_boot(fake, workload='true')
        self.assertEqual(fake.awake, ['start', 'stop'])
        self.assertEqual(fake.awake_with, [[]])   # held before the workload ran

    def test_stall_boot_args_adds_the_at_boot_trace_tokens(self):
        surface = load_surface()
        value, error = surface.stall_boot_args(ARGS)
        self.assertIsNone(error)
        self.assertEqual(value.split()[:len(ARGS.split())], ARGS.split())
        self.assertIn(f'trace={surface.STALL_TRACE_EVENTS}', value.split())
        self.assertIn('trace_typefilter=' + surface.STALL_TRACE_FILTER, value.split())

    def test_stall_boot_args_refuses_an_existing_trace_token(self):
        surface = load_surface()
        _, error = surface.stall_boot_args(ARGS + ' trace=1000')
        self.assertIn('already set trace=', error)

    def test_stall_boot_args_refuses_a_filter_entry_that_is_not_a_class_or_subclass(self):
        surface = load_surface()
        _, error = surface.stall_boot_args(ARGS, filter_desc='S0x0140,NOPE')
        self.assertIn('C0xHH or S0xHHHH', error)

    def test_stall_boot_args_refuses_an_event_count_outside_the_range(self):
        surface = load_surface()
        self.assertIn('50000..2000000', surface.stall_boot_args(ARGS, events=10)[1])
        self.assertIn('50000..20000000', surface.stall_boot_args(ARGS, events=30_000_000)[1])

    def test_the_stall_collect_script_reads_the_existing_session_and_never_reboots(self):
        surface = load_surface()
        script = surface.stall_collect_script(surface.STALL_TRACE_FILTER, 45)
        self.assertIn('ktrace dump -E', script)
        self.assertIn('-T 45', script)
        self.assertNotIn('reboot', script)
        self.assertNotIn('trace=', script)

    def test_the_stall_script_names_the_raw_file_resets_the_session_and_reads_it_back(self):
        surface = load_surface()
        script = surface.stall_collect_script('S0x0140', 30)
        # ktrace dump with no path writes trace001.ktrace in the cwd: the raw file has an explicit path
        self.assertIn('"$D/early.ktrace"', script)
        self.assertIn('ktrace reset', script)
        self.assertIn('ktrace info', script)
        self.assertLess(script.index('ktrace dump'), script.index('ktrace reset'))
        self.assertLess(script.index('ktrace reset'), script.index('ktrace info'))
        # `reset` keeps the buffer allocated; `remove` frees it, and its status plus the state after it are the
        # receipt (the pre-removal info only proves tracing off).
        self.assertLess(script.index('ktrace info'), script.index('ktrace remove'))
        self.assertIn('ktrace-remove.txt', script)
        self.assertLess(script.index('ktrace remove'), script.index('ktrace-info-after-remove.txt'))

    def test_the_window_two_script_arms_the_scheduler_class_after_a_refusal_guard(self):
        surface = load_surface()
        script = surface.stall_window2_script('/Users/Shared/x', 30)
        self.assertIn('if [ ! -s "$D/early.ktrace" ]', script)
        self.assertIn('refused.txt', script)
        self.assertLess(script.index('exit 3'), script.index('ktrace init'))   # refuses before any arming
        self.assertIn(f'ktrace init -n {surface.STALL_WINDOW2_EVENTS}', script)
        self.assertEqual(surface.STALL_WINDOW2_EVENTS, 7588200)
        self.assertIn(f'ktrace setopt -f {surface.STALL_WINDOW2_FILTER}', script)
        self.assertIn('ktrace enable', script)
        self.assertIn('sleep 32', script)                                       # window + 2
        self.assertLess(script.index('ktrace enable'), script.index('sleep'))
        self.assertLess(script.index('sleep'), script.index('ktrace disable'))
        self.assertIn('"$D/window2.ktrace"', script)
        self.assertIn('ktrace reset', script)
        self.assertIn('ktrace info', script)
        self.assertIn('ktrace remove', script)
        self.assertIn('window2-remove.txt', script)
        self.assertLess(script.index('ktrace remove'), script.index('window2-info-after-remove.txt'))
        # The older CLI's spelling is gone from this macOS: start/stop and `init -B` are rejected.
        self.assertNotIn('ktrace start', script)
        self.assertNotIn('ktrace stop', script)
        self.assertNotIn(' -B ', script)

    def test_stall_collection_transports_bytes_and_executes_existing_mode_dump(self):
        # Real stall_collect -> root_sh, only the SSH subprocess is replaced.
        # Supply synthetic access data on disk, never the operator's credentials.
        real_run = subprocess.run
        for dump_rc in (0, 64):
            with self.subTest(dump_rc=dump_rc), tempfile.TemporaryDirectory() as d:
                surface = load_surface()
                base = Path(d)
                surface.ACCESS = base / 'access.json'
                surface.ACCESS.write_text(json.dumps({
                    'sudo_password': 'test-only', 'user': 'test', 'host': 'invalid.test'}))
                remote = base / 'remote'
                # The patched defaults tuple must match the function's own, in length and order: patching a
                # tuple of another shape onto stall_collect_script was oc-flash2's TypeError.
                # Both scripts take (…, remote, …) with the module default; production passes STALL_REMOTE
                # explicitly, so the test points that constant at its own directory.
                for fn, expected in ((surface.stall_collect_script, 2), (surface.stall_window2_script, 2)):
                    sig = inspect.signature(fn)
                    self.assertEqual(expected, sum(1 for p in sig.parameters.values()
                                                   if p.default is not inspect.Parameter.empty), fn.__name__)
                surface.STALL_REMOTE = str(remote)
                calls = base / 'calls'
                ktrace = base / 'ktrace'
                ktrace.write_text(
                    '#!/bin/sh\n'
                    'printf "%s\\n" "$*" >> "$KTRACE_CALLS"\n'
                    'case "$1" in\n'
                    'dump)\n'
                    '  [ "$2" = -E ] || exit 64\n'
                    '  if [ "$KTRACE_DUMP_RC" = 0 ]; then\n'
                    '    eval "path=\\${$#}"\n'
                    '    printf "\\000\\003\\252\\125" > "$path"\n'
                    '    printf "sample%.0s" 1 2 3 4 5 6 7 8 9 10 11 12 13 14 15 16 >> "$path"\n'
                    '  fi\n'
                    '  exit "$KTRACE_DUMP_RC";;\n'
                    'init|setopt|enable|disable|reset) exit 0;;\n'
                    'remove) exit 0;;\n'
                    'info) echo "Tracing is off";;\n'
                    '*) exit 64;;\n'
                    'esac\n')
                ktrace.chmod(0o755)
                root_calls, scripts = [], []

                def ssh_boundary(argv, **kwargs):
                    self.assertEqual(argv[0], 'ssh')
                    data = kwargs.get('input')
                    if data is None:
                        return subprocess.CompletedProcess(argv, 0, b'', b'')
                    # This operation itself fails before the boundary if root_sh receives str.
                    self.assertIsInstance(data, bytes)
                    credential, script = data.split(b'\n', 1)
                    self.assertTrue(credential == b'test-only')
                    scripts.append(script)
                    if len(scripts) == 1:
                        self.assertEqual(script, surface.stall_collect_script('S0x0140', 45, str(remote)).encode())
                        self.assertEqual(kwargs['timeout'], 225)
                    else:
                        self.assertEqual(script, surface.stall_window2_script(str(remote), 0).encode())
                        self.assertEqual(kwargs['timeout'], 180)
                    self.assertTrue(kwargs['capture_output'])
                    root_calls.append(argv)
                    # Execute the production script with only ktrace doubled; no local tracing.
                    return real_run(['/bin/sh'], input=script, capture_output=True,
                                    timeout=10, env={**os.environ, 'PATH': f'{base}:/usr/bin:/bin',
                                                   'KTRACE_CALLS': str(calls),
                                                   'KTRACE_DUMP_RC': str(dump_rc)})

                with mock.patch.object(surface.subprocess, 'run', side_effect=ssh_boundary):
                    result = surface.stall_collect(base / 'out', 'S0x0140', 45, window2_seconds=0)
                self.assertEqual(len(root_calls), 2)          # window 1, then window 2
                self.assertEqual(result['collect_rc'], dump_rc)
                executed = [shlex.split(line) for line in calls.read_text().splitlines()]
                dump_at = executed.index(['dump', '-E', '-T', '45', str(remote / 'early.ktrace')])
                armed = [i for i, c in enumerate(executed) if c[0] in ('init', 'enable')]
                if dump_rc == 0:
                    # Window 2 is armed only after window 1's dump, and with the scheduler filter.
                    self.assertTrue(armed and min(armed) > dump_at, executed)
                    self.assertEqual(executed[dump_at + 1], ['reset'])
                    self.assertIn(['init', '-n', str(surface.STALL_WINDOW2_EVENTS)], executed)
                    self.assertIn(['setopt', '-f', surface.STALL_WINDOW2_FILTER], executed)
                    self.assertIn(['enable'], executed)
                    self.assertIn(['disable'], executed)
                    self.assertIn(['dump', '-E', str(remote / 'window2.ktrace')], executed)
                    self.assertEqual(result['window2_rc'], 0)
                    # The copy-back is faked here, so window 2 is checked where the script wrote it.
                    self.assertTrue(surface.ktrace_file_ok(remote / 'window2.ktrace'))
                else:
                    # No early.ktrace: the window-2 script refuses before any ktrace command.
                    self.assertEqual(armed, [], executed)
                    self.assertEqual([c for c in executed if c[0] not in ('dump', 'reset', 'info', 'remove')], [])
                    self.assertTrue((remote / 'refused.txt').exists())
                    self.assertEqual(result['window2_rc'], 3)
                    self.assertFalse((remote / 'window2.ktrace').exists())
                # Window 1's exact argv, including reset/readback/remove even when dump fails.
                self.assertEqual(executed[:dump_at + 5], [
                    ['dump', '-E', '-T', '45', str(remote / 'early.ktrace')], ['reset'], ['info'], ['remove'],
                    ['info']])
                # Window 2 also ends with remove, then the after-remove info that is its receipt.
                self.assertEqual(executed[-2:], [['remove'], ['info']])
                self.assertEqual([c[0] for c in executed].count('remove'), 2 if dump_rc == 0 else 1)

    def test_stall_collect_reports_the_windows_that_actually_ran(self):
        # after-window1 runs both; deferred and off return after window 1, so the operator runs window 2 later.
        surface = load_surface()
        for mode, expect in (('after-window1', ['window1', 'window2']), ('deferred', ['window1']),
                             ('off', ['window1'])):
            calls = []

            def fake_root(script, timeout=None, capture=False):
                calls.append(script.decode())
                return subprocess.CompletedProcess([], 0, b'', b'')
            with tempfile.TemporaryDirectory() as d, \
                    mock.patch.object(surface, 'root_sh', fake_root), \
                    mock.patch.object(surface, 'ssh', lambda *a, **k: b''):
                result = surface.stall_collect(d, 'S0x0140', 45, mode, 0)
            self.assertEqual(list(result['windows']), expect, mode)
            self.assertEqual(len(calls), len(expect), mode)
            self.assertEqual(result['window2_mode'], mode)
            self.assertEqual('window2_rc' in result, mode == 'after-window1', mode)
            for name in expect:
                self.assertIn('teardown_ok', result['windows'][name])

    def test_stall_window2_subcommand_refuses_without_window_one_and_arms_nothing(self):
        surface = load_surface()
        real_run = subprocess.run
        with tempfile.TemporaryDirectory() as d:
            base = Path(d)
            calls = base / 'calls'
            ktrace = base / 'ktrace'
            ktrace.write_text('#!/bin/sh\nprintf "%s\\n" "$*" >> "$KTRACE_CALLS"\nexit 0\n')
            ktrace.chmod(0o755)
            surface.STALL_REMOTE = str(base / 'remote')
            Path(surface.STALL_REMOTE).mkdir()   # window 1 left its directory, but no early.ktrace

            def fake_root(script, timeout=None, capture=False):
                return real_run(['/bin/sh'], input=script, capture_output=True, timeout=10,
                                env={**os.environ, 'PATH': f'{base}:/usr/bin:/bin', 'KTRACE_CALLS': str(calls)})
            import tarfile
            def fake_ssh(command, data=None, check=True, timeout=300):
                if command.startswith('tar czf -'):
                    buf = io.BytesIO()
                    with tarfile.open(fileobj=buf, mode='w:gz') as archive:
                        archive.add(surface.STALL_REMOTE, arcname='bigsurf-stall-boot')
                    return buf.getvalue()
                return b''
            with mock.patch.object(surface, 'root_sh', fake_root), \
                    mock.patch.object(surface, 'ssh', fake_ssh):
                result = surface.stall_window2_fetch(base / 'out', 0)
            self.assertEqual(result['window2_rc'], 3)
            self.assertTrue(result['refused'])
            self.assertFalse(result['window2_ok'])
            self.assertFalse(result['buffer_freed'])
            # The refusal is before any ktrace command: nothing was armed over a missing window 1.
            self.assertFalse(calls.exists() and calls.read_text().strip(), calls.read_text() if calls.exists() else '')
            # The receipt is the record; the exit status is the verdict, so a refusal cannot look like a success.
            argv = ['surface.py', 'stall-window2', '--seconds', '0', '--output', str(base / 'out2')]
            with mock.patch.object(surface, 'root_sh', fake_root), \
                    mock.patch.object(surface, 'ssh', fake_ssh), \
                    mock.patch.object(surface.sys, 'argv', argv), \
                    contextlib.redirect_stdout(io.StringIO()) as shown:
                with self.assertRaises(SystemExit) as raised:
                    surface.main()
            self.assertEqual(raised.exception.code, 1)
            self.assertEqual(json.loads(shown.getvalue())['window2_rc'], 3)

    def test_the_cli_forwards_the_stall_window2_options_to_the_boot(self):
        # The options were parsed but never passed on, so the CLI always armed window 2 after window 1 whatever the
        # operator asked for. This drives the real dispatch, not the function.
        surface = load_surface()
        seen = {}

        def fake_boot(*a, **k):
            seen['args'] = a
            return {'rc': 0}
        with tempfile.TemporaryDirectory() as d:
            args_file = Path(d) / 'boot-args.txt'
            args_file.write_text('debug=0x100\n')
            argv = ['surface.py', 'measured-boot', '--boot-args-file', str(args_file), '--tag', 'T',
                    '--out', str(Path(d) / 'out'), '--stall-boot',
                    '--stall-window2', 'deferred', '--stall-window2-seconds', '45']
            with mock.patch.object(surface, 'measured_boot', fake_boot), \
                    mock.patch.object(surface.sys, 'argv', argv):
                with self.assertRaises(SystemExit):
                    surface.main()
        self.assertEqual(seen['args'][-2:], ('deferred', 45), seen)
        # And with those values the collection arms nothing: one root call (window 1), no window 2 root call.
        calls = []

        def fake_root(script, timeout=None, capture=False):
            calls.append(script.decode())
            return subprocess.CompletedProcess([], 0, b'', b'')
        with tempfile.TemporaryDirectory() as d, \
                mock.patch.object(surface, 'root_sh', fake_root), \
                mock.patch.object(surface, 'ssh', lambda *a, **k: b''):
            result = surface.stall_collect(d, 'S0x0140', 45, *seen['args'][-2:])
        self.assertEqual(list(result['windows']), ['window1'])
        self.assertEqual(len(calls), 1)

    def test_tdr_readiness_reads_capture_state_without_provoking_a_timeout(self):
        # #730: one read-only pass over the Surface's capture sysctl, spool and the plugin's registrations.
        surface = load_surface()
        seen = []
        cases = [
            ('capture=\nfirst=0\nspool=3\nnewest=tdr-capture-abc-7.txt\ncrumbs=2\n',
             dict(verdict='ready', bigsurfxe=True, pending=False, breadcrumb_registrations=2, spool_files=3,
                  newest='tdr-capture-abc-7.txt')),
            ('capture=bigsurfxe: seq=9 batch done\nfirst=1\nspool=2\nnewest=a.txt\ncrumbs=4\n',
             dict(verdict='capture-waiting', bigsurfxe=True, pending=True, breadcrumb_registrations=4, spool_files=2)),
            ('capture=\nfirst=0\nspool=0\nnewest=\ncrumbs=0\n',
             dict(verdict='no-owner', bigsurfxe=True, pending=False, breadcrumb_registrations=0, spool_files=0)),
            ('first=\nspool=\nnewest=\ncrumbs=\n',
             dict(verdict='not-ready', bigsurfxe=False)),
        ]
        for answer, want in cases:
            def fake_ssh(command, data=None, check=True, timeout=300):
                seen.append(command)
                return answer.encode()
            with mock.patch.object(surface, 'ssh', side_effect=fake_ssh):
                report = surface.tdr_readiness()
            for key, value in want.items():
                self.assertEqual(report[key], value, (answer, key))
            self.assertIn('why', report)
        # Every pass is the same read-only script: no trace start/stop, no sudo, no timeout is provoked.
        self.assertEqual(len(seen), len(cases))
        script = surface.TDR_READINESS_SCRIPT
        self.assertIn('sysctl -n debug.bigsurfxe_tdr_capture', script)
        self.assertIn('/Library/Logs/BigSurf/xe-tdr', script)
        for banned in ('ktrace', 'sudo', 'reboot', 'rm ', 'bless'):
            self.assertNotIn(banned, script)

    def test_a_ktrace_file_is_checked_by_magic_and_size(self):
        surface = load_surface()
        with tempfile.TemporaryDirectory() as d:
            good = Path(d, 'early.ktrace')
            good.write_bytes(surface.KTRACE_MAGIC + b'\0' * 96)
            self.assertTrue(surface.ktrace_file_ok(good))
            bad = Path(d, 'text.ktrace')
            bad.write_bytes(b'ktrace: text output\n' * 8)
            self.assertFalse(surface.ktrace_file_ok(bad))
            self.assertFalse(surface.ktrace_file_ok(Path(d, 'missing.ktrace')))

    def test_the_stall_option_collects_once_without_another_boot(self):
        fake = FakeSurface([unlocked])
        summary = self.run_boot(fake, stall=('S0x0140', 60))
        self.assertEqual(fake.stall_calls, [('S0x0140', 60, 'after-window1', 60)])
        self.assertEqual(len(summary['boots']), 1)
        self.assertEqual(fake.reboots, 1)
        self.assertEqual(summary['stall_boot']['files'], ['early.ktrace'])

    def test_the_stall_collection_runs_before_the_workload_at_its_uptime(self):
        fake = FakeSurface([unlocked])
        summary = self.run_boot(fake, workload='true', at_uptime=378, stall=('S0x0140', 60), stall_at=250)
        self.assertEqual(fake.stall_order, ['stall', 'workload'])
        self.assertEqual(summary['stall_boot']['at_uptime'], 250)
        self.assertEqual(len(fake.stall_calls), 1)
        self.assertEqual(len(summary['boots']), 1)

    def test_a_failed_teardown_stops_the_workload(self):
        fake = FakeSurface([unlocked])
        fake.stall_teardown_ok = False
        summary = self.run_boot(fake, workload='true', at_uptime=378, stall=('S0x0140', 60), stall_at=250)
        self.assertEqual(summary['result'], 'setup-failed')
        self.assertIn('workload not started', summary['note'])
        self.assertNotIn('workload', fake.stall_order)
        self.assertIsNone(fake.workload_up)

    def test_a_lost_dump_with_tracing_off_still_runs_the_workload(self):
        fake = FakeSurface([unlocked])
        fake.stall_trace_ok = False
        summary = self.run_boot(fake, workload='true', at_uptime=378, stall=('S0x0140', 60), stall_at=250)
        self.assertEqual(summary['result'], 'ok')
        self.assertEqual(fake.stall_order, ['stall', 'workload'])
        self.assertEqual(summary['stall_boot']['trace_ok'], False)
        self.assertEqual(summary['stall_boot']['teardown_ok'], True)

    def test_stall_collect_at_after_the_workload_gate_is_refused_before_booting(self):
        fake = FakeSurface([unlocked])
        summary = self.run_boot(fake, workload='true', at_uptime=300, stall=('S0x0140', 60), stall_at=378)
        self.assertEqual((summary['result'], summary['rc'], summary['boots']), ('setup-failed', 2, []))
        self.assertEqual(fake.reboots, 0)

    # Run 1121c: --at-uptime 420 in a boot with bigsurf-present-trace-after=360; workload-run refused the start
    # (exit 5) after the reboot. The command is the one that run's run-workload.sh held.
    TRACE_ARGS = ARGS + (' bigsurf-present-trace=1 bigsurf-gpu-stats=1 -bsp-telemetry'
                         ' bigsurf-present-trace-after=360 bigsurf-present-trace-for=90')
    WORKLOAD = ('python3 -I -u tools/workload-run.py run --n 360 --trace-for 90 --latest-start 50 --latest-run 50 '
                '--settle 30 --out "$run" --label k1121b --pass-away 1,4 --top --status-file "$run/workload.status"')

    def refused(self, **kwargs):
        fake = FakeSurface([unlocked], stored=self.TRACE_ARGS)
        summary = self.run_boot(fake, boot_args=self.TRACE_ARGS, **kwargs)
        self.assertEqual((summary['result'], summary['rc'], summary['boots']), ('setup-failed', 2, []))
        self.assertEqual((fake.reboots, fake.workload_up, fake.quit_up), (0, None, None))
        return summary['note']

    def test_a_gate_past_the_present_trace_window_is_refused_before_any_reboot(self):
        note = self.refused(workload=self.WORKLOAD, at_uptime=420)
        self.assertIn('--at-uptime 420', note)
        self.assertIn('bigsurf-present-trace-after=360', note)
        self.assertIn('up 310', note)

    def test_the_gate_is_read_from_the_script_the_workload_command_runs(self):
        with tempfile.TemporaryDirectory() as d:
            script = Path(d) / 'run-workload.sh'
            script.write_text('#!/bin/sh\nrun=$(cd "$(dirname "$0")" && pwd)\ncd /repo || exit 1\n'
                              + self.WORKLOAD + '\nrc=$?\nexit $rc\n')
            note = self.refused(workload=f'sh {shlex.quote(str(script))}', at_uptime=420)
        self.assertIn('--at-uptime 420', note)
        self.assertIn('bigsurf-present-trace-after=360', note)

    def test_a_gate_inside_the_window_boots_and_runs_the_workload(self):
        fake = FakeSurface([unlocked], stored=self.TRACE_ARGS)
        summary = self.run_boot(fake, boot_args=self.TRACE_ARGS, workload=self.WORKLOAD, at_uptime=310)
        self.assertEqual((summary['result'], fake.reboots, fake.workload_up), ('ok', 1, 310))

    def test_a_window_the_boot_args_do_not_open_is_refused_before_any_reboot(self):
        note = self.refused(workload=self.WORKLOAD.replace('--n 360', '--n 420'), at_uptime=180)
        self.assertIn('--n 420', note)
        self.assertIn('bigsurf-present-trace-after=360', note)

    def test_a_token_the_workload_requires_and_the_boot_args_lack_is_refused_before_any_reboot(self):
        note = self.refused(workload=self.WORKLOAD + ' --token bigsurf-vrr=1', at_uptime=180)
        self.assertIn('bigsurf-vrr=1', note)

    def test_quit_user_apps_ahead_of_a_parked_textedit_is_refused_before_any_reboot(self):
        note = self.refused(workload=self.WORKLOAD + ' --park-textedit', at_uptime=180, quit_apps=[])
        self.assertIn('--park-textedit', note)
        fake = FakeSurface([unlocked], stored=self.TRACE_ARGS)
        summary = self.run_boot(fake, boot_args=self.TRACE_ARGS, workload=self.WORKLOAD + ' --park-textedit',
                                at_uptime=180, quit_apps=['Photos,TextEdit'])
        self.assertEqual((summary['result'], fake.reboots), ('ok', 1))

    def test_a_workload_that_is_not_workload_run_is_not_judged(self):
        fake = FakeSurface([unlocked], stored=self.TRACE_ARGS)
        summary = self.run_boot(fake, boot_args=self.TRACE_ARGS, workload='sh /nonexistent/protocol.sh', at_uptime=420)
        self.assertEqual((summary['result'], fake.reboots, fake.workload_up), ('ok', 1, 420))

    def test_a_late_unlock_moves_the_start_to_unlock_plus_30(self):
        fake = FakeSurface([lambda up: 'unknown' if up < 170 else 'unlocked'])
        summary = self.run_boot(fake, workload='true')
        self.assertEqual(summary['boots'][0]['console_up'], 170)
        self.assertEqual(summary['up_start'], 200)

    def test_quit_user_apps_runs_at_the_gate_and_the_workload_after_it(self):
        fake = FakeSurface([unlocked])
        summary = self.run_boot(fake, workload='true', quit_apps=['Photos'])
        self.assertEqual((fake.quit_up, fake.quit_keep), (180, ['Photos']))
        self.assertEqual((summary['result'], summary['up_start'], fake.workload_up), ('ok', 200, 200))

    def test_an_app_that_does_not_quit_stops_the_workload(self):
        fake = FakeSurface([unlocked])
        fake.quit_rc = 2
        summary = self.run_boot(fake, workload='true', quit_apps=[])
        self.assertEqual((summary['result'], summary['rc'], fake.workload_up), ('apps-not-quit', 6, None))


class FakeReboot:
    """The reboot's timeline on a fake clock: the old boot answers until `down`, nothing answers until `new_at`
    (None: never), then the new boot. `issue`: how the reboot's ssh session ends (an exit code, or 'hang' for a session
    the slow shutdown keeps open past the issue timeout)."""

    def __init__(self, down, new_at, issue):
        self.t, self.down, self.new_at, self.issue = 1000.0, down, new_at, issue
        self.start = self.t
        self.commands = []

    def monotonic(self):
        return self.t

    def sleep(self, seconds):
        self.t += seconds

    def boot_probe(self, timeout=8):
        up = self.t - self.start
        if up < self.down:
            return ['OLD-UUID', '{ sec = 100 }']
        if self.new_at is not None and up >= self.new_at:
            return ['NEW-UUID', '{ sec = 900 }']
        self.t += min(timeout, 5)   # ConnectTimeout to a machine that is down
        return None

    def ssh_run(self, command, data=None, timeout=300):
        self.commands.append((command, timeout))
        if self.issue == 'hang':
            self.t += timeout
            raise subprocess.TimeoutExpired(command, timeout)
        return subprocess.CompletedProcess(command, self.issue, b'', b'helper: refused' if self.issue not in (0, 255) else b'')


class Reboot(unittest.TestCase):
    def reboot(self, fake, timeout=900):
        surface = load_surface()
        with tempfile.TemporaryDirectory() as d, contextlib.ExitStack() as stack:
            for p in (mock.patch.object(surface, 'read_boot_check', lambda: (True, 'Boot0080 names the booted disk')),
                      mock.patch.object(surface, 'boot_probe', fake.boot_probe),
                      mock.patch.object(surface, 'ssh_run', fake.ssh_run),
                      mock.patch.object(surface, 'REBOOT_LOG', Path(d) / 'reboots.jsonl'),
                      mock.patch.object(surface, 'REBOOT_PENDING', Path(d) / 'pending.json'),
                      mock.patch.object(surface.time, 'monotonic', fake.monotonic),
                      mock.patch.object(surface.time, 'sleep', fake.sleep),
                      mock.patch.object(surface.sys, 'argv', ['surface.py', 'reboot', '--timeout', str(timeout)])):
                stack.enter_context(p)
            out = io.StringIO()
            stack.enter_context(contextlib.redirect_stdout(out))
            try:
                surface.main()
                rc = 0
            except SystemExit as e:
                rc = e.code
            events = [__import__('json').loads(l) for l in (Path(d) / 'reboots.jsonl').read_text().splitlines()]
            return rc, out.getvalue(), events, (Path(d) / 'pending.json').exists()

    def test_a_session_held_open_by_a_slow_shutdown_still_waits_for_the_new_boot(self):
        # run Z8: the old boot answered for a while, the session hung, the new boot came up 2.5 min later
        fake = FakeReboot(down=90, new_at=150, issue='hang')
        rc, out, events, pending = self.reboot(fake)
        self.assertEqual(rc, 0)
        self.assertEqual(fake.commands[0][1], 30)
        self.assertIn('session held open', out)
        self.assertIn('online after', out)
        kinds = [e['event'] for e in events]
        self.assertEqual(kinds, ['reboot_requested', 'reboot_issued', 'ssh_ready'])
        self.assertEqual((events[0]['old_boot_uuid'], events[2]['boot_uuid']), ('OLD-UUID', 'NEW-UUID'))
        self.assertFalse(pending)

    def test_old_boot_answering_is_not_the_new_boot(self):
        # the old boot keeps answering for 200 s after the session returned; ready only on the new UUID
        fake = FakeReboot(down=200, new_at=260, issue=0)
        rc, out, events, _ = self.reboot(fake)
        self.assertEqual(rc, 0)
        self.assertEqual(events[-1]['boot_uuid'], 'NEW-UUID')
        self.assertGreaterEqual(events[-1]['wait_seconds'], 260 - 0)

    def test_ssh_dropping_with_the_machine_counts_as_issued(self):
        fake = FakeReboot(down=5, new_at=100, issue=255)
        rc, out, events, _ = self.reboot(fake)
        self.assertEqual((rc, events[1]['session']), (0, 'dropped'))

    def test_no_new_boot_times_out_with_the_old_one_still_answering_or_not(self):
        for down in (10, 10_000):
            with self.subTest(down=down):
                fake = FakeReboot(down=down, new_at=None, issue=0)
                rc, out, events, pending = self.reboot(fake, timeout=300)
                self.assertNotEqual(rc, 0)
                self.assertIn('not reachable after 300 s', str(rc))
                self.assertEqual(events[-1]['event'], 'ssh_timeout')
                self.assertTrue(pending)

    def test_a_refusing_helper_stops_before_any_wait(self):
        fake = FakeReboot(down=10_000, new_at=None, issue=1)
        rc, out, events, _ = self.reboot(fake)
        self.assertIn('reboot refused (1)', str(rc))
        self.assertEqual([e['event'] for e in events], ['reboot_requested'])
        self.assertEqual(fake.t - fake.start, 0)

    def test_an_unreadable_current_boot_does_not_reboot(self):
        fake = FakeReboot(down=0, new_at=None, issue=0)
        surface = load_surface()
        with mock.patch.object(surface, 'read_boot_check', lambda: (True, 'ok')), \
                mock.patch.object(surface, 'boot_probe', lambda timeout=8: None), \
                mock.patch.object(surface, 'ssh_run', fake.ssh_run):
            with self.assertRaises(SystemExit) as e:
                surface.request_reboot()
        self.assertIn('cannot be read', str(e.exception.code))
        self.assertEqual(fake.commands, [])


class StallBootWindowTests(unittest.TestCase):
    """#705 R20: window 1 is the coarse set with a generous buffer, window 2 is the scheduler class alone."""

    def test_window1_is_coarse_and_generous(self):
        surface = load_surface()
        value, why = surface.stall_boot_args('keepsyms=1')
        self.assertIsNone(why)
        self.assertIn(f'trace={surface.STALL_TRACE_EVENTS}', value)
        self.assertIn(f'trace_typefilter={surface.STALL_TRACE_FILTER}', value)
        # no scheduler class in window 1: every MACH code is one subclass, so including it would take the firehose
        self.assertNotIn('S0x0140', surface.STALL_TRACE_FILTER)
        self.assertGreaterEqual(surface.STALL_TRACE_EVENTS, 4000000)

    def test_window2_is_sized_from_the_measured_rate(self):
        surface = load_surface()
        self.assertEqual(surface.STALL_WINDOW2_FILTER, 'S0x0140')
        self.assertEqual(surface.STALL_WINDOW2_EVENTS, 126470 * 60)
        # the composed window-2 value is a valid boot-arg fragment the same validator accepts
        value, why = surface.stall_boot_args('keepsyms=1', events=surface.STALL_WINDOW2_EVENTS,
                                          filter_desc=surface.STALL_WINDOW2_FILTER)
        self.assertIsNone(why)
        self.assertIn('trace=7588200', value)
        self.assertIn('trace_typefilter=S0x0140', value)


if __name__ == '__main__':
    unittest.main()
