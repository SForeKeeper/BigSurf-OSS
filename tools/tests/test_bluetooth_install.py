#!/usr/bin/env python3
"""Run the production Bluetooth installer transaction under a temporary root."""
import os
from pathlib import Path
import plistlib
import re
import stat
import subprocess
import tempfile
import unittest

ROOT = Path(__file__).resolve().parents[2]
INSTALL = ROOT / 'userspace/BigSurfBluetooth/usb/install/bigsurf-bluetooth-install'
INSTALL_DIR = INSTALL.parent
LABEL = 'org.bigsurf.bluetooth'
SURFACE_ENTITLEMENTS = (ROOT / 'tools/tests/fixtures/surface/'
                        '706-headset-mic-v6-codesign-entitlements.txt')


def legacy_store_load_keyboard(text):
    """The pre-helper BTUSBStore load contract: address, type, bonded|stale."""
    match = re.fullmatch(r'([0-9A-Fa-f]{2}(?::[0-9A-Fa-f]{2}){5}) (public|random) (bonded|stale)\n', text)
    if not match:
        return None
    return {'valid': True, 'type': match.group(2), 'stale': match.group(3) == 'stale'}


class BluetoothInstallTests(unittest.TestCase):
    def setUp(self):
        self.temporary = tempfile.TemporaryDirectory()
        self.base = Path(self.temporary.name)
        self.prefix = self.base / 'root'
        self.commands = self.base / 'commands'
        self.commands.mkdir()
        self.state = self.base / 'launch-state'
        self.log = self.base / 'launch-log'
        self.state.write_text('loaded\n')
        launchctl = self.commands / 'launchctl'
        launchctl.write_text(
            '#!/bin/sh\n'
            'printf "%s\\n" "$*" >> "$BIGSURF_TEST_LAUNCH_LOG"\n'
            'case "$1" in\n'
            'print) grep -q loaded "$BIGSURF_TEST_LAUNCH_STATE";;\n'
            'bootout) printf "unloaded\\n" > "$BIGSURF_TEST_LAUNCH_STATE";;\n'
            'bootstrap) printf "loaded\\n" > "$BIGSURF_TEST_LAUNCH_STATE";;\n'
            '*) exit 2;;\n'
            'esac\n')
        launchctl.chmod(0o755)
        for name in ('pkill', 'pgrep'):
            path = self.commands / name
            path.write_text('#!/bin/sh\nexit 1\n')
            path.chmod(0o755)
        codesign = self.commands / 'codesign'
        codesign.write_text(
            '#!/bin/sh\n'
            'case "$1" in\n'
            '--verify) [ "${BIGSURF_TEST_CODESIGN_VERIFY-0}" = 0 ];;\n'
            '-dvv) printf "Identifier=%s\\n" "${BIGSURF_TEST_CODESIGN_IDENTIFIER-}" >&2;;\n'
            '-d)\n'
            '  case " $* " in\n'
            '  *" --xml "*)\n'
            '    [ "${BIGSURF_TEST_CODESIGN_MODE-xml}" != legacy ] || exit 1\n'
            '    /bin/cat "$BIGSURF_TEST_CODESIGN_ENTITLEMENTS";;\n'
            '  *) /bin/cat "$BIGSURF_TEST_CODESIGN_ENTITLEMENTS" >&2;;\n'
            '  esac;;\n'
            '*) exit 2;;\n'
            'esac\n')
        codesign.chmod(0o755)
        self.entitlements = self.base / 'entitlements.plist'
        self.entitlements.write_bytes(plistlib.dumps({
            'application-identifier': 'com.apple.BluetoothSettings',
            'com.apple.bluetooth.system': True,
        }))
        self.codesign_mode = 'xml'
        self.codesign_identifier = 'com.apple.BluetoothSettings'
        self.build = self.base / 'build'
        self.build.mkdir()
        (self.build / 'bigsurf-btusb').write_bytes(b'new-bridge')
        (self.build / 'bigsurf-flex-connect').write_bytes(b'new-helper')
        self.targets = {
            'bridge': self.prefix / 'Library/Application Support/BigSurf/Bluetooth/bin/bigsurf-btusb',
            'helper': self.prefix / 'Library/Application Support/BigSurf/Bluetooth/bin/bigsurf-flex-connect',
            'wrapper': self.prefix / 'Library/Application Support/BigSurf/Bluetooth/bin/bigsurf-btusb-launch',
            'plist': self.prefix / f'Library/LaunchDaemons/{LABEL}.plist',
            'newsyslog': self.prefix / 'etc/newsyslog.d/bigsurf-bluetooth.conf',
            'skip': self.prefix / 'etc/bluetool/SkipBluetoothAutomaticFirmwareUpdate',
            'mark': self.prefix / 'Library/Application Support/BigSurf/Bluetooth/created-bluetool-skip',
            'state': self.prefix / 'Library/Application Support/BigSurf/Bluetooth/state/flex-keyboard',
        }
        self.old = {}
        modes = {'bridge': 0o750, 'helper': 0o751, 'wrapper': 0o752, 'plist': 0o640,
                 'newsyslog': 0o600, 'skip': 0o604, 'mark': 0o605, 'state': 0o600}
        for name, path in self.targets.items():
            path.parent.mkdir(parents=True, exist_ok=True)
            if name == 'state':
                path.parent.chmod(0o700)
            body = (b'C6:55:44:33:22:11 random stale-repair-ready\n'
                    if name == 'state' else f'old-{name}'.encode())
            path.write_bytes(body)
            path.chmod(modes[name])
            self.old[name] = (body, modes[name], path.stat().st_uid, path.stat().st_gid)

    def tearDown(self):
        self.temporary.cleanup()

    def run_installer(self, *arguments, fail_at=None):
        env = dict(os.environ,
                   BIGSURF_BLUETOOTH_INSTALL_PREFIX=str(self.prefix),
                   BIGSURF_TEST_LAUNCH_STATE=str(self.state),
                   BIGSURF_TEST_LAUNCH_LOG=str(self.log),
                   BIGSURF_TEST_CODESIGN_ENTITLEMENTS=str(self.entitlements),
                   BIGSURF_TEST_CODESIGN_MODE=self.codesign_mode,
                   BIGSURF_TEST_CODESIGN_IDENTIFIER=self.codesign_identifier,
                   PATH=f'{self.commands}:/usr/bin:/bin:/usr/sbin:/sbin')
        if fail_at:
            env['BIGSURF_BLUETOOTH_INSTALL_FAIL_AT'] = fail_at
        return subprocess.run([str(INSTALL), *arguments], env=env, text=True,
                              stdout=subprocess.PIPE, stderr=subprocess.PIPE)

    def assert_old_transaction_restored(self):
        for name, path in self.targets.items():
            body, mode, uid, gid = self.old[name]
            self.assertEqual(path.read_bytes(), body, name)
            info = path.stat()
            self.assertEqual(stat.S_IMODE(info.st_mode), mode, name)
            self.assertEqual((info.st_uid, info.st_gid), (uid, gid), name)
        self.assertEqual(self.state.read_text(), 'loaded\n')
        support = self.prefix / 'Library/Application Support/BigSurf'
        self.assertFalse(list(support.glob('.bluetooth-install.*')))

    def seed_keyboard_state(self, body):
        path = self.targets['state']
        path.write_bytes(body)
        path.chmod(0o600)
        info = path.stat()
        self.old['state'] = (body, 0o600, info.st_uid, info.st_gid)

    def test_every_post_bootout_fault_restores_files_metadata_and_old_job(self):
        for step in ('bootout', 'stopped', 'bridge', 'helper', 'state', 'wrapper', 'plist',
                     'newsyslog', 'skip', 'bootstrap'):
            with self.subTest(step=step):
                result = self.run_installer(str(self.build / 'bigsurf-btusb'), fail_at=step)
                self.assertNotEqual(result.returncode, 0, result.stdout + result.stderr)
                self.assertIn(f'injected failure at {step}', result.stderr)
                self.assert_old_transaction_restored()
                self.log.write_text('')

    def test_success_installs_complete_helper_route_and_expected_modes(self):
        result = self.run_installer(str(self.build / 'bigsurf-btusb'))
        self.assertEqual(result.returncode, 0, result.stdout + result.stderr)
        self.assertEqual(self.targets['bridge'].read_bytes(), b'new-bridge')
        self.assertEqual(self.targets['helper'].read_bytes(), b'new-helper')
        self.assertEqual(stat.S_IMODE(self.targets['bridge'].stat().st_mode), 0o755)
        self.assertEqual(stat.S_IMODE(self.targets['helper'].stat().st_mode), 0o755)
        self.assertEqual(stat.S_IMODE(self.targets['wrapper'].stat().st_mode), 0o755)
        self.assertEqual(stat.S_IMODE(self.targets['plist'].stat().st_mode), 0o644)
        arguments = plistlib.loads(self.targets['plist'].read_bytes())['ProgramArguments']
        self.assertNotIn('--flex-raw-auto-connect', arguments)
        self.assertEqual(self.state.read_text(), 'loaded\n')

    def test_genuine_surface_bracket_entitlement_is_accepted(self):
        self.codesign_mode = 'legacy'
        self.entitlements = SURFACE_ENTITLEMENTS
        result = self.run_installer(str(self.build / 'bigsurf-btusb'))
        self.assertEqual(result.returncode, 0, result.stdout + result.stderr)
        self.assertEqual(self.targets['helper'].read_bytes(), b'new-helper')

    def test_xml_entitlement_failures_are_rejected_before_bootout(self):
        cases = {
            'absent': {'application-identifier': 'com.apple.BluetoothSettings'},
            'false': {'com.apple.bluetooth.system': False},
            'string-true': {'com.apple.bluetooth.system': 'true'},
            'unrelated-key': {
                'not.com.apple.bluetooth.system': True,
                'description': 'com.apple.bluetooth.system',
            },
        }
        for name, entitlements in cases.items():
            with self.subTest(name=name):
                self.entitlements.write_bytes(plistlib.dumps(entitlements))
                result = self.run_installer(str(self.build / 'bigsurf-btusb'))
                self.assertNotEqual(result.returncode, 0, result.stdout + result.stderr)
                self.assertIn('lacks com.apple.bluetooth.system', result.stderr)
                self.assert_old_transaction_restored()
                self.assertFalse(self.log.exists())
        self.entitlements.write_text('not a plist\n')
        result = self.run_installer(str(self.build / 'bigsurf-btusb'))
        self.assertNotEqual(result.returncode, 0, result.stdout + result.stderr)
        self.assertIn('lacks com.apple.bluetooth.system', result.stderr)
        self.assert_old_transaction_restored()
        self.assertFalse(self.log.exists())

    def test_legacy_entitlement_failures_are_rejected_before_bootout(self):
        self.codesign_mode = 'legacy'
        cases = {
            'absent': '[Dict]\n\t[Key] unrelated\n\t[Value]\n\t\t[Bool] true\n',
            'false': ('[Dict]\n\t[Key] com.apple.bluetooth.system\n\t[Value]\n'
                      '\t\t[Bool] false\n'),
            'malformed': ('[Dict]\n\t[Key] com.apple.bluetooth.system\n'
                          '\t\t[Bool] true\n'),
            'unrelated-key': ('[Dict]\n\t[Key] unrelated\n\t[Value]\n'
                              '\t\t[String] com.apple.bluetooth.system [Bool] true\n'),
            'nested-key': ('[Dict]\n\t[Key] unrelated\n\t[Value]\n\t[Dict]\n'
                           '\t\t[Key] com.apple.bluetooth.system\n\t\t[Value]\n'
                           '\t\t\t[Bool] true\n'),
        }
        for name, entitlements in cases.items():
            with self.subTest(name=name):
                self.entitlements.write_text(entitlements)
                result = self.run_installer(str(self.build / 'bigsurf-btusb'))
                self.assertNotEqual(result.returncode, 0, result.stdout + result.stderr)
                self.assertIn('lacks com.apple.bluetooth.system', result.stderr)
                self.assert_old_transaction_restored()
                self.assertFalse(self.log.exists())

    def test_wrong_helper_identifier_is_rejected_before_bootout(self):
        self.codesign_identifier = 'org.example.Unrelated'
        result = self.run_installer(str(self.build / 'bigsurf-btusb'))
        self.assertNotEqual(result.returncode, 0, result.stdout + result.stderr)
        self.assertIn('has the wrong signing identity', result.stderr)
        self.assert_old_transaction_restored()
        self.assertFalse(self.log.exists())

    def test_explicit_helperless_downgrade_removes_helper_and_migrates_ready_state(self):
        result = self.run_installer('--without-connect-helper', str(self.build / 'bigsurf-btusb'))
        self.assertEqual(result.returncode, 0, result.stdout + result.stderr)
        self.assertFalse(self.targets['helper'].exists())
        self.assertEqual(self.targets['bridge'].read_bytes(), b'new-bridge')
        self.assertEqual(self.targets['state'].read_text(), 'C6:55:44:33:22:11 random stale\n')
        self.assertEqual(legacy_store_load_keyboard(self.targets['state'].read_text()),
                         {'valid': True, 'type': 'random', 'stale': True})
        self.assertIn('without a connection helper', result.stdout)
        self.assertEqual(self.state.read_text(), 'loaded\n')

    def test_failed_helperless_downgrade_restores_ready_state_and_helper(self):
        result = self.run_installer('--without-connect-helper', str(self.build / 'bigsurf-btusb'),
                                    fail_at='wrapper')
        self.assertNotEqual(result.returncode, 0)
        self.assert_old_transaction_restored()
        self.assertEqual(self.targets['state'].read_text(),
                         'C6:55:44:33:22:11 random stale-repair-ready\n')
        self.assertIsNone(legacy_store_load_keyboard(self.targets['state'].read_text()))

    def test_helperless_downgrade_rejects_invalid_ready_records_before_bootout(self):
        valid = b'C6:55:44:33:22:11 random stale-repair-ready'
        cases = {
            'malformed': valid + b' extra\n',
            'valid-plus-junk': valid + b'\njunk\n',
            'missing-final-newline': valid,
        }
        for name, body in cases.items():
            with self.subTest(name=name):
                self.seed_keyboard_state(body)
                result = self.run_installer('--without-connect-helper',
                                            str(self.build / 'bigsurf-btusb'))
                self.assertNotEqual(result.returncode, 0, result.stdout + result.stderr)
                self.assertIn('has an invalid stale-repair-ready record', result.stderr)
                self.assert_old_transaction_restored()
                self.assertFalse(self.log.exists())

    def test_missing_default_sibling_is_rejected_before_bootout(self):
        (self.build / 'bigsurf-flex-connect').unlink()
        result = self.run_installer(str(self.build / 'bigsurf-btusb'))
        self.assertNotEqual(result.returncode, 0)
        self.assertIn('is not a regular file', result.stderr)
        self.assert_old_transaction_restored()
        self.assertFalse(self.log.exists())


if __name__ == '__main__':
    unittest.main()
