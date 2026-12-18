"""Direct reads use every texel, both coordinate widths, and exact half output."""
import json
import os
from pathlib import Path
import struct
import unittest

EVIDENCE = os.environ.get('BIGSURF_TEXTURE_READ_EVIDENCE')


@unittest.skipUnless(EVIDENCE, 'set texture read evaluation directory')
class TextureRead(unittest.TestCase):
    def test_texel_oracle_and_boundaries(self):
        root = Path(EVIDENCE) / 'native-texture-read'
        cases = json.loads((root / 'cases.json').read_text())['cases']
        selected = [c for c in cases if c['id'].startswith('texture-read-')]
        self.assertEqual(len(selected), 8)
        for case in selected:
            texture = case['textures'][0]
            width, height = texture['width'], texture['height']
            self.assertEqual((width, height), (7, 5))
            data = (root / texture['input']).read_bytes()
            if texture['format'] == 'rgba16float':
                texels = [data[i:i + 8] for i in range(0, len(data), 8)]
                words = set(struct.unpack('<140H', data))
                self.assertTrue({0, 0x8000, 1, 0x8001, 0x400, 0x7bff, 0xc000} <= words)
            else:
                texels = [struct.pack('<4e', *(v / 255 for v in data[i:i + 4])) for i in range(0, len(data), 4)]
            expected = bytearray()
            seen = set()
            for pixel in range(512):
                y, x = divmod(pixel, 64)
                column = (3 * x + 5) % width
                row = (5 * y + x + 2) % height
                seen.add((row, column))
                expected.extend(texels[row * width + column])
            self.assertEqual(len(seen), 35)
            self.assertEqual(expected, (root / case['expected']).read_bytes())
            self.assertEqual(expected, (root / 'outputs' / (case['id'] + '.bin')).read_bytes())

    def test_execution_and_operation_coverage(self):
        root = Path(EVIDENCE)
        for backend, count in [('cpu', 159), ('intel', 161)]:
            report = json.loads((root / f'{backend}-texture-read/results.json').read_text())
            self.assertEqual(len(report['cases']), count)
            self.assertTrue(all(c['exit'] == 0 and c['matches_oracle'] for c in report['cases']))
            cases = [c for c in report['cases'] if c['id'].startswith('texture-read-')]
            self.assertEqual(len(cases), 8)
            self.assertTrue(all(c['pass'] for c in cases))
            self.assertEqual({c['id'] for c in report['cases'] if not c['pass']}, {'float-strict-sign', 'half-strict-sign'})
        matrix = json.loads((root / 'matrix-texture-read/matrix.json').read_text())
        operations = ['get_width_texture_2d', 'get_height_texture_2d']
        operations += ['read_texture_2d.' + suffix for suffix in ('v4f16', 'v4f32', 'i16.v4f16', 'i16.v4f32')]
        for op in operations:
            record = matrix['operations']['air:air.' + op]['passing_semantic_cases']
            for backend in ('native', 'cpu', 'intel'):
                self.assertTrue(any(case.startswith('texture-read-') for case in record[backend]))


if __name__ == '__main__':
    unittest.main()
