#!/usr/bin/env python3
"""Repo R1 (#827), Platform ID4 (#902): tools/build-efi.py takes the identity and its model from one file.

A fresh clone has no private/smbios.plist; without the flag the build stops before it unpacks anything, and the
flag is refused where an identity exists or without --model (there is no default model). The model is the identity
file's SystemProductName; --identity names another file, --model only checks it. A laptop model gets the #903 FADT
patch from configure(). --help prints help instead of naming an output. unpack is a double that stops the build."""
import contextlib
import importlib.util
import io
from pathlib import Path
import plistlib
import tempfile
from unittest import mock
import unittest

ROOT = Path(__file__).resolve().parents[2]
SAMPLE = ROOT / 'build/efi-inputs/OpenCore-1.0.8-DEBUG/Docs/Sample.plist'
LAPTOP = {'SystemProductName': 'MacBookPro16,2', 'SystemSerialNumber': 'TESTSERIAL02', 'MLB': 'TESTMLB0000000002',
          'SystemUUID': '00000000-0000-4000-8000-000000000002', 'ROM': bytes([2, 0, 0, 0, 0, 2])}
DESKTOP = dict(LAPTOP, SystemProductName='iMac20,1')


class Unpacked(Exception):
    pass


class Identity(unittest.TestCase):
    def setUp(self):
        self.tmp = tempfile.TemporaryDirectory()
        self.private = Path(self.tmp.name)
        spec = importlib.util.spec_from_file_location('build_efi', ROOT / 'tools/build-efi.py')
        self.e = importlib.util.module_from_spec(spec)
        spec.loader.exec_module(self.e)
        self.e.PRIVATE = str(self.private)
        self.e.SMBIOS = str(self.private / 'smbios.plist')
        self.unpacked = []
        self.e.unpack = lambda: self.unpacked.append(1) or self.fail('unpacked')

    def write(self, name, identity):
        path = self.private / name
        path.write_bytes(plistlib.dumps(identity))
        return path

    def until_unpack(self, argv):
        """stdout of a build that gets as far as unpacking (the double raises there)."""
        def unpack():
            self.unpacked.append(1)
            raise Unpacked
        self.e.unpack = unpack
        out = io.StringIO()
        with self.assertRaises(Unpacked), contextlib.redirect_stdout(out):
            self.e.main(argv)
        return out.getvalue()

    def tearDown(self):
        self.tmp.cleanup()

    def exit_message(self, argv):
        with self.assertRaises(SystemExit) as caught, contextlib.redirect_stdout(io.StringIO()), \
                contextlib.redirect_stderr(io.StringIO()):
            self.e.main(argv)
        return caught.exception.code

    def test_no_identity_and_no_flag_stops_before_unpacking(self):
        self.assertIn('smbios.plist is missing', self.exit_message(['efi-test']))
        self.assertEqual(self.unpacked, [])
        self.assertFalse((self.private / 'smbios.plist').exists())

    def test_the_flag_is_refused_where_an_identity_exists(self):
        (self.private / 'smbios.plist').write_bytes(b'')
        self.assertIn('only mints one where there is none', self.exit_message(['--new-identity', 'efi-test']))
        self.assertEqual(self.unpacked, [])

    def test_new_identity_needs_a_model(self):
        self.assertEqual(self.exit_message(['--new-identity', 'efi-test']), 2)
        self.assertEqual(self.unpacked, [])
        self.assertFalse((self.private / 'smbios.plist').exists())

    def test_the_model_is_the_identity_files(self):
        self.write('smbios.plist', LAPTOP)
        out = self.until_unpack(['efi-test'])
        self.assertIn('identity: MacBookPro16,2 from', out)
        self.assertIn('FADT profile 8 -> 2 (laptop model)', out)
        self.write('smbios.plist', DESKTOP)
        self.assertIn('identity: iMac20,1 from', self.until_unpack(['efi-test']))
        self.assertIn('ACPI.Patch: none', self.until_unpack(['efi-test']))

    def test_model_is_a_check_not_a_default(self):
        self.write('smbios.plist', LAPTOP)
        self.unpacked.clear()
        self.assertIn('is a MacBookPro16,2 identity, not iMac20,1', self.exit_message(['--model', 'iMac20,1', 'efi-test']))
        self.assertEqual(self.unpacked, [])
        self.assertIn('identity: MacBookPro16,2', self.until_unpack(['--model', 'MacBookPro16,2', 'efi-test']))

    def test_identity_override_builds_from_another_file(self):
        self.write('smbios.plist', LAPTOP)
        retired = self.write('retired.plist', DESKTOP)
        out = self.until_unpack(['--identity', str(retired), 'efi-test'])
        self.assertIn(f'identity: iMac20,1 from {retired}', out)
        self.assertIn('is missing', self.exit_message(['--identity', str(self.private / 'none.plist'), 'efi-test']))
        self.assertEqual(self.exit_message(['--new-identity', '--identity', str(retired), '--model', 'X', 'efi-test']), 2)

    def test_an_incomplete_identity_is_refused(self):
        self.write('smbios.plist', {k: v for k, v in LAPTOP.items() if k != 'ROM'})
        self.assertIn('lacks ROM', self.exit_message(['efi-test']))
        (self.private / 'smbios.plist').write_bytes(b'not a plist')
        self.assertIn('not a readable identity plist', self.exit_message(['efi-test']))
        self.assertEqual(self.unpacked, [])

    @unittest.skipUnless(SAMPLE.is_file(), 'OpenCore 1.0.8 archive not unpacked in build/efi-inputs')
    def test_a_laptop_identity_file_gets_the_fadt_patch(self):
        for identity, patch in ((LAPTOP, [self.e.pm_profile_patch()]), (DESKTOP, [])):
            config = plistlib.loads(SAMPLE.read_bytes())
            self.e.configure(config, self.e.load_identity(self.write('smbios.plist', identity)))
            self.assertEqual(config['ACPI']['Patch'], patch)
            self.assertEqual(config['PlatformInfo']['Generic']['SystemProductName'], identity['SystemProductName'])

    def test_help_is_help(self):
        self.assertEqual(self.exit_message(['--help']), 0)
        self.assertFalse((self.private / '--help').exists())
        self.assertNotEqual(self.exit_message(['../elsewhere']), 0)


if __name__ == '__main__':
    unittest.main()
