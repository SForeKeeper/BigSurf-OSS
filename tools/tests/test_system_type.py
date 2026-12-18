#!/usr/bin/env python3
"""Platform ID5 (#903): the FADT Preferred_PM_Profile patch that gives IODeviceTree:/ system-type 2.

tools/build-efi.py adds the ACPI.Patch entry for laptop models only, and tools/identity.py system-type appends it
to a pulled config and nothing else. The entry is applied to synthetic FADTs with OpenCore 1.0.8's matcher
(OcMiscLib DataPatcher.c ApplyPatch: masked find, Limit, Count, ReplaceMask) and checksum refresh (OcAcpiLib
AcpiRefreshTableChecksum), ported below as the double. The pinned ocvalidate checks a generated config when the
OpenCore archive is unpacked in build/efi-inputs."""
import importlib.util
from pathlib import Path
import plistlib
import struct
import subprocess
import tempfile
import unittest

ROOT = Path(__file__).resolve().parents[2]
OPENCORE = ROOT / 'build/efi-inputs/OpenCore-1.0.8-DEBUG'
SAMPLE = OPENCORE / 'Docs/Sample.plist'
OCVALIDATE = OPENCORE / 'Utilities/ocvalidate/ocvalidate'


def load(name, path):
    spec = importlib.util.spec_from_file_location(name, path)
    module = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(module)
    return module


def apply_patch(patch, table):
    """OpenCore 1.0.8 AcpiApplyPatch for one non-DSDT table (no Base): returns (table, replaced)."""
    data = bytearray(table)
    if patch['TableSignature'] != bytes(4) and data[:4] != patch['TableSignature']:
        return bytes(data), 0
    if patch['TableLength'] and len(data) != patch['TableLength']:
        return bytes(data), 0
    find, mask, replace, rmask = patch['Find'], patch['Mask'] or None, patch['Replace'], patch['ReplaceMask'] or None
    size = len(find)
    limit = min(len(data), patch['Limit']) if patch['Limit'] else len(data)
    count, skip, replaced, offset = patch['Count'], patch['Skip'], 0, 0
    while limit >= size and offset <= limit - size:
        window = data[offset:offset + size]
        if all(((b & mask[i]) if mask else b) == find[i] for i, b in enumerate(window)):
            if skip:
                skip -= 1
            else:
                for i in range(size):
                    data[offset + i] = (data[offset + i] & ~rmask[i] & 0xFF) | (replace[i] & rmask[i]) if rmask \
                        else replace[i]
                replaced += 1
                if count:
                    count -= 1
                    if not count:
                        break
            offset += size
            continue
        offset += 1
    if replaced and len(data) >= 36:
        data[9] = 0
        data[9] = (-sum(data)) & 0xFF
    return bytes(data), replaced


def fadt(profile, decoy=True):
    """A 276-byte revision 6 FADT whose other bytes hold the profile value and a second 'FACP' 45 bytes before one."""
    data = bytearray(276)
    data[0:4] = b'FACP'
    struct.pack_into('<I', data, 4, len(data))
    data[8] = 6
    data[10:16] = b'OEMID '
    data[16:24] = b'OEMTABLE'
    struct.pack_into('<I', data, 40, 0x7FF2B000)      # DSDT
    data[45] = profile
    struct.pack_into('<H', data, 46, 9)               # SCI_INT
    struct.pack_into('<I', data, 112, 0x0020C4F5)     # Flags, LOW_POWER_S0_IDLE_CAPABLE set
    if decoy:
        data[150:154] = b'FACP'
        data[150 + 45] = 8
        data[60] = data[61] = 8
    data[9] = (-sum(data)) & 0xFF
    return bytes(data)


class PatchEntry(unittest.TestCase):
    def setUp(self):
        self.e = load('build_efi', ROOT / 'tools/build-efi.py')
        self.patch = self.e.pm_profile_patch()

    def test_tablet_profile_becomes_mobile_and_nothing_else_changes(self):
        before = fadt(8)
        after, replaced = apply_patch(self.patch, before)
        self.assertEqual(replaced, 1)
        changed = [i for i in range(len(before)) if before[i] != after[i]]
        self.assertEqual(changed, [9, 45])
        self.assertEqual(after[45], 2)
        self.assertEqual(sum(after) & 0xFF, 0)

    def test_other_profiles_and_other_tables_are_left_alone(self):
        for profile in (0, 1, 2, 3, 7):
            table = fadt(profile)
            self.assertEqual(apply_patch(self.patch, table), (table, 0), profile)
        apic = b'APIC' + fadt(8)[4:]
        self.assertEqual(apply_patch(self.patch, apic), (apic, 0))

    def test_the_entry_fits_opencore_rules(self):
        p = self.patch
        self.assertEqual(p['TableSignature'], b'FACP')
        self.assertEqual({len(p['Find']), len(p['Mask']), len(p['Replace']), len(p['ReplaceMask'])}, {46})
        self.assertEqual(p['Limit'], 46)
        self.assertEqual(p['Count'], 1)
        self.assertEqual([i for i, b in enumerate(p['ReplaceMask']) if b], [45])
        # OpenCore compares (data & mask) with Find, so Find must hold no bit outside the mask.
        self.assertTrue(all(f & ~m == 0 for f, m in zip(p['Find'], p['Mask'])))


@unittest.skipUnless(SAMPLE.is_file(), 'OpenCore 1.0.8 archive not unpacked in build/efi-inputs')
class BuildEfi(unittest.TestCase):
    def setUp(self):
        self.e = load('build_efi', ROOT / 'tools/build-efi.py')

    def configured(self, model):
        config = plistlib.loads(SAMPLE.read_bytes())
        identity = {'SystemProductName': model, 'SystemSerialNumber': 'W00000000001', 'MLB': 'W00000000000000AA',
                    'SystemUUID': '00000000-0000-4000-8000-000000000001', 'ROM': bytes([2, 0, 0, 0, 0, 1])}
        self.e.configure(config, identity)
        return config

    def test_only_laptop_models_get_the_patch(self):
        self.assertEqual(self.configured('iMac20,1')['ACPI']['Patch'], [])
        self.assertEqual(self.configured('MacBookPro16,2')['ACPI']['Patch'], [self.e.pm_profile_patch()])

    @unittest.skipUnless(OCVALIDATE.is_file(), 'ocvalidate not unpacked')
    def test_ocvalidate_accepts_the_laptop_config(self):
        OCVALIDATE.chmod(OCVALIDATE.stat().st_mode | 0o100)
        with tempfile.TemporaryDirectory() as tmp:
            path = Path(tmp) / 'config.plist'
            path.write_bytes(plistlib.dumps(self.configured('MacBookPro16,2')))
            result = subprocess.run([str(OCVALIDATE), str(path)], capture_output=True, text=True)
        self.assertEqual(result.returncode, 0, result.stdout + result.stderr)


class IdentityKit(unittest.TestCase):
    def setUp(self):
        self.i = load('identity', ROOT / 'tools/identity.py')
        self.base = {'ACPI': {'Patch': [], 'Add': [{'Path': 'SSDT-EC-USBX.aml'}]},
                     'PlatformInfo': {'Generic': {'SystemProductName': 'MacBookPro16,2', 'ROM': b'\x02' * 6}},
                     'Kernel': {'Add': []}}

    def test_the_kit_config_differs_only_in_acpi_patch(self):
        new = self.i.system_type_config(plistlib.dumps(self.base))
        self.assertEqual(self.i.config_diff(self.base, new), [('ACPI', 'Patch')])
        self.assertEqual(new['ACPI']['Patch'], [self.i.build_efi().pm_profile_patch()])

    def test_a_desktop_model_and_an_already_patched_base_are_refused(self):
        desktop = dict(self.base, PlatformInfo={'Generic': {'SystemProductName': 'iMac20,1'}})
        with self.assertRaisesRegex(self.i.Refusal, 'laptop'):
            self.i.system_type_config(plistlib.dumps(desktop))
        patched = self.i.system_type_config(plistlib.dumps(self.base))
        with self.assertRaisesRegex(self.i.Refusal, 'already'):
            self.i.system_type_config(plistlib.dumps(patched))


if __name__ == '__main__':
    unittest.main()
