#!/usr/bin/env python3
"""tools/surface-bootdefault.py: the short-form OCBt0080 that is written to the Surface's NVRAM."""

import contextlib
import hashlib
import importlib.util
import io
from pathlib import Path
import struct
import tempfile
import unittest

HERE = Path(__file__).resolve().parent
ROOT = HERE.parents[1]
OLD = HERE / 'fixtures/surface-esp/nvram-ocbt0080-hub.txt'
OLD_SHA = '8d1a3166ebaf4b7ab6237d4bd34176675d1fd0aae8c1673536db45e49f952460'


def load():
    spec = importlib.util.spec_from_file_location('bootdefault_under_test', ROOT / 'tools/surface-bootdefault.py')
    module = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(module)
    return module


class BuildTests(unittest.TestCase):
    def setUp(self):
        self.b = load()
        self.old = self.b.read_value(OLD.read_text())

    def test_old_value_round_trips(self):
        self.assertEqual(hashlib.sha256(self.old).hexdigest(), OLD_SHA)
        attributes, description, nodes, optional = self.b.parse(self.old)
        rebuilt = struct.pack('<IH', attributes, sum(len(n[2]) for n in nodes)) + description + \
            b''.join(n[2] for n in nodes) + optional
        self.assertEqual(rebuilt, self.old)
        self.assertEqual(self.b.read_value(self.old.hex()), self.old)
        self.assertIn('PciRoot(0x0)/Pci(0x14,0x0)/USB(0x8,0x0)/USB(0x0,0x0)/USB(0x3,0x0)/HD(2,GPT,', self.b.decode(self.old))

    def test_short_form_keeps_everything_but_the_hardware_nodes(self):
        new = self.b.short_form(self.old)
        a0, d0, n0, o0 = self.b.parse(self.old)
        a1, d1, n1, o1 = self.b.parse(new)
        self.assertEqual((a1, d1, o1), (a0, d0, o0))
        self.assertEqual((n1[0][0], n1[0][1]), (4, 1))
        self.assertEqual(n1, n0[5:])
        self.assertEqual(self.b.hd_guid(n1[0][2]), self.b.hd_guid(n0[5][2]))
        self.assertEqual(self.b.file_path(n1), self.b.file_path(n0))
        self.assertEqual(struct.unpack_from('<H', new, 4)[0], 272 - 36)
        self.assertEqual(len(new), len(self.old) - 36)
        self.assertEqual(self.b.short_form(new), new)

    def replace_path(self, nodes):
        a, d, n, o = self.b.parse(self.old)
        path = b''.join(x[2] for x in nodes)
        return struct.pack('<IH', a, len(path)) + d + path + o

    def test_refuses_a_value_without_hd_or_boot_efi(self):
        a, d, n, o = self.b.parse(self.old)
        name = '\\EFI\\Microsoft\\Boot\\bootmgfw.efi\0'.encode('utf-16le')
        other_file = (4, 4, struct.pack('<BBH', 4, 4, 4 + len(name)) + name)
        for nodes in (n[:5] + n[6:], n[:7] + [other_file, n[-1]], n[:5] + [n[5], n[0]] + n[6:]):
            with self.assertRaises(self.b.Refusal):
                self.b.short_form(self.replace_path(nodes))
        with self.assertRaises(self.b.Refusal):
            self.b.short_form(self.old[:-4])

    def test_build_writes_the_hex_it_prints(self):
        with tempfile.TemporaryDirectory() as tmp:
            out = Path(tmp) / 'new.hex'
            with contextlib.redirect_stdout(io.StringIO()) as printed:
                self.assertEqual(self.b.main(['build', str(OLD), '--out', str(out)]), 0)
            self.assertEqual(out.read_text(), self.b.short_form(self.old).hex())
            self.assertIn(out.read_text(), printed.getvalue())


if __name__ == '__main__':
    unittest.main()
