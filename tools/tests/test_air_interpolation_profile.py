"""Explicit interpolation profile: controls, complete captured graphs, and residual probes."""
import hashlib
import json
import os
from pathlib import Path
import struct
import unittest

EVIDENCE = os.environ.get('BIGSURF_INTERPOLATION_PROFILE_EVIDENCE')


@unittest.skipUnless(EVIDENCE, 'set interpolation profile evidence root')
class InterpolationProfile(unittest.TestCase):
    def test_control_oracles_and_corpus(self):
        root = Path(EVIDENCE)
        # Literal half encodings for midpoint, negative and subnormal controls.
        controls = {'linear': [0x3c00, 0x3c01, 0xbc01, 0],
                    'arithmetic': [0x3e01, 0x3e02, 0xbe02, 1],
                    'uniform': [0x3c00, 0x3c02, 0xbc02, 0],
                    'flat': [0x3c00, 0x3c02, 0xbc02, 0]}
        for mode, bits in controls.items():
            name = 'interpolation-profile-'+mode
            expected = struct.pack('<4H', *bits)*256
            for path in [root/'native-interpolation/outputs'/(name+'.bin'),
                         root/'cpu-interpolation'/(name+'.bin'),
                         root/'intel-interpolation'/('direct-nir-'+name+'.bin')]:
                self.assertEqual(path.read_bytes(), expected)
        for backend, count in [('cpu', 221), ('intel', 223)]:
            rows = json.loads((root/(backend+'-interpolation')/'results.json').read_text())['cases']
            self.assertEqual(len(rows), count)
            self.assertTrue(all(r['exit'] == 0 and r['matches_oracle'] for r in rows))
            self.assertEqual({r['id'] for r in rows if not r['pass']}, {'float-strict-sign', 'half-strict-sign'})

    def test_all_captured_scene_graphs(self):
        root = Path(EVIDENCE)
        for backend in ['cpu', 'intel']:
            directory = root/('scenes-interpolation-'+backend)
            rows = json.loads((directory/'results.json').read_text())['runs']
            self.assertEqual(len(rows), 11)
            self.assertTrue(all(r['pass'] and r['exit'] == 0 for r in rows))
            for row in rows:
                report = json.loads((directory/row['scene']/'results.json').read_text())
                self.assertEqual(report['interpolation_profile'], 'apple-g13')
                self.assertEqual(report['different_bytes'], 0)
                passes = [p['report'] for p in report['passes']] if 'passes' in report else [report]
                self.assertTrue(all(p['different_defined_bytes'] == 0 for p in passes))
                self.assertTrue(all(r['exit'] == 0 for p in passes for r in p['runs']))

    def test_sensitive_probe_residuals_remain_visible(self):
        root = Path(EVIDENCE)
        expected = {'cpu': [16, 739, 14, 656, 1510, 16],
                    'intel': [2, 721, 10, 348, 1101, 2]}
        for backend in ['cpu', 'intel']:
            directory = root/('interpolation-probes-'+backend)
            rows = json.loads((directory/'results.json').read_text())['runs']
            self.assertEqual([r['probe'] for r in rows], ['uv', 'uv_width', 'coverage', 'float-x', 'float-y', 'strict-half'])
            self.assertEqual([r['different_bytes'] for r in rows], expected[backend])
            for row in rows:
                self.assertEqual(row['exit'], 0)
                native = (root/row['parent']/'native-0.rgba16').read_bytes()
                actual = (directory/row['probe']/backend/'ca-transformed-17.rgba16').read_bytes()
                self.assertEqual(hashlib.sha256(native).hexdigest(), row['native_sha256'])
                self.assertEqual(hashlib.sha256(actual).hexdigest(), row['actual_sha256'])
                self.assertEqual(len(actual), len(native))
                self.assertEqual(sum(a != b for a, b in zip(actual, native)), row['different_bytes'])

    def test_artifact_integrity(self):
        root = Path(EVIDENCE)
        report = json.loads((root/'interpolation-profile-stage.json').read_text())
        for name, digest in report['artifacts'].items():
            self.assertEqual(hashlib.sha256((root/name).read_bytes()).hexdigest(), digest)


if __name__ == '__main__':
    unittest.main()
