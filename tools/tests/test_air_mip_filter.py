"""Fractional mip selection/interpolation and runtime sampler contracts."""
from fractions import Fraction
import json
import os
from pathlib import Path
import struct
import unittest

EVIDENCE = os.environ.get('BIGSURF_MIP_FILTER_EVIDENCE')


@unittest.skipUnless(EVIDENCE, 'set mip filter evaluation directory')
class MipFilter(unittest.TestCase):
    def test_rational_level_oracle(self):
        root = Path(EVIDENCE) / 'native-mip-filter'
        cases = json.loads((root / 'cases.json').read_text())['cases']
        cases = [c for c in cases if c['id'].startswith('mip-filter-')]
        self.assertEqual(len(cases), 12)
        for case in cases:
            precision, mip, mode = case['id'].split('-')[2:]
            texture = case['textures'][0]
            colors = []
            for level, name in enumerate([texture['input']] + texture['mip_inputs']):
                data = (root / name).read_bytes()
                self.assertEqual(data, data[:8] * (max(1, 8 >> level) * max(1, 4 >> level)))
                colors.append([Fraction(v) for v in struct.unpack('<4e', data[:8])])
            self.assertEqual(len(colors), 4)
            self.assertEqual(len({tuple(c) for c in colors}), 4)
            lods = [Fraction(v) for v in struct.unpack('<16f', (root / case['buffers'][0]['input']).read_bytes())]
            low, high = (1, 2) if mode == 'clamped' else (0, 3)
            if mode == 'constexpr':
                self.assertEqual(case['samplers'], [])
                self.assertEqual(case['fragment'], f'mip_const_{precision}_{mip}')
            else:
                sampler = case['samplers'][0]
                self.assertEqual((sampler['mip_filter'], sampler['min_lod'], sampler['max_lod']), (mip, low, high))
            row = bytearray()
            for x in range(64):
                lod = min(Fraction(high), max(Fraction(low), lods[x % 16]))
                if mip == 'nearest':
                    result = colors[min(range(4), key=lambda i: abs(i - lod))]
                else:
                    result = [sum(max(Fraction(0), 1 - abs(level - lod)) * color[channel] for level, color in enumerate(colors)) for channel in range(4)]
                row.extend(struct.pack('<4e', *map(float, result)))
            expected = row * 8
            self.assertEqual(expected, (root / case['expected']).read_bytes())
            self.assertEqual(expected, (root / 'outputs' / (case['id'] + '.bin')).read_bytes())

    def test_backend_execution(self):
        root = Path(EVIDENCE)
        for backend, count in [('cpu', 181), ('intel', 183)]:
            report = json.loads((root / f'{backend}-mip-filter/results.json').read_text())
            self.assertEqual(len(report['cases']), count)
            self.assertTrue(all(c['exit'] == 0 and c['matches_oracle'] for c in report['cases']))
            selected = [c for c in report['cases'] if c['id'].startswith('mip-filter-')]
            self.assertEqual(len(selected), 12)
            self.assertTrue(all(c['pass'] for c in selected))
            self.assertEqual({c['id'] for c in report['cases'] if not c['pass']}, {'float-strict-sign', 'half-strict-sign'})
        matrix = json.loads((root / 'matrix-mip-filter/matrix.json').read_text())
        for op in ('v4f16', 'v4f32'):
            for backend in ('native', 'cpu', 'intel'):
                cases = matrix['operations']['air:air.sample_texture_2d.' + op]['passing_semantic_cases'][backend]
                self.assertEqual(len([c for c in cases if c.startswith('mip-filter-')]), 6)

    def test_bad_sampler_rejections(self):
        for backend in ('native', 'cpu', 'intel'):
            root = Path(EVIDENCE) / f'{backend}-sampler-rejections'
            results = json.loads((root / 'results.json').read_text())
            self.assertEqual({r['case'] for r in results}, {'filter', 'negative', 'reversed'})
            for result in results:
                self.assertNotEqual(result['exit'], 0)
                self.assertTrue(result['matched'])
                self.assertFalse(result['output_exists'])
                self.assertIn(result['expected'], (root / (result['case'] + '.stderr')).read_text())


if __name__ == '__main__':
    unittest.main()
