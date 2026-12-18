"""Format comparison boundaries: allowance never applies to exact cases or alpha."""
from pathlib import Path
import runpy
import unittest
compare = runpy.run_path(str(Path(__file__).resolve().parents[2]/'userspace/SurfinAir/corpus/compare.py'))['compare']

class CompareTests(unittest.TestCase):
    def test_two_draw_rgb_quantization_only(self):
        case = dict(comparison='rgba8_blend_rounding', format='rgba8unorm', draw_count=2)
        expected = bytes([191, 0, 64, 255])
        self.assertTrue(compare(case, bytes([192, 0, 64, 255]), expected))
        self.assertFalse(compare(case, bytes([193, 0, 64, 255]), expected))
        self.assertFalse(compare(case, bytes([191, 0, 64, 254]), expected))
        self.assertFalse(compare(case, expected[:-1], expected))
        self.assertFalse(compare(case, None, expected))
        self.assertFalse(compare({}, bytes([192, 0, 64, 255]), expected))

    def test_unknown_or_wrong_format_comparison_rejected(self):
        for case in ({'comparison': 'anything'},
                     dict(comparison='rgba8_blend_rounding', format='rgba16float', draw_count=2),
                     dict(comparison='rgba8_blend_rounding', format='rgba8unorm', draw_count=3)):
            with self.subTest(case=case), self.assertRaises(ValueError):
                compare(case, bytes(4), bytes(4))

if __name__ == '__main__':
    unittest.main()
