#!/usr/bin/env python3
"""Host tests of the production SYSTEM-job install/cleanup guard (#703)."""
import hashlib
import importlib.util
import os
import pathlib
import plistlib
import signal
import subprocess
import tempfile
import unittest

TOOL = pathlib.Path(__file__).resolve().parents[1] / 'keyboard-observe.py'
spec = importlib.util.spec_from_file_location('keyboard_observe', TOOL)
module = importlib.util.module_from_spec(spec)
spec.loader.exec_module(module)


class WindowCleanupTests(unittest.TestCase):
    def run_window(self, mode, *, bad_hash=False, collision=False):
        with tempfile.TemporaryDirectory() as tmp:
            root = pathlib.Path(tmp)
            stage = root / 'stage'
            runtime = root / 'runtime'
            launchd = root / 'launchd'
            for p in (stage, runtime, launchd):
                p.mkdir()
            helper = stage / 'bigsurf-keyboard-observe'
            helper.write_bytes(b'host test helper input\n')
            digest = '0' * 64 if bad_hash else hashlib.sha256(helper.read_bytes()).hexdigest()
            history = root / 'launch-history'
            fake = root / 'launchctl'
            fake.write_text('''#!/usr/bin/python3
import os, pathlib, plistlib, sys
mode = os.environ['MODE']
with open(os.environ['HISTORY'], 'a') as f: f.write(' '.join(sys.argv[1:]) + '\\n')
if sys.argv[1] == 'print': sys.exit(0 if mode == 'collision' else 1)
if sys.argv[1] == 'bootstrap':
    if mode == 'bootstrap-failure': sys.exit(1)
    p = plistlib.load(open(sys.argv[3], 'rb'))
    assert p['UserName'] == 'root' and p['RunAtLoad']
    assert p['ProgramArguments'][1:] == ['wired', '100', '101', '1000']
    assert p['ProgramArguments'][0].endswith('/bigsurf-keyboard-observe')
    status = {'success':'ready \\nevent=observed-release ', 'no-access':'no-access ', 'helper-error':'incomplete ', 'ready-timeout':'ready '}.get(mode)
    if status: pathlib.Path(p['StandardOutPath']).write_text('event=' + status + '\\n')
sys.exit(0)
''')
            fake.chmod(0o700)
            identity = root / 'id'
            identity.write_text('#!/bin/sh\nprintf "0\\n"\n')
            identity.chmod(0o700)
            log = root / 'log'
            log.write_text('#!/bin/sh\nexit 0\n')
            log.chmod(0o700)
            sleep = root / 'sleep'
            sleep.write_text('#!/bin/sh\nif [ "$MODE" = interrupted ]; then kill -TERM "$PPID"; fi\nexit 0\n')
            sleep.chmod(0o700)
            label = 'org.bigsurf.keyboard-observe.host-test'
            other = launchd / 'unrelated.plist'
            other.write_text('keep')
            if collision:
                (runtime / label).mkdir()
                (runtime / label / 'keep').write_text('keep')
            script = module.window_script(label, str(stage), digest, 'wired', 100, 101, 1000,
                                          _commands=dict(launchctl=str(fake), identity=str(identity),
                                                         log=str(log), sleep=str(sleep)),
                                          _runtime_root=str(runtime), _launchd_root=str(launchd), _ticks=2)
            script_path = root / 'window.sh'
            script_path.write_text(script)
            env = dict(os.environ, MODE=mode, HISTORY=str(history))
            result = subprocess.run(['/bin/sh', str(script_path)], env=env, capture_output=True, text=True, timeout=10)
            actions = history.read_text() if history.exists() else ''
            self.assertEqual(other.read_text(), 'keep')
            self.assertTrue(helper.exists())
            if collision or mode == 'collision':
                self.assertNotIn('bootout', actions)
                self.assertNotIn('bootstrap', actions)
                if collision:
                    self.assertEqual((runtime / label / 'keep').read_text(), 'keep')
            else:
                self.assertIn('bootout system/' + label, actions)
                self.assertFalse((launchd / (label + '.plist')).exists())
                self.assertFalse((runtime / label).exists())
                self.assertTrue((stage / 'tccd-missing.txt').exists())
            return result, actions

    def test_success(self):
        result, actions = self.run_window('success')
        self.assertEqual(result.returncode, 0, result.stderr)
        self.assertIn('bootstrap system', actions)

    def test_no_access(self):
        result, _ = self.run_window('no-access')
        self.assertEqual(result.returncode, 2)

    def test_helper_error(self):
        result, _ = self.run_window('helper-error')
        self.assertEqual(result.returncode, 2)

    def test_bootstrap_failure(self):
        result, _ = self.run_window('bootstrap-failure')
        self.assertEqual(result.returncode, 70)

    def test_ready_then_timeout(self):
        result, _ = self.run_window('ready-timeout')
        self.assertEqual(result.returncode, 2)

    def test_missing_helper_terminal_marker(self):
        result, _ = self.run_window('crash')
        self.assertEqual(result.returncode, 2)

    def test_signal_cleanup(self):
        result, _ = self.run_window('interrupted')
        self.assertEqual(result.returncode, 130)

    def test_pin_failure_never_bootstraps(self):
        result, actions = self.run_window('success', bad_hash=True)
        self.assertEqual(result.returncode, 65)
        self.assertNotIn('bootstrap system', actions)

    def test_existing_runtime_not_adopted(self):
        result, _ = self.run_window('success', collision=True)
        self.assertEqual(result.returncode, 73)

    def test_existing_job_not_adopted(self):
        result, _ = self.run_window('collision')
        self.assertEqual(result.returncode, 73)


if __name__ == '__main__':
    unittest.main()
