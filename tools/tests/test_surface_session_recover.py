#!/usr/bin/env python3
"""session-recover boots out gui/501 only in the #115 hung state (tools/surface.py).

The readings are sanitized excerpts of captured session logs.
"""
import contextlib
import importlib.util
import io
from pathlib import Path
import subprocess
from unittest import mock
import unittest

ROOT = Path(__file__).resolve().parents[2]


def load_surface():
    spec = importlib.util.spec_from_file_location('surface_under_test', ROOT / 'tools/surface.py')
    module = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(module)
    return module


HUNG = '''Fri Nov 13 13:44:39 UTC 2026
== gui501
gui/501 = {
\ttype = login
\thandle = 100001
\tactive count = 430
\tservice count = 429
\tactive service count = 195
\tcreator = loginwindow[217]
\tcreator euid = 0
\tsession = Aqua
== procs
  579     1 owner            Fri Nov 13 05:14:29 2026     /System/Library/CoreServices/Dock.app/Contents/MacOS/Dock
  582     1 owner            Fri Nov 13 05:14:29 2026     /System/Library/CoreServices/Finder.app/Contents/MacOS/Finder
 2685     1 owner            Fri Nov 13 05:40:31 2026     /System/Library/CoreServices/loginwindow.app/Contents/MacOS/loginwindow
 2689     1 _windowserver    Fri Nov 13 05:40:31 2026     /System/Library/PrivateFrameworks/SkyLight.framework/Resources/WindowServer
== console
owner
\t\t<key>kCGSSessionOnConsoleKey</key>
\t\t<true/>
--
\t\t<key>kCGSSessionUserNameKey</key>
\t\t<string>owner</string>
\t\t<key>kCGSessionLoginDoneKey</key>
\t\t<true/>
--
\t\t<key>kSCSecuritySessionID</key>
\t\t<integer>100292</integer>
'''

HEALTHY = '''Fri Nov 13 13:46:46 UTC 2026
== gui501
gui/501 = {
\ttype = login
\thandle = 100292
\tactive count = 431
\tcreator = loginwindow[2685]
\tcreator euid = 0
\tsession = Aqua
== procs
 2685 owner            Fri Nov 13 05:40:31 2026     /System/Library/CoreServices/loginwindow.app/Contents/MacOS/loginwindow
 2689 _windowserver    Fri Nov 13 05:40:31 2026     /System/Library/PrivateFrameworks/SkyLight.framework/Resources/WindowServer
 3103 owner            Fri Nov 13 05:46:38 2026     /System/Library/CoreServices/Dock.app/Contents/MacOS/Dock
== console
owner
\t\t<key>kCGSSessionOnConsoleKey</key>
\t\t<true/>
\t\t<key>kCGSessionLoginDoneKey</key>
\t\t<true/>
'''

PENDING = ('== launchd\n2026-11-11 05:01:16.132 Df launchd[1:7497] [loginwindow/2685:] '
           'Active GUI session already exists for user, pending request.\n')


class SessionState(unittest.TestCase):
    def setUp(self):
        surface = load_surface()
        self.state = lambda text, uid=501: surface.session_state(surface.session_readings(text, uid))[0]

    def test_the_hung_login_is_hung(self):
        self.assertEqual(self.state(HUNG), 'hung')

    def test_the_recovered_desktop_is_healthy(self):
        self.assertEqual(self.state(HEALTHY), 'healthy')

    def test_a_healthy_session_stays_healthy_whatever_launchd_logged(self):
        self.assertEqual(self.state(HEALTHY + PENDING), 'healthy')

    def test_the_launchd_pending_line_alone_confirms_a_stale_domain(self):
        no_console_id = HUNG.split('--\n\t\t<key>kSCSecuritySessionID')[0]
        self.assertEqual(self.state(no_console_id), 'unclear')
        self.assertEqual(self.state(no_console_id + PENDING), 'hung')

    def test_a_pending_line_from_a_loginwindow_that_is_gone_does_not_count(self):
        no_console_id = HUNG.split('--\n\t\t<key>kSCSecuritySessionID')[0]
        self.assertEqual(self.state(no_console_id + PENDING.replace('2685', '2067')), 'unclear')

    def test_the_console_on_the_domains_session_is_not_hung(self):
        self.assertEqual(self.state(HUNG.replace('<integer>100292<', '<integer>100001<')), 'unclear')

    def test_no_domain_or_no_loginwindow_is_left_alone(self):
        self.assertEqual(self.state(HUNG.replace('gui/501 = {', 'Could not find domain for user gui: 501')), 'unclear')
        self.assertEqual(self.state(HUNG.replace('/MacOS/loginwindow', '/MacOS/loginwindoW')), 'unclear')

    def test_the_domain_is_the_console_users_not_a_fixed_501(self):
        for_502 = lambda text: text.replace('gui501', 'gui502').replace('gui/501', 'gui/502')
        self.assertEqual(self.state(for_502(HUNG), 502), 'hung')
        self.assertEqual(self.state(for_502(HUNG), 501), 'unclear')   # no gui/501 domain in the capture


class Recover(unittest.TestCase):
    """session_recover asks the Surface `id -u` (the login user, over ssh) and works on that user's gui domain."""

    def run_recover(self, uid, readings):
        surface = load_surface()
        calls = []
        reads = iter(readings)

        def fake_ssh(command, data=None, timeout=300):
            calls.append(command)
            if command == 'id -u':
                return subprocess.CompletedProcess(command, 0, f'{uid}\n'.encode(), b'')
            if 'launchctl bootout' in command and 'sh -c' not in command:
                return subprocess.CompletedProcess(command, 0, b'', b'')
            return subprocess.CompletedProcess(command, 0, next(reads).encode(), b'')
        surface.ssh_run = fake_ssh
        surface.access = lambda: {'sudo_password': 'x'}
        out = io.StringIO()
        with mock.patch.object(surface.time, 'sleep'), contextlib.redirect_stdout(out):
            surface.session_recover(timeout=5)
        return calls, out.getvalue()

    def test_a_hung_login_of_uid_502_is_booted_out_as_gui_502(self):
        for_502 = lambda text: text.replace('gui501', 'gui502').replace('gui/501', 'gui/502')
        calls, out = self.run_recover('502', [for_502(HUNG), for_502(HEALTHY)])
        self.assertEqual(calls[0], 'id -u')
        self.assertIn("sudo -S -p '' launchctl bootout gui/502", calls)
        self.assertNotIn('501', ' '.join(calls[1:]))
        self.assertIn('new session for 502 came up', out)

    def test_a_healthy_session_is_not_booted_out(self):
        calls, out = self.run_recover('501', [HEALTHY])
        self.assertFalse([c for c in calls if 'launchctl bootout' in c and 'sh -c' not in c])
        self.assertIn('no bootout', out)

    def test_an_answer_that_is_not_a_login_uid_is_refused(self):
        surface = load_surface()
        for bad in ('', 'root', '0'):
            surface.ssh_run = lambda command, data=None, timeout=300, bad=bad: subprocess.CompletedProcess(
                command, 0, f'{bad}\n'.encode(), b'')
            surface.access = lambda: {'sudo_password': 'x'}
            with self.assertRaises(SystemExit):
                surface.session_recover(timeout=1)


if __name__ == '__main__':
    unittest.main()
