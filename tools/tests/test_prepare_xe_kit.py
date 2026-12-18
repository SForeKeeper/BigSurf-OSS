"""Tests for tools/prepare-xe-kit.py on synthetic builds, bundles and base kits (no Surface, nothing from refs/)."""

import contextlib
import hashlib
import importlib.util
import io
import json
import os
from pathlib import Path
import plistlib
import struct
import tempfile
import unittest

HERE = Path(__file__).resolve().parent
ROOT = HERE.parents[1]
spec = importlib.util.spec_from_file_location('prepare_xe_kit', ROOT / 'tools/prepare-xe-kit.py')
kit = importlib.util.module_from_spec(spec)
spec.loader.exec_module(kit)

BLOB = bytes(range(256)) * 9 + b'guc-tail'
BLOB_SHA = hashlib.sha256(BLOB).hexdigest()


def info_plist(**changes):
    info = {'CFBundleDevelopmentRegion': 'English', 'CFBundleExecutable': 'BigSurfXe',
            'CFBundleIdentifier': 'org.bigsurf.BigSurfXe', 'CFBundleInfoDictionaryVersion': '6.0',
            'CFBundleName': 'BigSurfXe', 'CFBundlePackageType': 'KEXT', 'CFBundleShortVersionString': '0.1.0',
            'CFBundleVersion': '0.1.0', 'IOKitPersonalities': {'BigSurfXe': dict(kit.PERSONALITY)},
            'OSBundleCompatibleVersion': '0.1.0', 'OSBundleLibraries': dict(kit.LIBRARIES), 'OSBundleRequired': 'Root'}
    info.update(changes)
    return info


def macho(blob=BLOB, table=True, copies=1):
    header = struct.pack('<8I', 0xFEEDFACF, 0x01000007, 3, 11, 0, 0, 0, 0)
    body = b'\0' * 64 + (blob + b'\0' * 16) * copies
    if table:
        body += b'xe/lnl_guc_70.bin\0' + bytes.fromhex(hashlib.sha256(blob).hexdigest())
    return header + body


class Fixture:
    def __init__(self, root):
        self.root = root
        self.build = root / 'build'
        self.bundle = self.build / 'BigSurfXe.kext'
        (self.bundle / 'Contents/MacOS').mkdir(parents=True)
        self.write_bundle()
        (self.build / 'fw/xe').mkdir(parents=True)
        (self.build / 'fw/xe/lnl_guc_70.bin').write_bytes(BLOB)
        self.build_json = {'pass': True, 'failure': None, 'candidate_complete': True, 'candidate_only': True,
                           'hardware_qualified': False, 'installation_performed': False,
                           'provisional_info_plist': False, 'input_digest': 'ab' * 32,
                           'verdicts': [{'check': 'T-BUNDLE', 'pass': True,
                                         'details': {'binary_sha256': hashlib.sha256(macho()).hexdigest()}},
                                        {'check': 'T-KPI', 'pass': True},
                                        {'check': 'T-FW', 'pass': True, 'details': {'embedded': [
                                            {'name': 'xe/lnl_guc_70.bin', 'size': len(BLOB),
                                             'table_sha256': BLOB_SHA, 'embedded_sha256': BLOB_SHA}]}}],
                           'artifacts': {'bundle': str(self.bundle)}}
        self.save_build()
        self.lock = root / 'firmware.lock'
        self.lock.write_text('name\tref\tcommit\tpath\tsize\tsha256\tversion\tlicense\n'
                             f'xe/lnl_guc_70.bin\tlinux-firmware\tabc\txe/lnl_guc_70.bin\t{len(BLOB)}\t{BLOB_SHA}\t70\tL\n')
        self.base = root / 'base'
        (self.base / 'Kexts/Other-001.kext/Contents').mkdir(parents=True)
        (self.base / 'Kexts/Other-001.kext/Contents/Info.plist').write_bytes(
            plistlib.dumps({'CFBundleIdentifier': 'org.bigsurf.Other'}))
        (self.base / 'kit.json').write_text(json.dumps({'name': 'base-001', 'holder': 'B', 'risk': 'attended',
                                                         'description': 'base'}))
        self.config = {'Kernel': {'Add': [{'BundlePath': 'Other-001.kext', 'Enabled': True}], 'Quirks': {}},
                       'NVRAM': {'Add': {'7C436110-AB2A-4BBB-A880-FE41995C9F82': {'boot-args': 'keepsyms=1'}}},
                       'Misc': {'Boot': {'Timeout': 0}}}
        (self.base / 'config.plist').write_bytes(plistlib.dumps(self.config))
        self.validator = root / 'ocvalidate'
        self.validator.write_text('#!/bin/sh\necho "No issues found."\nexit 0\n')
        os.chmod(self.validator, 0o755)

    def write_bundle(self, info=None, binary=None):
        (self.bundle / 'Contents/Info.plist').write_bytes(plistlib.dumps(info or info_plist()))
        (self.bundle / 'Contents/MacOS/BigSurfXe').write_bytes(macho() if binary is None else binary)

    def save_build(self):
        (self.build / 'build.json').write_text(json.dumps(self.build_json))

    def prepare(self, output='out', **kw):
        args = dict(validator=self.validator, lock=self.lock)
        args.update(kw)
        return kit.prepare(self.build, self.base, 'xe-d1-200', '200', self.root / output, **args)


class PrepareTests(unittest.TestCase):
    def setUp(self):
        self.tmp = tempfile.TemporaryDirectory()
        self.f = Fixture(Path(self.tmp.name))

    def tearDown(self):
        self.tmp.cleanup()

    def refused(self, fragment, **kw):
        with self.assertRaises(kit.KitError) as caught:
            self.f.prepare(**kw)
        self.assertIn(fragment, str(caught.exception))
        self.assertFalse((self.f.root / 'out').exists())

    def test_kit_layout_and_manifest(self):
        manifest = self.f.prepare()
        out = self.f.root / 'out'
        config = plistlib.loads((out / 'kit/config.plist').read_bytes())
        self.assertEqual(config['Kernel']['Add'][:-1], self.f.config['Kernel']['Add'])
        entry = config['Kernel']['Add'][-1]
        self.assertEqual((entry['BundlePath'], entry['ExecutablePath'], entry['Enabled']),
                         ('BigSurfXe-200.kext', 'Contents/MacOS/BigSurfXe', True))
        self.assertEqual({k: v for k, v in config.items() if k != 'Kernel'},
                         {k: v for k, v in self.f.config.items() if k != 'Kernel'})
        self.assertEqual((out / 'uninstall-kit/config.plist').read_bytes(), (self.f.base / 'config.plist').read_bytes())
        meta = json.loads((out / 'kit/kit.json').read_text())
        self.assertEqual((meta['holder'], meta['risk']), ('D', 'attended'))
        self.assertEqual(json.loads((out / 'uninstall-kit/kit.json').read_text())['holder'], 'D')
        self.assertEqual(manifest['changed_files'], ['config.plist', 'kit.json'])
        self.assertEqual(manifest['added_files'], ['Kexts/BigSurfXe-200.kext/Contents/Info.plist',
                                                   'Kexts/BigSurfXe-200.kext/Contents/MacOS/BigSurfXe'])
        self.assertEqual(manifest['boot_args']['config_value'], 'keepsyms=1')
        self.assertFalse(manifest['hardware_qualified'])
        on_disk = json.loads((out / 'manifest.json').read_text())
        self.assertEqual(on_disk['kit_files'], kit.tree_hashes(out, skip=('manifest.json',)))
        fw = next(c for c in manifest['checks'] if c['check'] == 'XK-FW-EMBEDDED')
        self.assertTrue(fw['details'][0]['binary_audited'])
        self.assertEqual(fw['details'][0]['source'], 'build.json T-FW')
        self.assertEqual(manifest['build']['binary_sha256'], hashlib.sha256(macho()).hexdigest())
        self.assertEqual(manifest['staged_config_sha256'],
                         hashlib.sha256((out / 'kit/config.plist').read_bytes()).hexdigest())

    def test_firmware_override_source(self):
        blob = self.f.root / 'blob.bin'
        blob.write_bytes(BLOB)
        manifest = self.f.prepare(firmware_blob=blob)
        fw = next(c for c in manifest['checks'] if c['check'] == 'XK-FW-EMBEDDED')
        self.assertTrue(fw['details'][0]['source'].startswith('--firmware-blob'))

    def test_firmware_from_build_record(self):
        # F-18: the T-FW audit read the executable's firmware table; the kit takes its record and binds it to the
        # shipped executable through T-BUNDLE binary_sha256 instead of scanning the Mach-O for the blob.
        self.f.write_bundle(binary=macho(blob=b'something else entirely' * 40))
        self.refused('differs from the one build-xe audited')
        self.f.write_bundle()
        fw = self.f.build_json['verdicts'][2]
        entry = fw['details']['embedded'][0]
        for key, bad in (('size', len(BLOB) - 1), ('embedded_sha256', '00' * 32), ('table_sha256', '00' * 32),
                         ('name', 'xe/other.bin')):
            with self.subTest(key=key):
                fw['details']['embedded'][0] = dict(entry, **{key: bad})
                self.f.save_build()
                self.refused('does not record this blob')
        fw['details']['embedded'][0] = entry
        del self.f.build_json['verdicts'][0]['details']['binary_sha256']
        self.f.save_build()
        self.refused('differs from the one build-xe audited')

    def test_firmware_blob_must_match_lock(self):
        blob = self.f.root / 'blob.bin'
        blob.write_bytes(BLOB[:-1] + b'X')
        self.refused('--firmware-blob matches no lock row', firmware_blob=blob)

    def test_build_record(self):
        self.f.build_json['verdicts'][1]['pass'] = False
        self.f.save_build()
        self.refused('XK-BUILD-VERDICTS')
        self.f.build_json['verdicts'][1]['pass'] = True
        self.f.build_json['hardware_qualified'] = True
        self.f.save_build()
        self.refused('XK-BUILD-CANDIDATE')
        self.f.build_json['hardware_qualified'] = False
        self.f.build_json['pass'] = False
        self.f.save_build()
        self.refused('XK-BUILD-PASS')

    def test_bundle_identity(self):
        self.f.write_bundle(info=info_plist(CFBundleIdentifier='org.bigsurf.Xe'))
        self.refused('XK-BUNDLE-PLIST')
        personality = dict(kit.PERSONALITY, IOPCIMatch='0x64a08086')
        self.f.write_bundle(info=info_plist(IOKitPersonalities={'BigSurfXe': personality}))
        self.refused('IOPCIMatch')
        self.f.write_bundle(info=info_plist(OSBundleLibraries=dict(kit.LIBRARIES, **{'as.vit9696.Lilu': '1.7.2'})))
        self.refused('OSBundleLibraries')

    def test_macho_and_extra_files(self):
        self.f.write_bundle(binary=b'\xca\xfe\xba\xbe' + macho()[4:])
        self.refused('XK-MACHO')
        self.f.write_bundle()
        (self.f.bundle / 'Contents/extra.txt').write_text('x')
        self.refused('XK-BUNDLE-FILES')

    def test_base_already_has_bigsurfxe(self):
        self.f.config['Kernel']['Add'].append({'BundlePath': 'BigSurfXe-100.kext', 'Enabled': False})
        (self.f.base / 'config.plist').write_bytes(plistlib.dumps(self.f.config))
        self.refused('already has BigSurfXe-100.kext')

    def test_arguments_and_output(self):
        with self.assertRaisesRegex(kit.KitError, 'serial'):
            kit.prepare(self.f.build, self.f.base, 'xe', '20', self.f.root / 'o', validator=self.f.validator,
                        lock=self.f.lock)
        with self.assertRaisesRegex(kit.KitError, 'name'):
            kit.prepare(self.f.build, self.f.base, '../x', '200', self.f.root / 'o', validator=self.f.validator,
                        lock=self.f.lock)
        (self.f.root / 'out').mkdir()
        with self.assertRaisesRegex(kit.KitError, 'must not exist'):
            self.f.prepare()
        with self.assertRaisesRegex(kit.KitError, 'separate'):
            self.f.prepare(output='base/inside')
        with self.assertRaisesRegex(kit.KitError, 'ocvalidate is mandatory'):
            self.f.prepare(output='o2', validator=self.f.root / 'missing')

    def test_ocvalidate_failure_is_reported(self):
        self.f.validator.write_text('#!/bin/sh\necho "Kernel->Add[1] bad"\nexit 1\n')
        with self.assertRaisesRegex(kit.KitError, 'ocvalidate rejected'):
            self.f.prepare()
        self.assertIn('bad', (self.f.root / 'out/ocvalidate-kit.log').read_text())

    def test_d2_profile(self):
        """--profile d2 needs a d2 build.json with uapi; the kit records the profile (PLAN section 5.9)."""
        self.f.build_json.update(stage_profile='d2', uapi=True, max_stage=6)
        self.f.save_build()
        self.refused('XK-BUILD-PROFILE')                       # a d2 build is not a d1 kit
        manifest = self.f.prepare(profile='d2')
        out = self.f.root / 'out'
        self.assertEqual(manifest['profile'], 'd2')
        self.assertEqual((manifest['build']['stage_profile'], manifest['build']['uapi']), ('d2', True))
        meta = json.loads((out / 'kit/kit.json').read_text())
        self.assertEqual(meta['profile'], 'd2')
        self.assertIn('remote --uapi', meta['description'])
        self.assertEqual(manifest['entry']['Comment'], 'BigSurfXe D2 (xe-d1-200); inert without bigsurfxe=1')
        self.assertEqual(manifest['kext'], 'BigSurfXe-200.kext')   # name and serial scheme unchanged
        check = next(c for c in manifest['checks'] if c['check'] == 'XK-BUILD-PROFILE')
        self.assertTrue(check['pass'])
        self.assertEqual(manifest['boot_args']['required'], ['bigsurfxe=1', 'tlbto_us=0'])   # D1's boot-args

    def test_d2_profile_refusals(self):
        for changes, profile in (({}, 'd2'),                                    # pre-profile build.json = d1
                                 ({'stage_profile': 'd1', 'uapi': False}, 'd2'),
                                 ({'stage_profile': 'd2', 'uapi': False}, 'd2'),
                                 ({'stage_profile': 'd0'}, 'd1')):
            with self.subTest(changes=changes, profile=profile):
                self.f.build_json = {k: v for k, v in self.f.build_json.items()
                                     if k not in ('stage_profile', 'uapi')}
                self.f.build_json.update(changes)
                self.f.save_build()
                self.refused('XK-BUILD-PROFILE', profile=profile)
        with self.assertRaisesRegex(kit.KitError, 'profile'):
            self.f.prepare(profile='d3')
        self.f.build_json = {k: v for k, v in self.f.build_json.items() if k not in ('stage_profile', 'uapi')}
        self.f.save_build()
        self.assertEqual(self.f.prepare()['profile'], 'd1')

    def test_libraries_exclude_iographics(self):
        # PLAN-ADDENDA A-HW1-1: IOGraphicsFamily is not in the Boot KC; no profile declares it
        self.assertNotIn('com.apple.iokit.IOGraphicsFamily', kit.LIBRARIES)
        real = plistlib.loads((ROOT / 'kexts/BigSurfXe/Info.plist').read_bytes())
        self.assertEqual(real['OSBundleLibraries'], kit.LIBRARIES)
        self.assertEqual(real['IOKitPersonalities'], {'BigSurfXe': kit.PERSONALITY})

    def test_cli(self):
        out = io.StringIO()
        with contextlib.redirect_stdout(out):
            code = kit.main(['--build', str(self.f.build / 'build.json'), '--base-kit', str(self.f.base),
                             '--name', 'xe-d1-201', '--serial', '201', '--output', str(self.f.root / 'cli'),
                             '--ocvalidate', str(self.f.validator), '--firmware-lock', str(self.f.lock)])
        self.assertEqual(code, 0)
        self.assertEqual(json.loads(out.getvalue())['kext'], 'BigSurfXe-201.kext')
        self.assertEqual(json.loads(out.getvalue())['profile'], 'd1')
        self.f.build_json.update(stage_profile='d2', uapi=True)
        self.f.save_build()
        out = io.StringIO()
        with contextlib.redirect_stdout(out):
            code = kit.main(['--build', str(self.f.build), '--base-kit', str(self.f.base), '--name', 'xe-d2-202',
                             '--serial', '202', '--output', str(self.f.root / 'cli-d2'), '--profile', 'd2',
                             '--ocvalidate', str(self.f.validator), '--firmware-lock', str(self.f.lock)])
        self.assertEqual((code, json.loads(out.getvalue())['profile']), (0, 'd2'))
        with self.assertRaises(SystemExit):
            kit.main(['--build', str(self.f.build), '--base-kit', str(self.f.base), '--name', 'x',
                      '--serial', '201', '--output', str(self.f.root / 'cli'), '--ocvalidate', str(self.f.validator),
                      '--firmware-lock', str(self.f.lock)])



class BootProfileTests(unittest.TestCase):
    """#102 --boot-profile ram: the combined boot without the tlbto_us=0 requirement; the kit files are the same."""

    def setUp(self):
        self.tmp = tempfile.TemporaryDirectory()
        self.f = Fixture(Path(self.tmp.name))
        self.f.build_json.update(stage_profile='d2', uapi=True, max_stage=6)
        self.f.save_build()

    def tearDown(self):
        self.tmp.cleanup()

    def test_ram_boot_profile(self):
        d1 = self.f.prepare('d1', profile='d2')
        ram = self.f.prepare('ram', profile='d2', boot_profile='ram')
        self.assertEqual((d1['boot_profile'], ram['boot_profile']), ('d1', 'ram'))
        self.assertEqual(d1['boot_args']['required'], ['bigsurfxe=1', 'tlbto_us=0'])
        self.assertNotIn('tlbto_us=0', ram['boot_args']['required'])
        self.assertEqual(ram['boot_args']['required'][:2], ['bigsurfxe=1', 'bigsurf-ram-xe=1'])
        self.assertIn('bigsurf-display=*', ram['boot_args']['forbidden'])
        self.assertIn('--mode ram-early-xe', ram['boot_args']['how'])
        self.assertEqual(ram['staged_config_sha256'], d1['staged_config_sha256'])   # same config and bundle
        self.assertEqual({k: v for k, v in ram['kit_files'].items() if k != 'kit/kit.json'},
                         {k: v for k, v in d1['kit_files'].items() if k != 'kit/kit.json'})
        meta = json.loads((self.f.root / 'ram/kit/kit.json').read_text())
        self.assertEqual(meta['boot_profile'], 'ram')
        self.assertIn('--ram-scanout', meta['description'])
        self.assertNotIn('boot_profile', json.loads((self.f.root / 'd1/kit/kit.json').read_text()))
        with self.assertRaisesRegex(kit.KitError, 'boot profile'):
            self.f.prepare('bad', profile='d2', boot_profile='tlbto')

    def test_cli(self):
        out = io.StringIO()
        with contextlib.redirect_stdout(out):
            code = kit.main(['--build', str(self.f.build), '--base-kit', str(self.f.base), '--name', 'xe-d2-136',
                             '--serial', '136', '--output', str(self.f.root / 'cli'), '--profile', 'd2',
                             '--boot-profile', 'ram', '--ocvalidate', str(self.f.validator),
                             '--firmware-lock', str(self.f.lock)])
        self.assertEqual((code, json.loads(out.getvalue())['boot_profile']), (0, 'ram'))


class DispProfileTests(unittest.TestCase):
    """#47 --profile disp / --boot-profile disp: xe display takes over the internal panel (PLAN-xe-internal 5.1)."""

    def setUp(self):
        self.tmp = tempfile.TemporaryDirectory()
        self.f = Fixture(Path(self.tmp.name))

    def tearDown(self):
        self.tmp.cleanup()

    def build(self, **changes):
        self.f.build_json.update(changes)
        self.f.save_build()

    def test_disp_kit(self):
        self.build(stage_profile='disp', uapi=True, max_stage=6)
        manifest = self.f.prepare('disp', profile='disp', boot_profile='disp')
        self.assertEqual((manifest['profile'], manifest['boot_profile']), ('disp', 'disp'))
        required = manifest['boot_args']['required']
        self.assertEqual(required[-1], 'bigsurf-display=2')
        self.assertIn('bigsurf-ram-xe=1', required)
        self.assertNotIn('bigsurf-xe-display=1', required)
        self.assertNotIn('bigsurf-display=*', manifest['boot_args']['forbidden'])
        self.assertIn('ram-early-fb-xe', manifest['boot_args']['how'])
        meta = json.loads((self.f.root / 'disp/kit/kit.json').read_text())
        self.assertEqual((meta['profile'], meta['boot_profile']), ('disp', 'disp'))
        self.assertIn('hardware prechecks', meta['description'])
        # a disp build on the ram boot is a valid kit too
        self.assertEqual(self.f.prepare('ram', profile='disp', boot_profile='ram')['boot_profile'], 'ram')

    def test_refusals(self):
        self.build(stage_profile='d2', uapi=True, max_stage=6)
        with self.assertRaisesRegex(kit.KitError, 'profile disp'):
            self.f.prepare('bad', profile='d2', boot_profile='disp')
        with self.assertRaisesRegex(kit.KitError, 'XK-BUILD-PROFILE'):
            self.f.prepare('bad2', profile='disp', boot_profile='disp')
        self.build(stage_profile='disp', uapi=False)
        with self.assertRaisesRegex(kit.KitError, 'XK-BUILD-PROFILE'):
            self.f.prepare('bad3', profile='disp', boot_profile='disp')

    def test_cli_default_lock_follows_the_profile(self):
        self.build(stage_profile='disp', uapi=True, max_stage=6)
        seen = []
        real = kit.prepare
        kit.prepare = lambda *a, **k: seen.append(a[6]) or real(*a[:6], self.f.lock, *a[7:], **k)
        try:
            out = io.StringIO()
            with contextlib.redirect_stdout(out):
                code = kit.main(['--build', str(self.f.build), '--base-kit', str(self.f.base), '--name', 'xe-disp-1',
                                 '--serial', '137', '--output', str(self.f.root / 'cli'), '--profile', 'disp',
                                 '--boot-profile', 'disp', '--ocvalidate', str(self.f.validator)])
        finally:
            kit.prepare = real
        self.assertEqual((code, json.loads(out.getvalue())['boot_profile']), (0, 'disp'))
        self.assertEqual(seen, [kit.KEXT / 'firmware-disp/firmware.lock'])


if __name__ == '__main__':
    unittest.main()
