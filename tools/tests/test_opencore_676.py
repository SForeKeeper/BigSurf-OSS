#!/usr/bin/env python3
"""#676: tools/build-efi.py fix_opencore_676 and the OcShrinkMemoryMap code it changes.

The fix is applied to the pinned OpenCore 1.0.8 DEBUG X64 OpenCore.efi from downloads/. The
shrink block of OpenCore's GetMemoryMap override (RVA 0x6a851-0x6a945, CopyMem included) is then
run as x86-64 code under Rosetta (fixtures/opencore-676-shrink.c) on synthetic sorted maps, for
the stock and the fixed binary, against a reference join: the stock build returns one stale
descriptor overlapping the joined one whenever the map's last descriptors were joined, the fixed
build returns exactly the joined map."""
import hashlib
import importlib.util
from pathlib import Path
import shutil
import subprocess
import sys
import tempfile
import unittest
import zipfile

ROOT = Path(__file__).resolve().parents[2]
ZIP = ROOT / 'downloads/OpenCore-1.0.8-DEBUG.zip'


def load_build_efi():
    spec = importlib.util.spec_from_file_location('build_efi_under_test', ROOT / 'tools/build-efi.py')
    module = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(module)
    return module


@unittest.skipUnless(ZIP.exists(), 'downloads/OpenCore-1.0.8-DEBUG.zip not present')
class OpenCore676Tests(unittest.TestCase):
    def setUp(self):
        self.b = load_build_efi()
        with zipfile.ZipFile(ZIP) as archive:
            self.stock = archive.read('X64/EFI/OC/OpenCore.efi')

    def test_fix_changes_only_the_tail_add_and_is_idempotent(self):
        fixed = self.b.fix_opencore_676(self.stock)
        self.assertEqual(hashlib.sha256(fixed).hexdigest(), self.b.OPENCORE_676_SHA256)
        diff = [i for i in range(len(fixed)) if fixed[i] != self.stock[i]]
        self.assertEqual(diff, [0x6a941, 0x6a942, 0x6a943])
        self.assertEqual(self.b.fix_opencore_676(fixed), fixed)

    def test_fix_refuses_another_build(self):
        other = bytearray(self.stock)
        other[0x100] ^= 1
        with self.assertRaises(SystemExit):
            self.b.fix_opencore_676(bytes(other))

    @unittest.skipUnless(sys.platform == 'darwin' and shutil.which('clang'), 'needs clang and macOS')
    def test_shrink_block_runs_with_and_without_the_stale_descriptor(self):
        with tempfile.TemporaryDirectory() as tmp:
            tmp = Path(tmp)
            exe = tmp / 'shrink'
            build = subprocess.run(['clang', '-arch', 'x86_64', '-O1', '-o', str(exe),
                                    str(ROOT / 'tools/tests/fixtures/opencore-676-shrink.c')], capture_output=True, text=True)
            if build.returncode:
                self.skipTest('no x86_64 toolchain: ' + build.stderr[-200:])
            if subprocess.run(['arch', '-x86_64', '/usr/bin/true']).returncode:
                self.skipTest('Rosetta not available')
            (tmp / 'stock.efi').write_bytes(self.stock)
            (tmp / 'fixed.efi').write_bytes(self.b.fix_opencore_676(self.stock))
            stock = subprocess.run([str(exe), str(tmp / 'stock.efi')], capture_output=True, text=True)
            fixed = subprocess.run([str(exe), str(tmp / 'fixed.efi')], capture_output=True, text=True)
        self.assertEqual(stock.returncode, 0, stock.stdout + stock.stderr)
        self.assertIn('stale slot: type=2 phys=0x140000000 pages=0xd', stock.stdout)
        self.assertIn('original image: ALL AS EXPECTED', stock.stdout)
        self.assertEqual(fixed.returncode, 0, fixed.stdout + fixed.stderr)
        self.assertIn('patched image: ALL AS EXPECTED', fixed.stdout)
        self.assertNotIn('stale slot', fixed.stdout)
        self.assertNotIn('overlaps=1', fixed.stdout)


if __name__ == '__main__':
    unittest.main()
