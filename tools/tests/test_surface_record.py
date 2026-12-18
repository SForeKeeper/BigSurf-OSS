"""tools/surface_record.py and its hook in tools/surface.py: the record aced parses, written by the production root
script (run locally with chown stubbed, into a temporary path), from the same fake ESP the fallback tests use.
Nothing contacts the Surface; no sudo runs on the host."""
import contextlib
import importlib.util
import io
import json
import os
from pathlib import Path
import shlex
import subprocess
import sys
import tempfile
import unittest
from unittest import mock

HERE = Path(__file__).resolve().parent
ROOT = HERE.parents[1]
spec = importlib.util.spec_from_file_location('surface_record', ROOT / 'tools/surface_record.py')
R = importlib.util.module_from_spec(spec)
spec.loader.exec_module(R)
sys.path.insert(0, str(HERE))
import test_surface_fallbacks as fallback_fixture  # noqa: E402


def aced_accepts(record):
    """StatusValues.swift Value.record's acceptance rules."""
    ok = (record.get('schema') == 1 and isinstance(record.get('written'), str)
          and isinstance(record.get('installed', {}).get('kit'), str) and isinstance(record.get('fallbacks'), list))
    return ok and all(isinstance(e.get('slot'), int) and 1 <= e['slot'] <= 4 and isinstance(e.get('label'), str)
                      for e in record['fallbacks'])


class Remote:
    """ssh_run double: `test -x ACED` answers from `aced`, the sudo write runs its script locally against `dest`
    (chown stubbed: it needs root); every other command runs through `inner` when given."""

    def __init__(self, tmp, inner=None, aced=True, sudo_rc=0):
        self.tmp, self.inner, self.aced, self.sudo_rc = Path(tmp), inner, aced, sudo_rc
        self.dest = self.tmp / 'Application Support/BigSurf/esp-record.json'
        self.sudo = []
        stub = self.tmp / 'stub-bin'
        stub.mkdir(exist_ok=True)
        (stub / 'chown').write_text('#!/bin/sh\nexit 0\n')
        (stub / 'chown').chmod(0o755)

    def __call__(self, command, data=None, timeout=300):
        if command == f'test -x {shlex.quote(R.ACED)}':
            return subprocess.CompletedProcess(command, 0 if self.aced else 1, b'', b'')
        if command.startswith("sudo -S -p '' /bin/sh -c "):
            self.sudo.append((command, data))
            if self.sudo_rc:
                return subprocess.CompletedProcess(command, self.sudo_rc, b'', b'sudo: 1 incorrect password attempt')
            script = shlex.split(command)[6].replace(shlex.quote(R.RECORD), shlex.quote(str(self.dest)))
            script = script.replace(shlex.quote(R.RECORD.rsplit('/', 1)[0]), shlex.quote(str(self.dest.parent)))
            script = script.replace(shlex.quote(R.RECORD.rsplit('/', 1)[0] + '/.esp-record.json.new'),
                                    shlex.quote(str(self.dest.parent / '.esp-record.json.new')))
            env = {'PATH': f'{self.tmp / "stub-bin"}:/usr/bin:/bin'}
            return subprocess.run(['/bin/sh', '-c', script], capture_output=True, env=env)
        if self.inner:
            return self.inner(command, data, timeout)
        raise AssertionError(f'unexpected remote command {command}')


class RecordTests(unittest.TestCase):
    def setUp(self):
        self.tmp = tempfile.TemporaryDirectory()
        self.addCleanup(self.tmp.cleanup)
        deploy = Path(self.tmp.name) / 'deploys/20261114T120000-kit-7'
        deploy.mkdir(parents=True)
        (deploy / 'kit.json').write_text(json.dumps({'name': 'kit-7'}))
        self.deploy = deploy
        self.slots = {1: {'label': '2026-11-14 11:00 kit-6', 'kit': 'kit-6'}, 2: {}}

    def update(self, remote, password='pw', deploy=True):
        return R.update(remote, lambda: password, lambda: 'sha', lambda: self.slots,
                        lambda sha: self.deploy if deploy else None)

    def test_record_is_written_atomically_and_parses_as_aced_does(self):
        remote = Remote(self.tmp.name)
        line = self.update(remote)
        self.assertIn('kit-7, 2 fallbacks', line)
        record = json.loads(remote.dest.read_text())
        self.assertTrue(aced_accepts(record))
        self.assertEqual(record['installed'], {'kit': 'kit-7', 'record': '20261114T120000-kit-7'})
        self.assertEqual(record['fallbacks'], [{'slot': 1, 'label': '2026-11-14 11:00 kit-6', 'kit': 'kit-6'},
                                               {'slot': 2, 'label': 'unreadable fallback.json', 'kit': None}])
        self.assertFalse((remote.dest.parent / '.esp-record.json.new').exists())
        self.assertEqual(remote.sudo[0][1], b'pw\n')
        self.assertNotIn(b'pw', remote.sudo[0][0].encode())

    def test_config_no_deploy_record_installed_is_still_a_valid_record(self):
        remote = Remote(self.tmp.name)
        self.update(remote, deploy=False)
        record = json.loads(remote.dest.read_text())
        self.assertTrue(aced_accepts(record))
        self.assertIsNone(record['installed']['record'])

    def test_nothing_is_written_without_aced_or_a_password(self):
        remote = Remote(self.tmp.name, aced=False)
        self.assertIn('not installed', self.update(remote))
        remote = Remote(self.tmp.name)
        self.assertIn('no sudo_password', self.update(remote, password=None))
        self.assertEqual(remote.sudo, [])

    def test_failures_return_a_warning_and_never_raise(self):
        self.assertIn('rc 1', self.update(Remote(self.tmp.name, sudo_rc=1)))

        def dead(command, data=None, timeout=300):
            raise SystemExit('surface: remote command failed (255): ssh: connect to host: timed out')
        self.assertIn('warning: esp record not written', self.update(dead))
        self.slots = None   # read_fallbacks returned garbage
        self.assertIn('warning', self.update(Remote(self.tmp.name)))


class HookTests(fallback_fixture.FallbackTests):
    """surface.py writes the record when a read-write mount of the booted ESP ends cleanly."""

    def setUp(self):
        super().setUp()
        self.remote = Remote(self.tmp, inner=self.run_remote)
        access = {'host': 'h', 'user': 'u', 'sudo_password': 'pw', 'esp': {}}
        for p in (mock.patch.object(self.s, 'ssh_run', self.remote),
                  mock.patch.object(self.s, 'access', return_value=access)):
            p.start()
            self.addCleanup(p.stop)

    def test_install_and_rotation_leave_a_record_of_the_new_state(self):
        with contextlib.redirect_stderr(io.StringIO()):
            self.install(self.kit('kit1', ['A.kext']))
            self.install(self.kit('kit2', ['A.kext', 'B.kext'], new=['B.kext']))
        record = json.loads(self.remote.dest.read_text())
        self.assertTrue(aced_accepts(record))
        self.assertEqual(record['installed']['kit'], 'kit2')
        slots = sorted(int(name.rsplit('-', 1)[1]) for name in self.slots())
        self.assertEqual(slots, [1, 2])
        self.assertEqual([(e['slot'], e['kit'], e['label']) for e in record['fallbacks']],
                         [(n, self.slot_meta(n)['kit'], self.slot_meta(n)['label']) for n in slots])

    def test_failed_install_writes_no_record(self):
        def fault(command):
            if 'mv config.plist.incoming config.plist' in command:
                raise SystemExit('surface: copy failed')
        self.fault = fault
        with self.assertRaises(SystemExit), contextlib.redirect_stdout(io.StringIO()):
            self.s.install(self.kit('kit1', ['A.kext']))
        self.assertEqual(self.remote.sudo, [])


# The fallback suite runs on its own; only the hook tests above run here.
for name in [n for n in dir(fallback_fixture.FallbackTests) if n.startswith('test_')]:
    if not hasattr(HookTests, name) or getattr(HookTests, name) is getattr(fallback_fixture.FallbackTests, name):
        setattr(HookTests, name, None)

if __name__ == '__main__':
    unittest.main()
