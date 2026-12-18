#!/usr/bin/env python3
"""Repo R3 (#829): tools/prepare-kit.py makes a kit that differs from a pulled ESP only by the new bundle and its
Kernel.Add entry, and refuses what the five older kit scripts refused.

The base is a pulled-ESP fixture made here (EFI/OC with Lilu, VoodooInput and a consumer of it, a disabled entry, an
identity in PlatformInfo); ocvalidate is a double that passes or fails. Nothing contacts a machine."""
import importlib.util
from pathlib import Path
import plistlib
import shutil
import struct
import tempfile
import unittest
import uuid

ROOT = Path(__file__).resolve().parents[2]


def load():
    spec = importlib.util.spec_from_file_location('prepare_kit_under_test', ROOT / 'tools/prepare-kit.py')
    module = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(module)
    return module


def macho(identity, kind=11, cpu=0x01000007):
    command = struct.pack('<II', 0x1b, 24) + uuid.UUID(identity).bytes
    return struct.pack('<8I', 0xfeedfacf, cpu, 3, kind, 1, len(command), 0, 0) + command


def kext(parent, name, identifier, version='1.0.0', libraries=None, identity=None, **extra):
    bundle = parent / name
    executable = name.split('-')[0].removesuffix('.kext')
    (bundle / 'Contents/MacOS').mkdir(parents=True)
    info = {'CFBundleIdentifier': identifier, 'CFBundleExecutable': executable, 'CFBundleVersion': version,
            'OSBundleLibraries': {'com.apple.kpi.libkern': '8.0.0', **(libraries or {})}, **extra}
    (bundle / 'Contents/Info.plist').write_bytes(plistlib.dumps(info))
    (bundle / 'Contents/MacOS' / executable).write_bytes(macho(identity or str(uuid.uuid5(uuid.NAMESPACE_DNS, name))))
    return bundle


def entry(path, enabled=True):
    return {'Arch': 'x86_64', 'BundlePath': path, 'Comment': path, 'Enabled': enabled,
            'ExecutablePath': f'Contents/MacOS/{path.split("-")[0].removesuffix(".kext")}', 'MaxKernel': '',
            'MinKernel': '', 'PlistPath': 'Contents/Info.plist'}


def pulled_esp(root):
    """EFI/ as tools/surface.py pull writes it."""
    efi = root / 'EFI'
    k = efi / 'OC/Kexts'
    k.mkdir(parents=True)
    kext(k, 'Lilu.kext', 'as.vit9696.Lilu', '1.7.2', OSBundleCompatibleVersion='1.2.0')
    kext(k, 'VirtualSMC.kext', 'as.vit9696.VirtualSMC', '1.3.8', {'as.vit9696.Lilu': '1.2.0'})
    kext(k, 'VoodooInput-026.kext', 'as.acidanthera.voodoo.driver.VoodooInput', '1.1.6')
    kext(k, 'TypeCoverHID-122.kext', 'org.bigsurf.TypeCoverHID', '1.0.0',
         {'as.acidanthera.voodoo.driver.VoodooInput': '1.1.6'})
    kext(k, 'BigSurfWatchdog-old.kext', 'org.bigsurf.BigSurfWatchdog', '0.9.0', {'as.vit9696.Lilu': '1.7.2'})
    (efi / 'OC/OpenCore.efi').write_bytes(b'opencore')
    (efi / 'OC-fallback-1/config.plist').parent.mkdir(parents=True)
    (efi / 'OC-fallback-1/config.plist').write_bytes(b'fallback')
    config = {'ACPI': {'Add': []}, 'Booter': {}, 'DeviceProperties': {}, 'Misc': {'Boot': {'Timeout': 5}},
              'NVRAM': {'Add': {'7C436110-AB2A-4BBB-A880-FE41995C9F82': {'boot-args': '-v keepsyms=1'}}},
              'PlatformInfo': {'Generic': {'SystemSerialNumber': 'TESTSERIAL01', 'MLB': 'TESTMLB000000001'}},
              'UEFI': {},
              'Kernel': {'Quirks': {'DisableIoMapper': True},
                         'Add': [entry('Lilu.kext'), entry('BigSurfPower-008.kext', enabled=False),
                                 entry('VirtualSMC.kext'), entry('VoodooInput-026.kext'),
                                 entry('TypeCoverHID-122.kext')]}}
    (efi / 'OC/config.plist').write_bytes(plistlib.dumps(config))
    return efi


def tree(root):
    return {str(p.relative_to(root)): p.read_bytes() for p in sorted(root.rglob('*')) if p.is_file()}


class PrepareKit(unittest.TestCase):
    def setUp(self):
        self.tmp = Path(tempfile.mkdtemp(prefix='prepare-kit-'))
        self.addCleanup(shutil.rmtree, self.tmp, True)
        self.k = load()
        self.base = pulled_esp(self.tmp / 'pull')
        self.builds = self.tmp / 'build'
        self.builds.mkdir()
        self.ok = self.tmp / 'ocvalidate-ok'
        self.ok.write_text('#!/bin/sh\necho "Completed validating $1. Found 0 issues requiring attention."\n')
        self.ok.chmod(0o755)

    def prepare(self, bundles, name='watchdog-1a2b3c4d-surface', suffix='1a2b3c4d-surface', **kw):
        kw.setdefault('ocvalidate', self.ok)
        return self.k.prepare(self.base, bundles, name, self.tmp / 'kits' / name, suffix=suffix, holder='t', **kw)

    def watchdog(self, version='1.0.0', libraries=None, name='BigSurfWatchdog.kext'):
        return kext(self.builds / version, name, 'org.bigsurf.BigSurfWatchdog', version,
                    libraries if libraries is not None else {'as.vit9696.Lilu': '1.7.2'},
                    identity='DCC13AFB-4A7E-3DCB-9097-3A8C719434BC')

    def kit_config(self, out):
        return plistlib.loads((out / 'config.plist').read_bytes())

    def test_a_new_kext_adds_one_bundle_and_one_entry_after_its_provider(self):
        base = pulled_esp(self.tmp / 'pull2')
        self.base = base
        shutil.rmtree(base / 'OC/Kexts/BigSurfWatchdog-old.kext')
        before = tree(base)
        original = plistlib.loads((base / 'OC/config.plist').read_bytes())
        out, meta = self.prepare([self.watchdog()])
        self.assertEqual(tree(base), before)
        config = self.kit_config(out)
        added = [e for e in config['Kernel']['Add'] if e not in original['Kernel']['Add']]
        self.assertEqual([e['BundlePath'] for e in added], ['BigSurfWatchdog-1a2b3c4d-surface.kext'])
        self.assertEqual(config['Kernel']['Add'].index(added[0]), 1)   # directly after Lilu
        config['Kernel']['Add'].remove(added[0])
        self.assertEqual(config, original)
        self.assertEqual(sorted(p.name for p in (out / 'Kexts').iterdir()), ['BigSurfWatchdog-1a2b3c4d-surface.kext'])
        self.assertEqual(tree(out / 'Kexts/BigSurfWatchdog-1a2b3c4d-surface.kext'),
                         tree(self.builds / '1.0.0/BigSurfWatchdog.kext'))
        self.assertEqual(meta['loaded'], {'org.bigsurf.BigSurfWatchdog': 'DCC13AFB-4A7E-3DCB-9097-3A8C719434BC'})
        self.assertEqual(meta['disabled'], [])
        for key in ('name', 'holder', 'risk', 'description', 'expect'):
            self.assertIn(key, meta)

    def test_egpu_kit_marks_both_root_ports_and_preserves_existing_device_properties(self):
        config_path = self.base / 'OC/config.plist'
        original = plistlib.loads(config_path.read_bytes())
        trp0, trp1 = ('PciRoot(0x0)/Pci(0x7,0x0)', 'PciRoot(0x0)/Pci(0x7,0x1)')
        original['DeviceProperties']['Add'] = {trp0: {'PCI-Thunderbolt': b'existing', 'other': b'data'}}
        config_path.write_bytes(plistlib.dumps(original))
        tb = kext(self.builds, 'BigSurfThunderbolt.kext', 'org.bigsurf.BigSurfThunderbolt')
        everyday, _ = self.prepare([tb], name='everyday')
        self.assertEqual(self.kit_config(everyday)['DeviceProperties'], original['DeviceProperties'])
        out, _ = self.prepare([tb], egpu_tunnel_roots=True)
        props = self.kit_config(out)['DeviceProperties']['Add']
        self.assertEqual(props, {trp0: original['DeviceProperties']['Add'][trp0], trp1: {'PCI-Thunderbolt': b'\x01'}})
        self.assertEqual(plistlib.loads(config_path.read_bytes()), original)

    def test_egpu_root_markers_require_an_enabled_thunderbolt_kext(self):
        with self.assertRaisesRegex(self.k.KitError, 'requires an enabled BigSurfThunderbolt'):
            self.prepare([self.watchdog()], egpu_tunnel_roots=True)

    def test_the_kit_installs_over_the_pulled_esp_as_exactly_one_more_bundle(self):
        out, _ = self.prepare([self.watchdog()])
        esp = {p.name for p in (self.base / 'OC/Kexts').iterdir()}
        self.assertEqual({p.name for p in (out / 'Kexts').iterdir()} - esp, {'BigSurfWatchdog-1a2b3c4d-surface.kext'})
        self.assertEqual({p.name for p in (out / 'Kexts').iterdir()} & esp, set())

    def test_a_same_named_bundle_in_the_base_is_refused(self):
        kext(self.base / 'OC/Kexts', 'BigSurfWatchdog-1a2b3c4d-surface.kext', 'org.bigsurf.BigSurfWatchdog', '0.1')
        with self.assertRaisesRegex(self.k.KitError, 'already has BigSurfWatchdog-1a2b3c4d-surface.kext'):
            self.prepare([self.watchdog()])
        self.assertFalse((self.tmp / 'kits/watchdog-1a2b3c4d-surface').exists())

    def test_a_same_named_entry_without_its_bundle_is_refused(self):
        config = plistlib.loads((self.base / 'OC/config.plist').read_bytes())
        config['Kernel']['Add'].append(entry('BigSurfWatchdog-1a2b3c4d-surface.kext', enabled=False))
        (self.base / 'OC/config.plist').write_bytes(plistlib.dumps(config))
        with self.assertRaisesRegex(self.k.KitError, 'already has'):
            self.prepare([self.watchdog()])

    def test_an_enabled_bundle_with_the_same_identifier_is_disabled(self):
        config = plistlib.loads((self.base / 'OC/config.plist').read_bytes())
        config['Kernel']['Add'].insert(1, entry('BigSurfWatchdog-old.kext'))
        (self.base / 'OC/config.plist').write_bytes(plistlib.dumps(config))
        out, meta = self.prepare([self.watchdog()])
        add = self.kit_config(out)['Kernel']['Add']
        self.assertEqual(meta['disabled'], ['BigSurfWatchdog-old.kext'])
        self.assertFalse(next(e for e in add if e['BundlePath'] == 'BigSurfWatchdog-old.kext')['Enabled'])

    def test_a_disable_only_kit_turns_one_identifier_off_and_adds_nothing(self):
        config = plistlib.loads((self.base / 'OC/config.plist').read_bytes())
        config['Kernel']['Add'].insert(1, entry('BigSurfWatchdog-old.kext'))
        (self.base / 'OC/config.plist').write_bytes(plistlib.dumps(config))
        out, meta = self.prepare([], disable=['org.bigsurf.BigSurfWatchdog'])
        add = self.kit_config(out)['Kernel']['Add']
        self.assertEqual((meta['disabled'], meta['added'], meta['loaded'], meta['unloaded']),
                         (['BigSurfWatchdog-old.kext'], [], {}, ['org.bigsurf.BigSurfWatchdog']))
        self.assertEqual([e['BundlePath'] for e in add], [e['BundlePath'] for e in config['Kernel']['Add']])
        self.assertEqual([e['BundlePath'] for e in add if not e['Enabled']],
                         ['BigSurfWatchdog-old.kext', 'BigSurfPower-008.kext'])
        self.assertEqual(list((out / 'Kexts').iterdir()), [])

    def test_a_disable_only_kit_refuses_an_absent_or_still_linked_identifier(self):
        with self.assertRaisesRegex(self.k.KitError, 'enables no org.bigsurf.BigSurfWatchdog'):
            self.prepare([], disable=['org.bigsurf.BigSurfWatchdog'])
        with self.assertRaisesRegex(self.k.KitError, 'needs as.acidanthera.voodoo.driver.VoodooInput'):
            self.prepare([], disable=['as.acidanthera.voodoo.driver.VoodooInput'])
        with self.assertRaisesRegex(self.k.KitError, 'no --kext or --disable'):
            self.prepare([])
        self.assertFalse((self.tmp / 'kits/watchdog-1a2b3c4d-surface').exists())

    def test_a_voodooinput_consumer_goes_after_voodooinput(self):
        consumer = kext(self.builds, 'TypeCoverSAM.kext', 'org.bigsurf.TypeCoverSAM', '1.0.0',
                        {'as.acidanthera.voodoo.driver.VoodooInput': '1.1.6'})
        out, _ = self.prepare([consumer], name='typecover-x', suffix='x')
        paths = [e['BundlePath'] for e in self.kit_config(out)['Kernel']['Add']]
        self.assertEqual(paths.index('TypeCoverSAM-x.kext'), paths.index('VoodooInput-026.kext') + 1)

    def test_dependencies_must_be_provided_at_a_compatible_version(self):
        with self.assertRaisesRegex(self.k.KitError, 'needs org.example.Missing'):
            self.prepare([self.watchdog(libraries={'org.example.Missing': '1.0'})])
        with self.assertRaisesRegex(self.k.KitError, 'needs as.vit9696.Lilu 1.8.0'):
            self.prepare([self.watchdog('2.0.0', libraries={'as.vit9696.Lilu': '1.8.0'})])

    def test_a_required_library_version_and_identifier_allowlist(self):
        with self.assertRaisesRegex(self.k.KitError, 'must link as.vit9696.Lilu 1.7.2'):
            self.prepare([self.watchdog(libraries={'as.vit9696.Lilu': '1.2.0'})],
                         libraries={'as.vit9696.Lilu': '1.7.2'})
        with self.assertRaisesRegex(self.k.KitError, 'is not one of'):
            self.prepare([self.watchdog('3.0.0')], identifiers={'org.bigsurf.BigSurfPower'})

    def test_only_a_thin_x86_64_kext_is_taken(self):
        bundle = self.watchdog()
        (bundle / 'Contents/MacOS/BigSurfWatchdog').write_bytes(macho(str(uuid.uuid4()), cpu=0x0100000c))
        with self.assertRaisesRegex(self.k.KitError, 'thin x86_64'):
            self.prepare([bundle])

    def test_refused_boot_args_in_the_base(self):
        with self.assertRaisesRegex(self.k.KitError, 'keepsyms=1'):
            self.prepare([self.watchdog()], refuse_boot_args=('keepsyms',))

    def test_an_enabled_entry_without_its_bundle_in_the_base_is_refused(self):
        shutil.rmtree(self.base / 'OC/Kexts/VirtualSMC.kext')
        with self.assertRaisesRegex(self.k.KitError, 'enables VirtualSMC.kext'):
            self.prepare([self.watchdog()])

    def test_a_failing_ocvalidate_leaves_no_kit(self):
        bad = self.tmp / 'ocvalidate-bad'
        bad.write_text('#!/bin/sh\necho "Kernel->Add[1] is borked"; exit 3\n')
        bad.chmod(0o755)
        bundle = self.watchdog()
        with self.assertRaisesRegex(self.k.KitError, 'ocvalidate rejected'):
            self.prepare([bundle], ocvalidate=bad)
        self.assertFalse((self.tmp / 'kits/watchdog-1a2b3c4d-surface').exists())
        with self.assertRaisesRegex(self.k.KitError, 'ocvalidate is mandatory'):
            self.prepare([bundle], ocvalidate=self.tmp / 'none')

    def test_licence_files_inside_the_bundle_go_with_it(self):
        bundle = self.watchdog()
        (bundle / 'Contents/Resources').mkdir()
        (bundle / 'Contents/Resources/LICENCE.firmware').write_text('licence\n')
        out, _ = self.prepare([bundle], require_files=('Contents/Resources/LICENCE.firmware',))
        self.assertEqual((out / 'Kexts/BigSurfWatchdog-1a2b3c4d-surface.kext/Contents/Resources/LICENCE.firmware')
                         .read_text(), 'licence\n')
        with self.assertRaisesRegex(self.k.KitError, 'lacks Contents/Resources/NOTICE'):
            self.prepare([bundle], name='w2', suffix='w2', require_files=('Contents/Resources/NOTICE',))

    # Repo #829 input stack: bundle sets that replace providers the base's consumers link.

    def test_a_replacement_provider_keeps_its_place_before_the_bases_consumers(self):
        provider = kext(self.builds, 'VoodooInput.kext', 'as.acidanthera.voodoo.driver.VoodooInput', '1.1.6')
        out, meta = self.prepare([provider], name='lpss-x', suffix='x')
        paths = [e['BundlePath'] for e in self.kit_config(out)['Kernel']['Add']]
        self.assertEqual(meta['disabled'], ['VoodooInput-026.kext'])
        self.assertEqual(paths.index('VoodooInput-x.kext'), paths.index('VoodooInput-026.kext') + 1)
        self.assertLess(paths.index('VoodooInput-x.kext'), paths.index('TypeCoverHID-122.kext'))

    def test_order_after_places_a_bundle_that_links_nothing_and_refuses_the_other_order(self):
        user = kext(self.builds, 'BigSurfI2CHID.kext', 'org.bigsurf.I2CHID', '0.1.0')
        out, _ = self.prepare([user], name='lpss-y', suffix='y',
                              order_after={'org.bigsurf.I2CHID': ['as.acidanthera.voodoo.driver.VoodooInput']})
        paths = [e['BundlePath'] for e in self.kit_config(out)['Kernel']['Add']]
        self.assertEqual(paths.index('BigSurfI2CHID-y.kext'), paths.index('VoodooInput-026.kext') + 1)
        with self.assertRaisesRegex(self.k.KitError, 'comes before'):   # the base has Lilu before TypeCoverHID
            self.prepare([self.watchdog()], order_after={'as.vit9696.Lilu': ['org.bigsurf.TypeCoverHID']})

    def test_personality_set_and_off_rewrite_the_kits_copy_only(self):
        qualifier = {'IOClass': 'BigSurfI2CQualification', 'EnableQualification': True, 'EnableLocalPowerCycle': True}
        bundle = kext(self.builds, 'VoodooI2C.kext', 'com.alexandred.VoodooI2C', '3.0.0',
                      IOKitPersonalities={'BigSurfI2CQualification': dict(qualifier), 'Other': {'IOClass': 'X'}})
        built = (bundle / 'Contents/Info.plist').read_bytes()
        out, _ = self.prepare([bundle], name='lpss-z', suffix='z', personality_off=('EnableLocalPowerCycle',),
                              personality_set={'com.alexandred.VoodooI2C': {'BigSurfI2CQualification': {
                                  'IOPropertyMatch': {'IOName': 'MSHW0585'}}}})
        info = plistlib.loads((out / 'Kexts/VoodooI2C-z.kext/Contents/Info.plist').read_bytes())
        self.assertEqual(info['IOKitPersonalities']['BigSurfI2CQualification'],
                         dict(qualifier, EnableLocalPowerCycle=False, IOPropertyMatch={'IOName': 'MSHW0585'}))
        self.assertEqual(info['IOKitPersonalities']['Other'], {'IOClass': 'X'})
        self.assertEqual((bundle / 'Contents/Info.plist').read_bytes(), built)


if __name__ == '__main__':
    unittest.main()
