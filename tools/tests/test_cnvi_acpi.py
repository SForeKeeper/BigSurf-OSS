"""Execute the Surface firmware reset on simulated GPIO and sideband registers."""
from pathlib import Path
import re
import runpy
import shutil
import subprocess
import tempfile
import unittest


ROOT = Path(__file__).resolve().parents[2]
TABLES = ROOT / 'private/surface-01/acpi'
CNVW = r'\_SB.PC00.CNVW'
WRST = CNVW + '.WRST'
DSM = f'evaluate {CNVW}._DSM (2c1766720b22294b814f75e4dd26b5fd) 0'
QUERY = r'evaluate \QDSM'
ENABLE = DSM + ' 2 (02000100)'
DISABLE = DSM + ' 2 (02000000)'
MODE = f'evaluate {CNVW}.RSTT'
STATUS = f'evaluate {CNVW}.PRRS'
REGISTER = f'evaluate {WRST}.BREG'
WRITES = f'evaluate {WRST}.BWRT'
apply_patch = runpy.run_path(str(ROOT / 'tools/tests/test_system_type.py'))['apply_patch']

# The sideband hardware clears the request and sets done after the write at
# 0x80. Only acknowledge once the production reset has lowered the BT line.
SIDEBAND = r'''DefinitionBlock ("", "SSDT", 2, "BIGSRF", "TestPcr", 1)
{
    External (\_SB.PC00.CNVW.WRST, PowerResObj)
    External (\_SB.GBTR, MethodObj)
    External (\_SB.PC00.CNVW._DSM, MethodObj)
    Method (CATS, 0) { Return (CondRefOf (\_SB.PC00.CNVW._DSM)) }
    Method (QDSM, 0)
    {
        Return (\_SB.PC00.CNVW._DSM (ToUUID ("7266172c-220b-4b29-814f-75e4dd26b5fd"),
                                      Zero, Zero, Package () {}))
    }
    Scope (\_SB.PC00.CNVW.WRST)
    {
        Name (BREG, Zero)
        Name (BWRT, Zero)
        Method (PCRR, 2) { If (Arg1 == 0x80) { Return (BREG) } Return (Ones) }
        Method (PCRO, 3)
        {
            If (Arg1 == 0x80) { Increment (BWRT) }
            If ((Arg1 == 0x80) && (Arg2 == 3) && (\_SB.GBTR () == Zero)) { BREG = 4 }
        }
    }
}'''


@unittest.skipUnless((TABLES/'DSDT').is_file() and (TABLES/'SSDT19').is_file() and
                     shutil.which('acpiexec') and shutil.which('iasl'), 'requires Surface AML and ACPICA')
class FirmwareReset(unittest.TestCase):
    def setUp(self):
        temporary = tempfile.TemporaryDirectory()
        self.addCleanup(temporary.cleanup)
        self.tmp = Path(temporary.name)
        self.entries = []
        self.generate = runpy.run_path(str(ROOT/'acpi/cnvi.py'))['add_reset_patches']
        self.generate(self.entries, TABLES)
        for patch in self.entries:
            name = 'DSDT' if patch['TableSignature'] == b'DSDT' else 'SSDT19'
            raw = (TABLES/name).read_bytes()
            table, hits = apply_patch(patch, raw)
            self.assertEqual(hits, 1)
            (self.tmp/name).write_bytes(table)
        source = self.tmp/'sideband.dsl'
        source.write_text(SIDEBAND)
        subprocess.run(['iasl', '-p', self.tmp/'sideband', source], check=True, capture_output=True)

    def evaluate(self, ports, commands):
        init = self.tmp/'fields.ini'
        init.write_text(f'CRFP 1\nCWFC 1\nCBTC 1\nCBTI 2\nPU2C {ports}\nIUBP 6\nGBTK 1\n')
        run = subprocess.run(['acpiexec', '-di', '-fi', init, '-b', '; '.join(commands),
                              self.tmp/'DSDT', self.tmp/'SSDT19', self.tmp/'sideband.aml'],
                             stdout=subprocess.PIPE, stderr=subprocess.STDOUT, text=True, check=True)
        self.assertNotIn('AE_', run.stdout, run.stdout)
        return run.stdout

    def integers(self, out):
        return [int(line.split('=')[1], 16) for line in out.splitlines() if '[Integer] =' in line]

    def test_reset_with_absent_ports(self):
        for level in (0, 1):
            with self.subTest(level=level):
                out = self.evaluate(0, [fr'evaluate \_SB.BTRK {level}', r'evaluate \_SB.GBTR',
                                        QUERY, ENABLE, MODE, f'evaluate {CNVW}._PRR',
                                        f'evaluate {WRST}._RST', STATUS, REGISTER, WRITES, DISABLE,
                                        MODE, r'evaluate \_SB.GBTR'])
                self.assertRegex(out, r'\[Buffer\] Length 02 =\s+0000: 27 00')
                self.assertIn('Name WRST Power', out)
                self.assertEqual(self.integers(out), [level, 0, 1, 2, 4, 1, 0, 0, level])

    def test_either_table_can_change_between_build_and_boot(self):
        # Present ports also allow the original SSDT to load. A stranded
        # patch must then leave the shared request register untouched even
        # when a caller attempts function 2 without checking the mask.
        for name in ('DSDT', 'SSDT19'):
            with self.subTest(stock=name):
                path = self.tmp/name
                fixed = path.read_bytes()
                path.write_bytes((TABLES/name).read_bytes())
                try:
                    out = self.evaluate(6, [QUERY, ENABLE, f'evaluate {WRST}._RST',
                                            STATUS, REGISTER, WRITES, DISABLE])
                    if name == 'DSDT':
                        self.assertRegex(out, r'\[Buffer\] Length 02 =\s+0000: 23 00')
                    self.assertEqual(self.integers(out), [0, 1, 0, 0, 0])
                finally:
                    path.write_bytes(fixed)

    def test_revised_firmware_and_relocated_nvs(self):
        dump = self.tmp/'capture'
        dump.mkdir()
        for entry in self.entries:
            name = 'DSDT' if entry['TableSignature'] == b'DSDT' else 'SSDT19'
            (dump/name).write_bytes((TABLES/name).read_bytes())
        for entry in self.entries:
            name = 'DSDT' if entry['TableSignature'] == b'DSDT' else 'SSDT19'
            path = dump/name
            raw = path.read_bytes()
            # A second copy of the old predicate ahead of WRST was sufficient
            # for earlier ESPs to patch unrelated DSDT code after an update.
            changed = bytearray(raw)
            if name == 'DSDT':
                changed[0x180e:0x180e+20] = raw[0x8770:0x8784]
            else:
                changed[raw.index(b'Set _PRR Mode')] = ord('s')
            changed[9] = (changed[9] - sum(changed)) % 256
            path.write_bytes(changed)
            with self.assertRaisesRegex(ValueError, 'unrecognized firmware'):
                self.generate([], dump)
            self.assertEqual(apply_patch(entry, changed)[1], 0)
            path.write_bytes(raw)
            address = 0x17ca if name == 'DSDT' else 0x10cf
            relocated = bytearray(raw)
            relocated[address + 3] ^= 4
            relocated[9] = (relocated[9] - sum(relocated)) % 256
            path.write_bytes(relocated)
            generated = []
            self.generate(generated, dump)
            self.assertEqual(generated, self.entries)
            patched, hits = apply_patch(entry, relocated)
            self.assertEqual(hits, 1)
            self.assertEqual(patched[address:address+4], relocated[address:address+4])
            self.assertEqual(sum(patched) % 256, 0)
            path.write_bytes(raw)

    def test_invalid_or_ambiguous_capture_leaves_config_intact(self):
        dump = self.tmp/'incomplete'
        dump.mkdir()
        (dump/'SSDT3').write_bytes((TABLES/'SSDT19').read_bytes())
        dsdt = bytearray((TABLES/'DSDT').read_bytes())
        dsdt[9] ^= 1
        (dump/'DSDT').write_bytes(dsdt)
        prior = [{'Comment': 'existing ACPI patch'}]
        entries = prior.copy()
        with self.assertRaisesRegex(ValueError, 'checksum'):
            self.generate(entries, dump)
        self.assertEqual(entries, prior)
        (dump/'SSDT4').write_bytes((dump/'SSDT3').read_bytes())
        with self.assertRaisesRegex(ValueError, 'found 2'):
            self.generate(entries, dump)
        self.assertEqual(entries, prior)

    def test_catalog_before_conditional_devices_exist(self):
        # AppleACPIPlatform 25G241 AcpiNsParseTable runs load passes 1 and 2.
        # AcpiPsGetArguments defers module-level If packages to their end on
        # those passes. Feed ACPICA the still-visible firmware AML, with the
        # same empty port namespace as the recorded HS01 catalog failure.
        for path, repaired in ((TABLES/'SSDT19', False), (self.tmp/'SSDT19', True)):
            with self.subTest(repaired=repaired):
                listing = self.tmp/'catalog'
                subprocess.run(['iasl', '-l', '-d', '-p', listing, path], check=True, capture_output=True)
                aml = bytearray(path.read_bytes())
                mixed = listing.with_suffix('.dsl').read_text()
                for match in re.finditer(r'^    If \([^\n]*\n    \{\n\s*([0-9A-F]+):', mixed, re.M):
                    offset = int(match[1], 16)
                    self.assertEqual(aml[offset], 0xa0)
                    lead = aml[offset+1]
                    extra = lead >> 6
                    size = lead if not extra else (lead & 15) + (
                        int.from_bytes(aml[offset+2:offset+2+extra], 'little') << 4)
                    aml[offset:offset+1+size] = b'\xa3' * (1 + size)
                aml[9] = (aml[9] - sum(aml)) % 256
                catalog = self.tmp/'catalog.aml'
                catalog.write_bytes(aml)
                # PU2C defaults to zero in the simulated DSDT. Use the real
                # GPIO getter to establish that the catalog kept its method.
                fields = self.tmp/'catalog.ini'
                fields.write_text('CWFC 1\nCRFP 1\nPU2C 0\n')
                out = subprocess.run(['acpiexec', '-di', '-fi', fields, '-b',
                                      r'evaluate \_SB.GBTR; evaluate \CATS',
                                      self.tmp/'DSDT', catalog, self.tmp/'sideband.aml'], check=True, text=True,
                                     stdout=subprocess.PIPE, stderr=subprocess.STDOUT).stdout
                if repaired:
                    self.assertNotIn('AE_', out, out)
                    # CRFP and CWFC are true. A modern in-place load would
                    # have created _DSM already. Both catalog passes defer it.
                    self.assertEqual(self.integers(out), [0, 0])
                else:
                    self.assertIn('RHUB.HS01', out)
                    self.assertIn('AE_NOT_FOUND', out)

    def test_selected_firmware_usb_port(self):
        out = self.evaluate(6, [r'evaluate \_SB.PC00.XHCI.RHUB.HS06._PRR'])
        self.assertIn('Name BTRT Power', out)


class MissingTablesFallback(unittest.TestCase):
    """Exercise acpi/cnvi.py add_reset_patches when the firmware ACPI capture directory is absent."""

    def setUp(self):
        self.generate = runpy.run_path(str(ROOT / 'acpi/cnvi.py'))['add_reset_patches']

    def make_patch(self, signature, table_id, comment, enabled=True, size=4):
        blob = b'\xaa' * size
        return {
            'Base': '', 'BaseSkip': 0, 'Comment': comment, 'Count': 1, 'Enabled': enabled,
            'Find': blob, 'Limit': size, 'Mask': blob, 'OemTableId': table_id,
            'Replace': blob, 'ReplaceMask': blob, 'Skip': 0,
            'TableLength': size, 'TableSignature': signature,
        }

    def valid_entries(self):
        return [
            self.make_patch(b'SSDT', b'Cnv_Ssdt', 'CNVi: guard firmware USB port scopes'),
            self.make_patch(b'DSDT', b'LNL     ', 'CNVi: remember the initial Bluetooth GPIO level'),
        ]

    def test_missing_directory_preserves_existing_valid_enabled_patches(self):
        with tempfile.TemporaryDirectory() as tmp:
            missing = Path(tmp) / 'absent-acpi'
            entries = [{'Comment': 'unrelated patch'}] + self.valid_entries()
            snapshot = [dict(entry) for entry in entries]
            self.assertEqual(self.generate(entries, missing), [])
            self.assertEqual(entries, snapshot)

    def test_missing_directory_rejects_empty_missing_or_disabled_patches(self):
        with tempfile.TemporaryDirectory() as tmp:
            missing = Path(tmp) / 'absent-acpi'
            cases = [
                [],
                [self.valid_entries()[0]],
                [self.valid_entries()[1]],
                [self.make_patch(b'SSDT', b'Cnv_Ssdt', 'CNVi: guard firmware USB port scopes', enabled=False),
                 self.valid_entries()[1]],
                [self.valid_entries()[0],
                 {**self.valid_entries()[1], 'ReplaceMask': b''}],
                [self.valid_entries()[0],
                 {**self.valid_entries()[1], 'Limit': 8}],
            ]
            for entries in cases:
                with self.subTest(entries=entries), self.assertRaises(FileNotFoundError):
                    self.generate(entries, missing)
