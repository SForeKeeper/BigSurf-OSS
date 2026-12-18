"""#595: tools/xdr-default-resolution.py, the XDR override with default-resolution added.

The fixture is `plutil -p` of macOS 27's DisplayVendorID-610/DisplayProductID-ae42 (the Surface runs 25G241; its
copy is the operator's input). Run: python3 -I tools/tests/test_xdr_default_resolution.py
"""
import importlib.util
import plistlib
import tempfile
import unittest
from pathlib import Path

TOOLS = Path(__file__).resolve().parents[1]
spec = importlib.util.spec_from_file_location('xdr_default_resolution', TOOLS / 'xdr-default-resolution.py')
xdr = importlib.util.module_from_spec(spec)
spec.loader.exec_module(xdr)

PLUTIL_P = '''{
  "display-refresh-rate-policy" => {length = 8, bytes = 0x0000000000000001}
  "display-rotation-policy" => {length = 8, bytes = 0x0000000000000004}
  "DisplayProductID" => 44610
  "DisplayProductName" => "Studio Display XDR"
  "DisplayVendorID" => 1552
  "IOGFlags" => 4
  "scale-resolutions" => [
    0 => {length = 8, bytes = 0x0000190000000e10}
    1 => {length = 8, bytes = 0x0000168000000ca8}
    2 => {length = 16, bytes = 0x0000140000000b400000000900a00000}
  ]
}
'''
SYSTEM = {
    'display-refresh-rate-policy': bytes.fromhex('0000000000000001'),
    'display-rotation-policy': bytes.fromhex('0000000000000004'),
    'DisplayProductID': 44610, 'DisplayProductName': 'Studio Display XDR', 'DisplayVendorID': 1552, 'IOGFlags': 4,
    'scale-resolutions': [bytes.fromhex('0000190000000e10'), bytes.fromhex('0000168000000ca8'),
                          bytes.fromhex('0000140000000b400000000900a00000')],
}


class Merge(unittest.TestCase):
    def test_plutil_p_reads_as_the_plist(self):
        self.assertEqual(xdr.load(PLUTIL_P.encode()), SYSTEM)

    def test_binary_and_xml_inputs(self):
        for fmt in (plistlib.FMT_BINARY, plistlib.FMT_XML):
            self.assertEqual(xdr.load(plistlib.dumps(SYSTEM, fmt=fmt)), SYSTEM)

    def test_adds_only_default_resolution(self):
        out = xdr.merged(SYSTEM)
        self.assertEqual({k: v for k, v in out.items() if k != 'default-resolution'}, SYSTEM)
        # 5120, 2880 and 120.0 Hz in 16.16, big-endian, as IOFBRebuild reads it (0x7ff80535dfba-0x7ff80535dfe8)
        self.assertEqual(out['default-resolution'], bytes.fromhex('00001400 00000b40 00780000'))

    def test_refusals(self):
        for key in ('default-resolution', 'tinf'):
            with self.assertRaisesRegex(xdr.Refused, key):
                xdr.merged(dict(SYSTEM, **{key: b'\0' * 12}))
        with self.assertRaisesRegex(xdr.Refused, 'not the Studio Display XDR'):
            xdr.merged(dict(SYSTEM, DisplayProductID=0xae22))
        with self.assertRaisesRegex(xdr.Refused, 'abbreviated'):
            xdr.load(PLUTIL_P.replace('0x0000190000000e10', '0x00001900 ... 00000e10').encode())

    def test_alias_product(self):
        # merged() for the ID a bigsurf-hdr10 head serves the XDR under: the ae42 system file's keys, with the
        # alias in DisplayProductID, which is the key macOS matches against the served EDID's product
        out = xdr.merged(SYSTEM, 0xae40)
        self.assertEqual(out, dict(xdr.merged(SYSTEM), DisplayProductID=0xae40))
        self.assertEqual(xdr.merged(SYSTEM)['DisplayProductID'], 0xae42)
        self.assertTrue(xdr.install_path().endswith('/DisplayVendorID-610/DisplayProductID-ae42'))
        self.assertTrue(xdr.install_path(0xae40).endswith('/DisplayVendorID-610/DisplayProductID-ae40'))
        # an ID of another display (0xae43 has its own system override) is never written from the XDR's file
        for other in (0xae43, 0xae22, 0):
            with self.assertRaisesRegex(xdr.Refused, 'not an ID the Studio Display XDR'):
                xdr.merged(SYSTEM, other)
        # the input stays the ae42 system file: a file already written for the alias is not a source
        with self.assertRaisesRegex(xdr.Refused, 'not the Studio Display XDR override'):
            xdr.merged(dict(SYSTEM, DisplayProductID=0xae40), 0xae40)

    def test_main_writes_for_the_alias_product(self):
        with tempfile.TemporaryDirectory() as d:
            src, dst = Path(d) / 'in.plist', Path(d) / 'out.plist'
            src.write_bytes(plistlib.dumps(SYSTEM, fmt=plistlib.FMT_BINARY))
            self.assertEqual(xdr.main(['x', '--product', 'ae40', str(src), str(dst)]), 0)
            written = plistlib.loads(dst.read_bytes())
            self.assertEqual(written['DisplayProductID'], 0xae40)
            self.assertEqual({k: v for k, v in written.items() if k != 'DisplayProductID'},
                             {k: v for k, v in xdr.merged(SYSTEM).items() if k != 'DisplayProductID'})
            dst.unlink()
            # refused products and a malformed option write nothing
            self.assertEqual(xdr.main(['x', '--product', 'ae43', str(src), str(dst)]), 1)
            self.assertEqual(xdr.main(['x', '--product', 'zz', str(src), str(dst)]), 2)
            self.assertEqual(xdr.main(['x', '--product', str(src), str(dst)]), 2)
            self.assertFalse(dst.exists())

    def test_main_writes_and_refuses(self):
        with tempfile.TemporaryDirectory() as d:
            src, dst = Path(d) / 'in.txt', Path(d) / 'out.plist'
            src.write_text(PLUTIL_P)
            self.assertEqual(xdr.main(['x', str(src), str(dst)]), 0)
            self.assertEqual(plistlib.loads(dst.read_bytes()), xdr.merged(SYSTEM))
            dst.unlink()
            src.write_bytes(plistlib.dumps(dict(SYSTEM, tinf={})))
            self.assertEqual(xdr.main(['x', str(src), str(dst)]), 1)
            self.assertFalse(dst.exists())


if __name__ == '__main__':
    unittest.main()
