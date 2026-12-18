"""Captured interpolation precision, separate from general AIR conversions."""
import hashlib
import json
import os
from pathlib import Path
import unittest

EVIDENCE = os.environ.get('BIGSURF_INTERPOLATION_EVIDENCE')


@unittest.skipUnless(EVIDENCE, 'set interpolation evidence root')
class InterpolationPrecision(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        cls.root = Path(EVIDENCE)
        cls.report = json.loads((cls.root/'transform-float-varyings/interpolation-analysis.json').read_text())

    def test_native_rounding_modes(self):
        for rows in self.report['native_rounding'].values():
            self.assertEqual([r['samples'] for r in rows], [8554, 8554])
            self.assertEqual([r['nearest_even_errors'] for r in rows], [182, 412])
            self.assertEqual([r['toward_zero_errors'] for r in rows], [0, 0])
        for axis in ['x', 'y']:
            fast = self.root/'transform-float-varyings'/axis/'native-0.rgba16'
            strict = self.root/'transform-strict-varyings'/axis/'native-0.rgba16'
            self.assertEqual(fast.read_bytes(), strict.read_bytes())
        self.assertEqual((self.root/'transform-varying-probe/uv/native-0.rgba16').read_bytes(),
                         (self.root/'transform-strict-varyings/half/native-0.rgba16').read_bytes())

    def test_plane_models(self):
        rows = self.report['plane_models']
        for backend, bits, mode in [('native', 8, 'nearest'), ('intel', 8, 'nearest'), ('cpu', None, 'none')]:
            best = min(rows, key=lambda row: row['backends'][backend]['sum_error'])
            self.assertEqual((best['bits'], best['mode']), (bits, mode))
            self.assertGreater(best['backends'][backend]['samples'], 17000)
            self.assertLess(best['backends'][backend]['maximum_error'], .000006)
        # The ideal-plane approximation still has half mismatches. Keep this
        # distinction visible instead of awarding exact rasterization coverage.
        native = next(r for r in rows if r['bits'] == 8 and r['mode'] == 'nearest')
        self.assertEqual(native['backends']['native']['half_errors'], 2)

    def test_artifacts_and_execution(self):
        for name, digest in self.report['artifacts'].items():
            self.assertEqual(hashlib.sha256((self.root/name).read_bytes()).hexdigest(), digest)
        for axis in ['x', 'y']:
            for backend in ['cpu', 'intel']:
                directory = self.root/'transform-float-varyings'/axis/backend
                runs = json.loads((directory/'runs.json').read_text())['runs']
                self.assertEqual(len(runs), 2)
                self.assertTrue(all(r['exit'] == 0 for r in runs))
                self.assertEqual(hashlib.sha256((directory/'ca-transformed-17.rgba16').read_bytes()).hexdigest(),
                                 runs[-1]['output_sha256'])


if __name__ == '__main__':
    unittest.main()
