#!/usr/bin/env python3
"""Repo R1 (#827): tools/surface.py on the Surface itself never reboots.

With "on_device" in the access file, reboot runs the Boot0080 check and records the pending reboot, then exits 3
("owner: reboot") without sending the helper's reboot; wait reads the boot session once: the same boot exits 3 and
keeps the record, a new boot clears it. measured-boot is refused there before it touches anything. Off the device
reboot sends the helper's reboot as before. boot_probe, read_boot_check and issue_reboot are doubles; nothing
contacts a machine."""
import contextlib
import importlib.util
import io
import json
from pathlib import Path
import sys
import tempfile
from unittest import mock
import unittest

ROOT = Path(__file__).resolve().parents[2]


def load_surface():
    spec = importlib.util.spec_from_file_location('surface_on_device', ROOT / 'tools/surface.py')
    module = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(module)
    return module


class OnDevice(unittest.TestCase):
    def setUp(self):
        self.tmp = tempfile.TemporaryDirectory()
        self.dir = Path(self.tmp.name)
        self.s = load_surface()
        self.access = self.dir / 'surface-access.json'
        self.boot = ['BOOT-1', '{ sec = 1, usec = 0 }']
        self.issued = []
        for name, value in (('ACCESS', self.access), ('REBOOT_PENDING', self.dir / 'pending.json'),
                            ('REBOOT_LOG', self.dir / 'reboots.jsonl')):
            patcher = mock.patch.object(self.s, name, value)
            patcher.start()
            self.addCleanup(patcher.stop)
        for name, value in (('boot_probe', lambda timeout=8: list(self.boot)),
                            ('read_boot_check', lambda: (True, 'Boot0080 PciRoot(0x0) is on the booted disk')),
                            ('issue_reboot', lambda: self.issued.append(1) or 'dropped'),
                            ('time', mock.Mock(sleep=lambda s: None, time=lambda: 1000.0,
                                               monotonic=lambda: 0.0, time_ns=lambda: 1))):
            patcher = mock.patch.object(self.s, name, value)
            patcher.start()
            self.addCleanup(patcher.stop)

    def tearDown(self):
        self.tmp.cleanup()

    def write_access(self, on_device):
        self.access.write_text(json.dumps({'user': 'u', 'host': 'localhost' if on_device else 'surface-x',
                                           'sudo_password': 'pw', **({'on_device': True} if on_device else {})}))

    def events(self):
        return [json.loads(line)['event'] for line in self.s.REBOOT_LOG.read_text().splitlines()]

    def exit_code(self, fn, *args):
        out = io.StringIO()
        with contextlib.redirect_stdout(out), self.assertRaises(SystemExit) as caught:
            fn(*args)
        return caught.exception.code, out.getvalue()

    def test_reboot_on_the_device_is_left_to_the_owner_and_resumed_by_wait(self):
        self.write_access(True)
        code, out = self.exit_code(self.s.request_reboot)
        self.assertEqual(code, 3)
        self.assertIn('owner: reboot', out)
        self.assertEqual(self.issued, [])
        pending = json.loads(self.s.REBOOT_PENDING.read_text())
        self.assertEqual((pending['old_boot_uuid'], pending['on_device']), ('BOOT-1', True))
        # Before the owner reboots, wait exits 3 and keeps the record.
        code, out = self.exit_code(self.s.wait, 900)
        self.assertEqual(code, 3)
        self.assertTrue(self.s.REBOOT_PENDING.exists())
        self.boot = ['BOOT-2', '{ sec = 2, usec = 0 }']
        with contextlib.redirect_stdout(io.StringIO()):
            self.s.wait(900)
        self.assertFalse(self.s.REBOOT_PENDING.exists())
        self.assertEqual(self.events(), ['reboot_requested', 'reboot_left_to_owner', 'ssh_ready'])

    def test_a_failed_boot_check_refuses_before_any_record(self):
        self.write_access(True)
        with mock.patch.object(self.s, 'read_boot_check', lambda: (False, 'Boot0080 is missing')), \
                self.assertRaises(SystemExit) as caught:
            self.s.request_reboot()
        self.assertIn('not rebooting', str(caught.exception.code))
        self.assertFalse(self.s.REBOOT_PENDING.exists())

    def test_off_the_device_reboot_is_sent_as_before(self):
        self.write_access(False)
        self.assertEqual(self.s.request_reboot(), 'dropped')
        self.assertEqual(self.issued, [1])
        self.assertNotIn('on_device', json.loads(self.s.REBOOT_PENDING.read_text()))

    def test_measured_boot_is_refused_on_the_device(self):
        self.write_access(True)
        args = self.dir / 'args.txt'
        args.write_text('keepsyms=1\n')
        called = []
        with mock.patch.object(sys, 'argv', ['surface.py', 'measured-boot', '--boot-args-file', str(args), '--tag', 't',
                                             '--out', str(self.dir / 'run')]), \
                mock.patch.object(self.s, 'request_reboot', lambda: called.append(1)), \
                self.assertRaises(SystemExit) as caught:
            self.s.main()
        self.assertIn('measured-boot reboots the Surface', str(caught.exception.code))
        self.assertEqual(called, [])


if __name__ == '__main__':
    unittest.main()
