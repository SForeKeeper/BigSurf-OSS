#!/usr/bin/env python3
"""Repo R6 (#832): tools/surface_transport.py. The local transport runs a command the way sshd does, only a clone on
the Surface may select it, and pull, install (tools/bigsurf.py install through tools/surface.py install) and
fallbacks run end to end through it against a temporary device root: a directory ESP, and sudo, kmutil, sysctl and
nvram doubles first on the transport's PATH. ssh is never started."""
import contextlib
import io
import json
import os
from pathlib import Path
import plistlib
import tempfile
from unittest import mock
import unittest

ROOT = Path(__file__).resolve().parents[2]


def load(name, path):
    import importlib.util
    spec = importlib.util.spec_from_file_location(name, path)
    module = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(module)
    return module


T = load('surface_transport_under_test', ROOT / 'tools/surface_transport.py')
TB = load('test_bigsurf_helpers', ROOT / 'tools/tests/test_bigsurf.py')


class Selection(unittest.TestCase):
    def setUp(self):
        p = mock.patch.dict(os.environ)
        p.start()
        self.addCleanup(p.stop)
        os.environ.pop('BIGSURF_TRANSPORT', None)

    def test_local_only_on_the_device(self):
        mac = {'user': 'owner', 'host': 'surface-macos', 'transport': 'local'}
        with self.assertRaisesRegex(T.TransportError, 'only a clone on the Surface'):
            T.transport(mac)
        os.environ['BIGSURF_TRANSPORT'] = 'local'
        with self.assertRaisesRegex(T.TransportError, 'only a clone on the Surface'):
            T.transport({**mac, 'transport': 'ssh'})

    def test_the_access_file_and_the_environment_choose(self):
        device = {'user': 'owner', 'host': 'localhost', 'on_device': True}
        self.assertEqual(T.transport(device).argv('true')[-2:], ['owner@localhost', 'true'])
        self.assertEqual(T.transport({**device, 'transport': 'local'}).kind, 'local')
        os.environ['BIGSURF_TRANSPORT'] = 'ssh'
        self.assertEqual(T.transport({**device, 'transport': 'local'}).kind, 'ssh')
        os.environ['BIGSURF_TRANSPORT'] = 'rsh'
        with self.assertRaisesRegex(T.TransportError, "'rsh' is not one of"):
            T.transport(device)

    def test_another_host_stays_ssh(self):
        device = {'user': 'owner', 'host': 'localhost', 'on_device': True, 'transport': 'local'}
        self.assertEqual(T.transport(device, 'localhost').kind, 'local')
        self.assertEqual(T.transport(device, 'owner@localhost').kind, 'local')
        other = T.transport(device, 'surface-macos-lan')
        self.assertEqual((other.kind, other.target), ('ssh', 'surface-macos-lan'))


class LocalRun(unittest.TestCase):
    def test_a_command_runs_as_sshd_runs_it(self):
        with tempfile.TemporaryDirectory() as home:
            home = os.path.realpath(home)
            local = T.Local(shell='/bin/sh', home=home)
            with mock.patch.dict(os.environ, {'BIGSURF_SECRET': 'x', 'LANG': 'en_US.UTF-8'}):
                r = local.run('pwd; echo "$PATH|$HOME|${BIGSURF_SECRET-unset}|$LANG"; cat; echo err >&2; exit 7',
                              b'stdin bytes\n')
            self.assertEqual(r.returncode, 7)
            self.assertEqual(r.stdout.decode().splitlines(),
                             [home, f'{T.SSHD_PATH}|{home}|unset|en_US.UTF-8', 'stdin bytes'])
            self.assertEqual(r.stderr, b'err\n')
            self.assertEqual(local.run('echo hi', text=True).stdout, 'hi\n')


class DeviceRoot(unittest.TestCase):
    """The clone on the Surface with "transport": "local": surface.py and bigsurf.py reach the device root only
    through Local.run."""

    def setUp(self):
        import subprocess
        self.tmp = tempfile.TemporaryDirectory()
        self.addCleanup(self.tmp.cleanup)
        base = Path(os.path.realpath(self.tmp.name))
        self.root, self.esp, self.dev = base / 'clone', base / 'esp', base / 'device'
        (self.root / 'private').mkdir(parents=True)
        import shutil
        shutil.copytree(ROOT / 'config', self.root / 'config')
        self.b = TB.load('bigsurf_transport', ROOT / 'tools/bigsurf.py')
        self.s = s = TB.load('surface_transport_e2e', ROOT / 'tools/surface.py')
        ok = base / 'ocvalidate'
        ok.write_text('#!/bin/sh\necho "No issues found."\n')
        ok.chmod(0o755)
        s.ROOT, s.ACCESS, s.BASELINE = self.root, self.root / 'private/surface-access.json', self.root / 'private/baseline'
        s.DEPLOYS, s.MOUNT, s.LEASE = self.root / 'private/deploys', str(self.esp), str(base / 'lease.json')
        s.OC_BUILD, s.OCVALIDATE = base / 'no-build', ok
        s.REBOOT_PENDING, s.REBOOT_LOG = self.root / 'private/reboot-pending.json', self.root / 'private/reboots.jsonl'
        s.ACCESS.write_text(json.dumps({'user': 'owner', 'host': 'localhost', 'on_device': True,
                                        'transport': 'local', 'sudo_password': 'pw'}))
        (base / 'lease.json').write_text(json.dumps({'holder': 'lane-r', 'since': 'now'}))
        oc = self.esp / 'EFI/OC'
        TB.write_kext(oc / 'Kexts', 'Lilu.kext', 'as.vit9696.Lilu', '1.7.2', '11111111-1111-1111-1111-111111111111',
                      OSBundleCompatibleVersion='1.2.0')
        (oc / 'OpenCore.efi').write_bytes(b'opencore')
        (self.esp / 'EFI/BOOT').mkdir(parents=True)
        (self.esp / 'EFI/BOOT/BOOTx64.efi').write_bytes(b'boot')
        config = {'ACPI': {}, 'Booter': {}, 'DeviceProperties': {}, 'Misc': {'Boot': {}}, 'NVRAM': {},
                  'PlatformInfo': {'Generic': {'SystemSerialNumber': 'TESTSERIAL01'}}, 'UEFI': {},
                  'Kernel': {'Quirks': {}, 'Add': [
                      {'BundlePath': 'Lilu.kext', 'Enabled': True, 'ExecutablePath': 'Contents/MacOS/Lilu',
                       'PlistPath': 'Contents/Info.plist', 'Arch': 'x86_64', 'Comment': '', 'MinKernel': '',
                       'MaxKernel': ''}]}}
        (oc / 'config.plist').write_bytes(plistlib.dumps(config))
        self.build = self.root / 'build/watchdog-1a2b3c4d-surface'
        TB.write_kext(self.build, 'BigSurfWatchdog.kext', 'org.bigsurf.BigSurfWatchdog', '1.0.0', TB.WATCHDOG_UUID,
                      {'as.vit9696.Lilu': '1.7.2'})
        (self.build / 'bigsurf-build.json').write_text(json.dumps({'component': 'watchdog'}))
        # The device: its boot session and loaded-kext list are files; the doubles read them. sudo -n runs the
        # root helper's mount steps as no-ops; sudo -S takes the password line and runs the rest.
        bin_ = self.dev / 'bin'
        bin_.mkdir(parents=True)
        (self.dev / 'boot').write_text('BOOT-1\n')
        (self.dev / 'loaded').write_text('')
        doubles = {
            'sudo': f'#!/bin/sh\nif [ "$1" = -n ]; then shift; case "$1" in {s.HELPER}) exit 0;; esac; exit 1; fi\n'
                    'if [ "$1" = -S ]; then IFS= read -r P; [ "$P" = pw ] || exit 1; shift; shift; shift; exec "$@"; fi\n'
                    'exit 1\n',
            'kmutil': f'#!/bin/sh\ncat {self.dev}/loaded\n',
            'sysctl': f'#!/bin/sh\ncase "$2" in kern.bootsessionuuid) cat {self.dev}/boot;; kern.boottime) '
                      'echo "{ sec = 1, usec = 0 }";; kern.bootargs) echo keepsyms=1;; *) exit 1;; esac\n',
            'nvram': '#!/bin/sh\nprintf "boot-args\\tkeepsyms=1\\n"\n',
        }
        for name, text in doubles.items():
            (bin_ / name).write_text(text)
            (bin_ / name).chmod(0o755)
        home = base / 'home'
        home.mkdir()
        device_local = lambda: T.Local(home=home, path=f'{bin_}:{T.SSHD_PATH}')
        self.ticks = 0

        def stamp():
            self.ticks += 1
            return f'20261120T11{self.ticks:04d}'

        def no_ssh(*a, **k):
            raise AssertionError('ssh started with the local transport selected')
        patches = [mock.patch.object(self.b, 'ROOT', self.root), mock.patch.object(s, 'stamp', stamp),
                   mock.patch.object(s.surface_transport, 'Local', device_local),
                   mock.patch.object(s.surface_transport.Ssh, 'run', no_ssh),
                   mock.patch.object(s, 'read_boot_check', return_value=(True, 'Boot0080 is on the booted disk')),
                   mock.patch.object(s, 'SurfaceHibernate', TB.QuietHibernate),
                   mock.patch.dict(os.environ)]
        for p in patches:
            p.start()
            self.addCleanup(p.stop)
        os.environ.pop('BIGSURF_TRANSPORT', None)
        self.subprocess = subprocess

    def quiet(self, fn, *args, **kwargs):
        with contextlib.redirect_stdout(io.StringIO()) as out, contextlib.redirect_stderr(io.StringIO()):
            try:
                rc = fn(*args, **kwargs)
            except SystemExit as e:
                rc = e.code
        return rc, out.getvalue()

    def test_pull_install_and_fallbacks_through_the_local_transport(self):
        s, b = self.s, self.b
        self.assertEqual(s.boot_probe(), ['BOOT-1', '{ sec = 1, usec = 0 }'])
        pulled = Path(s.pull_esp(str(self.root / 'private/pull')))
        # macOS tar adds an AppleDouble ._ member for each file of the temporary tree that carries an xattr.
        files = lambda tree: {k: v for k, v in s.tree_hashes(tree).items() if not Path(k).name.startswith('._')}
        self.assertEqual(files(pulled / 'EFI'), files(self.esp / 'EFI'))

        rc, out = self.quiet(b.install, 'watchdog', 'lane-r', b.Device(), s, build_dir=self.build)
        self.assertEqual(rc, 3, out)
        self.assertIn('owner: reboot', out)
        config = plistlib.loads((self.esp / 'EFI/OC/config.plist').read_bytes())
        self.assertEqual([e['BundlePath'] for e in config['Kernel']['Add']],
                         ['Lilu.kext', 'BigSurfWatchdog-1a2b3c4d-surface.kext'])
        self.assertTrue((self.esp / 'EFI/OC-fallback-1/config.plist').is_file())
        self.assertTrue(s.REBOOT_PENDING.exists())

        rc, out = self.quiet(s.fallbacks)
        self.assertIn('fallback 1: BigSurf fallback 1', out)

        # The owner reboots: status reads the new boot and the loaded UUID through the same transport.
        (self.dev / 'boot').write_text('BOOT-2\n')
        (self.dev / 'loaded').write_text(f'  171    0 0xffffff7f8a1b2000 0x9000 0x9000 org.bigsurf.BigSurfWatchdog '
                                         f'(1.0.0) {TB.WATCHDOG_UUID} <8 6 5 3 2 1>\n')
        rc, out = self.quiet(b.status, s)
        self.assertEqual(rc, 0, out)
        self.assertIn(TB.WATCHDOG_UUID, out)


if __name__ == '__main__':
    unittest.main()
