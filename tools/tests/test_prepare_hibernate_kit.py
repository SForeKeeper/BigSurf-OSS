#!/usr/bin/env python3
"""tools/prepare-hibernate-kit.py (#681 H1.1, #436): the config transform, its allowlist and refusals,
and a kit built from a small base kit. ocvalidate is replaced by /usr/bin/true; the HibernationFixup
release zip is the pinned one in downloads/ (the end-to-end test is skipped without it)."""
import copy
import importlib.util
import json
from pathlib import Path
import plistlib
import tempfile
import unittest

ROOT = Path(__file__).resolve().parents[2]


def load():
    spec = importlib.util.spec_from_file_location('prepare_hibernate_kit', ROOT / 'tools/prepare-hibernate-kit.py')
    module = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(module)
    return module


P = load()


def entry(path, enabled=True):
    return {'Arch': 'x86_64', 'BundlePath': path, 'Comment': '', 'Enabled': enabled,
            'ExecutablePath': 'Contents/MacOS/x', 'MaxKernel': '', 'MinKernel': '', 'PlistPath': 'Contents/Info.plist'}


def base_config():
    return {'Kernel': {'Add': [entry('Lilu.kext'), entry('VirtualSMC.kext'), entry('PlatformButtons-030.kext', False),
                               entry('PlatformButtons-046.kext'), entry('BigSurfXe-207.kext')]},
            'Misc': {'Boot': {'HibernateMode': 'None', 'HibernateSkipsPicker': False, 'Timeout': 5}},
            'Booter': {'Quirks': {'AllowRelocationBlock': False, 'DiscardHibernateMap': False}},
            'UEFI': {'Quirks': {'RequestBootVarRouting': True}}}


def buttons_kext(parent, power_key=True):
    bundle = parent / 'PlatformButtons.kext'
    (bundle / 'Contents/MacOS').mkdir(parents=True)
    (bundle / 'Contents/MacOS/PlatformButtons').write_bytes(b'binary')
    info = {'CFBundleIdentifier': P.BUTTONS_BUNDLE, 'IOKitPersonalities': {P.BUTTONS_PERSONALITY: {
        'EnableButtonInput': True, 'EnablePowerKeyInput': power_key}}}
    (bundle / 'Contents/Info.plist').write_bytes(plistlib.dumps(info))
    return bundle


class ConfigTests(unittest.TestCase):
    def test_hibernationfixup_follows_lilu_and_only_the_allowed_keys_change(self):
        base = base_config()
        out = P.hibernate_config(base)
        names = [P.entry_name(e) for e in out['Kernel']['Add']]
        self.assertEqual(names[:2], ['Lilu.kext', 'HibernationFixup.kext'])
        self.assertEqual(out['Misc']['Boot']['HibernateMode'], 'NVRAM')
        self.assertEqual(set(P.config_changes(base, out)), {'Misc.Boot.HibernateMode', 'Kernel.Add added HibernationFixup.kext'})
        self.assertEqual(base, base_config())  # the base is not modified

    def test_the_power_key_replaces_only_the_enabled_buttons_entry(self):
        base = base_config()
        out = P.hibernate_config(base, 'PlatformButtons-pk-1.kext')
        names = [P.entry_name(e) for e in out['Kernel']['Add']]
        self.assertEqual(names, ['Lilu.kext', 'HibernationFixup.kext', 'VirtualSMC.kext', 'PlatformButtons-030.kext',
                                 'PlatformButtons-pk-1.kext', 'BigSurfXe-207.kext'])
        self.assertLessEqual(set(P.config_changes(base, out)), P.allowed_changes('PlatformButtons-pk-1.kext',
                                                                                'PlatformButtons-046.kext'))

    def test_refusals(self):
        cases = []
        c = base_config(); c['Kernel']['Add'].pop(0); cases.append((c, 'Lilu'))
        c = base_config(); c['Kernel']['Add'].append(entry('HibernationFixup.kext', False)); cases.append((c, 'already has'))
        c = base_config(); c['Misc']['Boot']['HibernateMode'] = 'Auto'; cases.append((c, 'already sets'))
        c = base_config(); c['Booter']['Quirks']['AllowRelocationBlock'] = True; cases.append((c, 'AllowRelocationBlock'))
        c = base_config(); c['Booter']['Quirks']['DiscardHibernateMap'] = True; cases.append((c, 'DiscardHibernateMap'))
        c = base_config(); c['UEFI']['Quirks']['RequestBootVarRouting'] = False; cases.append((c, 'RequestBootVarRouting'))
        for config, reason in cases:
            with self.assertRaisesRegex(P.KitError, reason):
                P.hibernate_config(config)
        c = base_config(); c['Kernel']['Add'][3]['Enabled'] = False
        with self.assertRaisesRegex(P.KitError, 'PlatformButtons'):
            P.hibernate_config(c, 'PlatformButtons-pk-1.kext')

    def test_an_unexpected_difference_is_reported(self):
        base = base_config()
        out = P.hibernate_config(base)
        out['Misc']['Boot']['Timeout'] = 0
        self.assertIn('Misc.Boot.Timeout', P.config_changes(base, out))

    def test_hbfxdbg_only_in_a_staging_config(self):
        args = 'keepsyms=1 -v msgbuf=4194304'
        for base_args in (args, args + ' -hbfxdbg', '-hbfxdbg ' + args + ' -hbfxdbg'):
            base = base_config()
            base['NVRAM'] = {'Add': {P.BOOT_ARGS_GUID: {'boot-args': base_args, 'csr-active-config': b'\x00'}}}
            staged = P.hibernate_config(base, staging=True)['NVRAM']['Add'][P.BOOT_ARGS_GUID]
            self.assertEqual(staged['boot-args'].split().count('-hbfxdbg'), 1, base_args)
            self.assertEqual(staged['boot-args'], args + ' -hbfxdbg')
            settled = P.hibernate_config(base)['NVRAM']['Add'][P.BOOT_ARGS_GUID]
            self.assertEqual(settled['boot-args'], args, base_args)
            self.assertEqual(settled['csr-active-config'], b'\x00')
            self.assertLessEqual(set(P.config_changes(base, P.hibernate_config(base, staging=True))),
                                 P.allowed_changes(None, None))
        # A base without boot-args: staging adds the flag alone, settled leaves the key absent.
        self.assertEqual(P.hibernate_config(base_config(), staging=True)['NVRAM']['Add'][P.BOOT_ARGS_GUID],
                         {'boot-args': '-hbfxdbg'})
        self.assertNotIn('NVRAM', P.hibernate_config(base_config()))
        base = base_config(); base['NVRAM'] = {'Add': {P.BOOT_ARGS_GUID: {'boot-args': b'-v'}}}
        with self.assertRaisesRegex(P.KitError, 'not a string'):
            P.hibernate_config(base)


@unittest.skipUnless(P.HBFX_ZIP.exists(), 'HibernationFixup release zip not in downloads/')
class KitTests(unittest.TestCase):
    def setUp(self):
        self.tmp = tempfile.TemporaryDirectory()
        self.dir = Path(self.tmp.name)
        self.base = self.dir / 'base'
        (self.base / 'Kexts/Lilu.kext/Contents').mkdir(parents=True)
        (self.base / 'Kexts/Lilu.kext/Contents/Info.plist').write_bytes(plistlib.dumps({'CFBundleIdentifier': 'lilu'}))
        (self.base / 'config.plist').write_bytes(plistlib.dumps(base_config()))
        (self.base / 'kit.json').write_text(json.dumps({'name': 'kit69', 'holder': 'C', 'risk': 'unattended',
                                                        'description': 'base'}))

    def tearDown(self):
        self.tmp.cleanup()

    def test_kit_with_the_power_key(self):
        kit, _ = P.prepare(self.base, 'kit69-h', self.dir / 'out', buttons_kext(self.dir), validator='/usr/bin/true')
        config = plistlib.loads((kit / 'config.plist').read_bytes())
        enabled = [P.entry_name(e) for e in config['Kernel']['Add'] if e['Enabled']]
        for name in enabled[:2] + [enabled[3]]:
            self.assertTrue((kit / 'Kexts' / name).is_dir(), name)
        self.assertEqual(enabled[1], 'HibernationFixup.kext')
        self.assertTrue(enabled[3].startswith('PlatformButtons-pk-'))
        meta = json.loads((kit / 'kit.json').read_text())
        self.assertEqual((meta['risk'], meta['base_kit']), ('attended', 'kit69'))

    def test_staging_and_settled_kits(self):
        config = base_config()
        config['NVRAM'] = {'Add': {P.BOOT_ARGS_GUID: {'boot-args': 'keepsyms=1 -hbfxdbg -v'}}}
        (self.base / 'config.plist').write_bytes(plistlib.dumps(config))
        for staging, out in ((True, 'staging'), (False, 'settled')):
            kit, _ = P.prepare(self.base, 'kit69-h', self.dir / out, validator='/usr/bin/true', staging=staging)
            args = plistlib.loads((kit / 'config.plist').read_bytes())['NVRAM']['Add'][P.BOOT_ARGS_GUID]['boot-args']
            self.assertEqual(args.split().count('-hbfxdbg'), 1 if staging else 0)
            meta = json.loads((kit / 'kit.json').read_text())
            self.assertEqual(meta['staging'], staging)
            self.assertEqual('bigsurf-s4=1 -hbfxdbg' in meta['boot_args_note'], staging)

    def test_the_base_opencore_goes_into_the_kit(self):
        kit, _ = P.prepare(self.base, 'kit69-h', self.dir / 'plain', validator='/usr/bin/true')
        self.assertFalse((kit / 'OpenCore.efi').exists())
        (self.base / 'OpenCore.efi').write_bytes(b'MZ opencore 676')
        kit, _ = P.prepare(self.base, 'kit69-h', self.dir / 'with-oc', validator='/usr/bin/true')
        self.assertEqual((kit / 'OpenCore.efi').read_bytes(), b'MZ opencore 676')
        manifest = json.loads((self.dir / 'with-oc/manifest.json').read_text())
        self.assertIn('OpenCore.efi', manifest['files'])

    def test_a_buttons_build_without_the_power_key_is_refused(self):
        with self.assertRaisesRegex(P.KitError, 'EnablePowerKeyInput'):
            P.prepare(self.base, 'kit69-h', self.dir / 'out', buttons_kext(self.dir, False), validator='/usr/bin/true')
        self.assertFalse((self.dir / 'out').exists())

    def test_another_hibernationfixup_zip_is_refused(self):
        fake = self.dir / 'HibernationFixup.zip'
        fake.write_bytes(b'PK')
        with self.assertRaisesRegex(P.KitError, 'pinned'):
            P.prepare(self.base, 'kit69-h', self.dir / 'out', hbfx_zip=fake, validator='/usr/bin/true')
        self.assertFalse((self.dir / 'out').exists())


if __name__ == '__main__':
    unittest.main()
