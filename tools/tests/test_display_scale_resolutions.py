"""tools/display-scale-resolutions.py: the scale-resolutions entries it writes into a display override (#1043).

Run: python3 -I tools/tests/test_display_scale_resolutions.py
"""
import importlib.util
import plistlib
import unittest
from pathlib import Path

TOOLS = Path(__file__).resolve().parents[1]
spec = importlib.util.spec_from_file_location('display_scale_resolutions', TOOLS / 'display-scale-resolutions.py')
dsr = importlib.util.module_from_spec(spec)
spec.loader.exec_module(dsr)

# The built-in panel's tracked override: vendor 0x30e4, product 0x7ac, default-resolution 121.0 Hz.
PANEL = {'DisplayVendorID': 0x30e4, 'DisplayProductID': 0x7ac, 'default-resolution': bytes.fromhex('000000000000000000790000')}
NATIVE = (2880, 1920)


class Entries(unittest.TestCase):
    def test_backing_is_twice_the_size_at_the_native_aspect(self):
        # The panel's tracked set, given out of order: written in ascending width.
        out = dsr.merged(PANEL, NATIVE, [1760, 1280, 1680, 1520, 1600])
        # 1280x853 -> 2560x1706, 1520x1013 -> 3040x2026, 1600x1067 -> 3200x2134, 1680x1120 -> 3360x2240,
        # 1760x1173 -> 3520x2346; big-endian, then kScaleInstallAlways.
        # Three words exactly: a fourth word of 0x00200000 marks the size as mirroring-only, and macOS then installs
        # it and keeps it out of the list of modes a user can choose.
        self.assertEqual([e.hex() for e in out['scale-resolutions']],
                         ['00000a00000006aa00000001', '00000be0000007ea00000001', '00000c800000085600000001',
                          '00000d20000008c000000001', '00000dc00000092a00000001'])
        self.assertEqual({k: v for k, v in out.items() if k != 'scale-resolutions'}, PANEL)

    def test_rerun_replaces_the_entries(self):
        once = dsr.merged(PANEL, NATIVE, [1280])
        self.assertEqual(dsr.merged(once, NATIVE, [1280]), once)

    def test_refusals(self):
        with self.assertRaisesRegex(dsr.Refused, 'needs no entry'):
            dsr.merged(PANEL, NATIVE, [1440])
        with self.assertRaisesRegex(dsr.Refused, 'DisplayProductID'):
            dsr.merged({'DisplayVendorID': 0x30e4}, NATIVE, [1280])
        with self.assertRaisesRegex(dsr.Refused, 'no --width'):
            dsr.merged(PANEL, NATIVE, [])


if __name__ == '__main__':
    unittest.main()
