#!/usr/bin/env python3
"""#705: production GUI readiness gate, without network or real sleeps."""
import importlib.util
import json
from pathlib import Path
import shlex
import subprocess
from types import SimpleNamespace
import sys
import tempfile
import unittest
from unittest import mock

ROOT = Path(__file__).resolve().parents[2]


def load_writer():
    spec = importlib.util.spec_from_file_location('launch_writer', ROOT / 'tools/surface-launch-writer.py')
    module = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(module)
    return module


class Clock:
    def __init__(self):
        self.now = 0

    def __call__(self):
        return self.now

    def sleep(self, seconds):
        assert seconds >= 0
        self.now += seconds


class ReadinessTests(unittest.TestCase):
    def setUp(self):
        self.writer = load_writer()
        self.clock = Clock()
        self.calls = []

    def boundary(self, replies):
        replies = iter(replies)

        def run(argv, **kwargs):
            self.calls.append((self.clock(), kwargs['timeout']))
            self.assertEqual(argv, [sys.executable, '-I', str(self.writer.GUI), 'status'])
            self.assertGreater(kwargs['timeout'], 0)
            self.assertLessEqual(kwargs['timeout'], 10)
            reply = next(replies)
            if isinstance(reply, Exception):
                # A timed-out subprocess consumes its allotted budget.
                if isinstance(reply, subprocess.TimeoutExpired):
                    self.clock.sleep(kwargs['timeout'])
                raise reply
            if isinstance(reply, dict):
                return subprocess.CompletedProcess(argv, 0, json.dumps(reply), '')
            return subprocess.CompletedProcess(argv, *reply)
        return mock.patch.object(self.writer.subprocess, 'run', side_effect=run)

    def wait(self, timeout=240):
        return self.writer.wait_for_gui(timeout, clock=self.clock, sleep=self.clock.sleep)

    def test_ready_immediately(self):
        with self.boundary([{'ok': True, 'locked': False}]):
            self.assertIs(self.wait()['locked'], False)
        self.assertEqual(self.clock(), 0)
        self.assertEqual(len(self.calls), 1)

    def test_initially_absent_then_ready(self):
        with self.boundary([(1, '', 'no server'), {'locked': False}]):
            self.assertIs(self.wait()['locked'], False)
        self.assertEqual(self.clock(), 1)

    def test_locked_then_unlocked(self):
        with self.boundary([{'locked': True}, {'locked': False}]):
            self.assertIs(self.wait()['locked'], False)
        self.assertEqual(self.clock(), 1)

    def test_locked_never_authorizes_launch(self):
        with self.boundary([{'locked': True}] * 3):
            with self.assertRaisesRegex(RuntimeError, 'no apps launched.*locked'):
                self.wait(3)
        self.assertEqual(self.clock(), 3)

    def test_absent_timeout(self):
        with self.boundary([(1, '', 'no server')] * 240):
            with self.assertRaisesRegex(RuntimeError, 'within 240 s'):
                self.wait()
        self.assertEqual(self.clock(), 240)
        self.assertEqual(len(self.calls), 240)
        self.assertTrue(all(start + budget <= 240 for start, budget in self.calls))

    def test_transient_transport_and_invalid_status_then_ready(self):
        replies = [subprocess.TimeoutExpired('status', 10), OSError('temporary spawn failure'),
                   (255, '', 'connection closed'), (0, 'not JSON', ''),
                   (0, '[]', ''), {'ok': False, 'locked': False}, {}, {'locked': False}]
        with self.boundary(replies):
            self.assertIs(self.wait()['locked'], False)
        self.assertEqual(len(self.calls), len(replies))

    def test_inflight_status_timeout_is_bounded_by_remaining_budget(self):
        with self.boundary([subprocess.TimeoutExpired('status', 10)] * 2):
            with self.assertRaisesRegex(RuntimeError, 'within 12 s'):
                self.wait(12)
        self.assertEqual(self.clock(), 12)
        self.assertEqual(self.calls, [(0, 10), (11, 1)])

    def test_main_cannot_open_apps_if_gui_never_becomes_ready(self):
        original_wait = self.writer.wait_for_gui
        lease = mock.Mock()
        remote = mock.Mock(side_effect=AssertionError('must not send remote app commands'))
        with tempfile.TemporaryDirectory() as d, self.boundary([(1, '', 'no server')] * 3), \
                mock.patch.object(self.writer.runpy, 'run_path', return_value={
                    'require_lease': lease, 'ssh_run': remote}), \
                mock.patch.object(self.writer, 'wait_for_gui', side_effect=lambda: original_wait(
                    3, clock=self.clock, sleep=self.clock.sleep)), \
                mock.patch.object(sys, 'argv', ['surface-launch-writer.py', '--out', d,
                                               '--boot-uuid', 'NEW-UUID',
                                               '--lease-holder', 'astra5-r19']):
            with self.assertRaisesRegex(RuntimeError, 'no apps launched'):
                self.writer.main()
            lease.assert_called_once_with('astra5-r19')
            remote.assert_not_called()
            self.assertFalse((Path(d) / 'launches.jsonl').exists())


class LaunchDeadlineTests(unittest.TestCase):
    def setUp(self):
        self.writer = load_writer()

    def execute_remote_guard(self, command, uptime):
        # Execute the real remote Perl program, overriding only its clock and
        # system syscall. Never execute /usr/bin/open or contact the Surface.
        argv = shlex.split(command.split('; pid=', 1)[0])
        prefix = ('BEGIN { no warnings "redefine"; '
                  '*Time::HiRes::time = sub { %s }; '
                  '*CORE::GLOBAL::system = sub { print "TEST_OPEN=", join("|", @_), "\\n"; return 0; }; } '
                  % (1000 + uptime))
        argv[3] = prefix + argv[3]
        result = subprocess.run(argv, capture_output=True, text=True, timeout=5)
        self.assertEqual(result.returncode, 0, result.stderr)
        return result.stdout

    def test_exact_deadline_opens_but_remote_after_deadline_does_not(self):
        command = self.writer.open_command('Safari', ['-a', 'Safari'], 1000)
        timely = self.execute_remote_guard(command, 220)
        self.assertRegex(timely, r'launch_mach_s=\d+\.\d{9}')
        self.assertIn('TEST_OPEN=/usr/bin/open|-a|Safari', timely)
        late = self.execute_remote_guard(command, 220.001)
        self.assertIn('skipped=launch-deadline', late)
        self.assertNotIn('TEST_OPEN', late)

    def test_host_after_deadline_sends_no_open(self):
        remote = mock.Mock()
        with self.assertRaises(self.writer.LaunchSkipped):
            self.writer.guarded_open('Safari', ['-a', 'Safari'], 1000, lambda: 1220.001, remote)
        remote.assert_not_called()

    def test_transport_delay_cannot_turn_timely_request_into_late_open(self):
        def delayed(command, timeout):
            self.assertEqual(timeout, 15)
            return self.execute_remote_guard(command, 221)
        with self.assertRaisesRegex(self.writer.LaunchSkipped, 'on Surface'):
            self.writer.guarded_open('Safari', ['-a', 'Safari'], 1000, lambda: 1219, delayed)

    def test_three_apps_cross_deadline_and_quit_at_selected_uptime(self):
        for quit_at in (241, 301):
            with self.subTest(quit_at=quit_at), tempfile.TemporaryDirectory() as d:
                clock = Clock()
                clock.now = 200
                opens, quits = [], []

                def remote(command, timeout):
                    if 'kern.bootsessionuuid' in command:
                        text = 'NEW-UUID\n{ sec = 1000, usec = 0 }\n1200\n'
                    elif 'system "/usr/bin/open"' in command:
                        opens.append((clock(), command))
                        text = '%.3f\nlaunch_mach_s=%.9f\nopen_rc=0\npid=42\n' % (1000 + clock(), clock())
                    else:
                        text = '%.3f\n' % (1000 + clock())
                    return subprocess.CompletedProcess([], 0, text.encode(), b'')

                def gui(*command, **kwargs):
                    if command[0] == 'quit':
                        quits.append(clock())
                    return {'ok': True, 'windows': [{'pid': 42, 'layer': 0, 'onscreen': True}],
                            'tick_before': 200_010_000_000, 'tick_after': 200_020_000_000}

                argv = ['writer', '--out', d, '--boot-uuid', 'NEW-UUID', '--lease-holder', 'test']
                if quit_at != 301:
                    argv += ['--quit-at-uptime', str(quit_at)]
                with mock.patch.object(self.writer.runpy, 'run_path', return_value={
                        'require_lease': mock.Mock(), 'ssh_run': remote}), \
                        mock.patch.object(self.writer, 'wait_for_gui', return_value={'locked': False}), \
                        mock.patch.object(self.writer, 'gui', side_effect=gui), \
                        mock.patch.object(self.writer, 'time', SimpleNamespace(
                            time=lambda: 1000 + clock(), monotonic=clock, sleep=clock.sleep)), \
                        mock.patch.object(sys, 'argv', argv):
                    self.assertEqual(self.writer.main(), 1)  # incomplete app evidence, no retry
                self.assertEqual([up for up, _ in opens], [200, 215])
                self.assertEqual(quits, [quit_at] * 3)
                rows = [json.loads(line) for line in (Path(d) / 'launches.jsonl').read_text().splitlines()]
                self.assertEqual(rows[0]['launch_mach_s'], 200)
                self.assertEqual(rows[0]['window_tick_before'], 200_010_000_000)
                self.assertEqual(rows[0]['window_tick_after'], 200_020_000_000)
                self.assertTrue(rows[2]['skipped'])
                self.assertIsNone(rows[2]['launch_wall'])
                self.assertFalse(rows[2]['window_seen'])


if __name__ == '__main__':
    unittest.main()
