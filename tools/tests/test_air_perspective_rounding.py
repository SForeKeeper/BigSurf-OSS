"""Perspective half conversion: passing controls and explicit unresolved gates."""
import hashlib
import json
import os
from pathlib import Path
import struct
import unittest

EVIDENCE = os.environ.get('BIGSURF_PERSPECTIVE_ROUNDING_EVIDENCE')


@unittest.skipUnless(EVIDENCE, 'set perspective rounding evidence root')
class PerspectiveRounding(unittest.TestCase):
    def test_native_boundary_oracles_and_portable_controls(self):
        root = Path(EVIDENCE)
        rtz = [0x3c00, 0x3c01, 0xbc01, 0]
        rne = [0x3c00, 0x3c02, 0xbc02, 0]
        arithmetic = [0x3e01, 0x3e02, 0xbe02, 1]
        controls = {'perspective': rtz, 'perspective_arithmetic': arithmetic,
                    'perspective_select_varying': rtz, 'perspective_select_uniform': rne,
                    'perspective_loop_0': rne, 'perspective_loop_1': arithmetic,
                    'perspective_select_math_varying': rtz,
                    'perspective_select_math_uniform': arithmetic,
                    'perspective_mixed': [0x3c02, 0x3e00, 0x3c02, 0xbc01],
                    'perspective_select_mixed': [0x3c02, 0x3e00, 0x3c02, 0xbc01]}
        for mode, bits in controls.items():
            name = 'interpolation-profile-' + mode
            expected = struct.pack('<4H', *bits) * 256
            native = root/'native-perspective-demand/outputs'/(name+'.bin')
            self.assertEqual(native.read_bytes(), expected)
            for backend, prefix in [('cpu', ''), ('intel', 'direct-nir-')]:
                directory = root/(backend+'-perspective-demand-v3')
                actual = (directory/(prefix+name+'.bin')).read_bytes()
                self.assertEqual(actual, expected)

    def test_full_corpus_keeps_failures_visible(self):
        root = Path(EVIDENCE)
        gaps = set()
        for backend, count in [('cpu', 248), ('intel', 250)]:
            report = json.loads((root/(backend+'-perspective-demand-v3')/'results.json').read_text())
            self.assertFalse(report['pass'])
            rows = report['cases']
            self.assertEqual(len(rows), count)
            self.assertTrue(all(row['exit'] == 0 for row in rows))
            self.assertEqual({r['id'] for r in rows if not r['matches_oracle']}, gaps)
            self.assertEqual({r['id'] for r in rows if not r['pass']},
                             gaps | {'float-strict-sign', 'half-strict-sign'})

    def test_scene_outputs_and_retained_perspective_gap(self):
        root = Path(EVIDENCE)
        expected = (root/'perspective-bundle-v2/expected.bgra').read_bytes()
        for backend in ['cpu', 'intel']:
            directory = root/('scenes-perspective-demand-'+backend+'-v3')
            scenes = json.loads((directory/'results.json').read_text())['runs']
            self.assertEqual(len(scenes), 11)
            for scene in scenes:
                report = json.loads((directory/scene['scene']/'results.json').read_text())
                self.assertTrue(report['pass'])
                self.assertEqual(report['different_bytes'], 0)
                passes = [p['report'] for p in report['passes']] if 'passes' in report else [report]
                self.assertTrue(all(p['different_defined_bytes'] == 0 for p in passes))
            directory = root/('perspective-'+backend+'-demand-v3')
            report = json.loads((directory/'results.json').read_text())
            self.assertFalse(report['pass'])
            self.assertEqual(report['different_bytes'], 2)
            rows = report['passes'][0]['report']['runs']
            self.assertEqual(len(rows), 2)
            self.assertTrue(all(r['exit'] == 0 for r in rows))
            actual = (directory/'encoder-17'/(rows[-1]['id']+'.bgra')).read_bytes()
            self.assertEqual(len(actual), len(expected))
            self.assertEqual([(i//4%256, i//1024, i%4, a, b)
                              for i, (a, b) in enumerate(zip(expected, actual)) if a != b],
                             [(82, 26, 2, 120, 119), (24, 116, 2, 9, 8)])

    def test_provenance(self):
        root = Path(EVIDENCE)
        report = json.loads((root/'perspective-demand-stage.json').read_text())
        self.assertFalse(report['n3_acceptance'])
        for name, digest in report['artifacts'].items():
            self.assertEqual(hashlib.sha256((root/name).read_bytes()).hexdigest(), digest)


if __name__ == '__main__':
    unittest.main()
