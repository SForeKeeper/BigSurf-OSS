"""1D array layer selection and spatial filtering with an affine oracle."""
import json
import math
import os
from pathlib import Path
import struct
import unittest

EVIDENCE = os.environ.get('BIGSURF_LINE_TEXTURE_EVIDENCE')


@unittest.skipUnless(EVIDENCE, 'set line texture evaluation directory')
class LineTexture(unittest.TestCase):
    def test_layer_and_filter_oracle(self):
        root = Path(EVIDENCE) / 'native-line'
        cases = json.loads((root / 'cases.json').read_text())['cases']
        cases = [c for c in cases if c['id'].startswith('line-sample-')]
        self.assertEqual(len(cases), 8)
        for case in cases:
            precision, kind, filtering = case['id'].split('-')[2:]
            layers = 3 if kind == 'array' else 1
            texture = case['textures'][0]
            self.assertEqual((texture['width'], texture['height'], texture['layers']), (8, 1, layers))
            self.assertEqual(texture['type'], '1d-array' if kind == 'array' else '1d')
            source = bytearray()
            for layer in range(layers):
                for x in range(8):
                    source.extend(struct.pack('<4e', x / 16, layer / 4, (x + layer) / 32, (7 - x + layer) / 16))
            self.assertEqual(source, (root / texture['input']).read_bytes())
            expected = bytearray()
            seen = set()
            coordinates = list(struct.iter_unpack('<4f', (root / case['buffers'][0]['input']).read_bytes()))
            self.assertEqual(len(coordinates), 512)
            for u, layer, _, _ in coordinates:
                self.assertEqual(layer, int(layer))
                self.assertTrue(0 <= layer < layers)
                seen.add(layer)
                x = math.floor(u * 8) if filtering == 'nearest' else u * 8 - 0.5
                x = max(0, min(7, x))
                expected.extend(struct.pack('<4e', x / 16, layer / 4, (x + layer) / 32, (7 - x + layer) / 16))
            self.assertEqual(seen, set(range(layers)))
            self.assertEqual(expected, (root / case['expected']).read_bytes())
            self.assertEqual(expected, (root / 'outputs' / (case['id'] + '.bin')).read_bytes())

    def test_backends_and_desktop_signatures(self):
        root = Path(EVIDENCE)
        for backend, count in [('cpu', 205), ('intel', 207)]:
            report = json.loads((root / f'{backend}-line/results.json').read_text())
            self.assertEqual(len(report['cases']), count)
            self.assertTrue(all(c['exit'] == 0 and c['matches_oracle'] for c in report['cases']))
            selected = [c for c in report['cases'] if c['id'].startswith('line-sample-')]
            self.assertEqual(len(selected), 8)
            self.assertTrue(all(c['pass'] for c in selected))
            self.assertEqual({c['id'] for c in report['cases'] if not c['pass']}, {'float-strict-sign', 'half-strict-sign'})
        matrix = json.loads((root / 'matrix-line/matrix.json').read_text())
        for suffix in ('', '_array'):
            for backend in ('native', 'cpu', 'intel'):
                cases = matrix['operations']['air:air.sample_texture_1d' + suffix + '.v4f32']['passing_semantic_cases'][backend]
                self.assertEqual(len([c for c in cases if c.startswith('line-sample-')]), 2)

    def test_invalid_shape_layers_and_mips(self):
        for backend in ('native', 'cpu', 'intel'):
            root = Path(EVIDENCE) / f'{backend}-line-rejections'
            results = json.loads((root / 'results.json').read_text())
            self.assertEqual({r['case'] for r in results}, {'zero-layers', 'plain-layers', 'height', 'layer-bytes', 'mip'})
            for result in results:
                self.assertNotEqual(result['exit'], 0)
                self.assertTrue(result['matched'])
                self.assertFalse(result['output_exists'])
                self.assertIn(result['expected'], (root / (result['case'] + '.stderr')).read_text())


if __name__ == '__main__':
    unittest.main()
