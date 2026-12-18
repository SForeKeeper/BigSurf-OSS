"""Native gradient filtering evidence, including unresolved two-dimensional cases."""
import hashlib
import json
import os
from pathlib import Path
import runpy
import unittest

ROOT = Path(__file__).resolve().parents[2]
MODEL = runpy.run_path(str(ROOT / 'userspace/SurfinAir/corpus/analyze_half_filter.py'))
EVIDENCE = os.environ.get('BIGSURF_HALF_FILTER_EVIDENCE')


class HalfRounding(unittest.TestCase):
    def test_midpoint_and_neighbors(self):
        f = MODEL['half_up']
        # Independent adjacent-half boundaries, including the first subnormal.
        for lower, upper in [(0, 2**-24), (1, 1+2**-10), (.5, .5+2**-11)]:
            midpoint = (lower+upper)/2
            self.assertEqual(f(midpoint), upper)
            self.assertEqual(f(midpoint-(upper-lower)/4), lower)
            self.assertEqual(f(midpoint+(upper-lower)/4), upper)
        for invalid in [-1, float('nan'), float('inf')]:
            with self.assertRaises(ValueError):
                f(invalid)

    @unittest.skipUnless(EVIDENCE, 'set half-filter evidence root')
    def test_native_probes(self):
        root = Path(EVIDENCE)
        for name, even, up in [('gradient-half-filter', [158, 189, 168, 76], [0]*4),
                               ('filter-weight-validation', [17, 567, 55, 0], [0, 113, 0, 0])]:
            report = json.loads((root / name / 'half-rounding-analysis.json').read_text())
            for file, digest in report['artifacts'].items():
                self.assertEqual(hashlib.sha256((root/name/file).read_bytes()).hexdigest(), digest)
            self.assertEqual(MODEL['analyze'](root/name), report)
            self.assertEqual([r['errors']['nearest_even'] for r in report['cases']], even)
            self.assertEqual([r['errors']['nearest_up'] for r in report['cases']], up)
            self.assertTrue(all(r['samples'] == 33024 for r in report['cases']))


if __name__ == '__main__':
    unittest.main()
