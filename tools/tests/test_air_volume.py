"""Volume sampling checked against a separable linear-ramp oracle."""
import json
import math
import os
from pathlib import Path
import struct
import unittest

EVIDENCE = os.environ.get('BIGSURF_VOLUME_EVIDENCE')


@unittest.skipUnless(EVIDENCE, 'set volume evaluation directory')
class VolumeSampling(unittest.TestCase):
    def test_separable_volume_oracle(self):
        root = Path(EVIDENCE) / 'native-volume'
        cases = json.loads((root / 'cases.json').read_text())['cases']
        cases = [c for c in cases if c['id'].startswith('volume-sample-')]
        self.assertEqual(len(cases), 16)
        for case in cases:
            precision, filtering, level = case['id'].split('-')[2:]
            level = int(level)
            texture = case['textures'][0]
            self.assertEqual((texture['type'], texture['width'], texture['height'], texture['depth']), ('3d', 4, 4, 8))
            paths = [texture['input']] + texture['mip_inputs']
            self.assertEqual(len(paths), 4)
            for mip, name in enumerate(paths):
                width, height, depth = [max(1, size // 2 ** mip) for size in (4, 4, 8)]
                wanted = bytearray()
                for z in range(depth):
                    for y in range(height):
                        for x in range(width):
                            wanted.extend(struct.pack('<4e', (x + 1) / 8, (y + 1) / 8, (z + 1) / 16, (x + 2 * y + 3 * z + mip * 8) / 64))
                self.assertEqual(wanted, (root / name).read_bytes())
            coordinates = list(struct.iter_unpack('<4f', (root / case['buffers'][0]['input']).read_bytes()))
            self.assertEqual(len(coordinates), 512)
            sizes = [max(1, size // 2 ** level) for size in (4, 4, 8)]
            expected = bytearray()
            seen_z = set()
            for u, v, w, lod in coordinates:
                self.assertEqual(lod, level)
                indices = []
                for coordinate, size in zip((u, v, w), sizes):
                    value = math.floor(coordinate * size) if filtering == 'nearest' else coordinate * size - 0.5
                    indices.append(max(0, min(size - 1, value)))
                x, y, z = indices
                seen_z.add(z)
                expected.extend(struct.pack('<4e', (x + 1) / 8, (y + 1) / 8, (z + 1) / 16, (x + 2 * y + 3 * z + level * 8) / 64))
            if filtering == 'nearest':
                self.assertEqual(seen_z, set(range(sizes[2])))
            self.assertEqual(expected, (root / case['expected']).read_bytes())
            self.assertEqual(expected, (root / 'outputs' / (case['id'] + '.bin')).read_bytes())

    def test_complete_backend_runs(self):
        root = Path(EVIDENCE)
        for backend, count in [('cpu', 197), ('intel', 199)]:
            report = json.loads((root / f'{backend}-volume/results.json').read_text())
            self.assertEqual(len(report['cases']), count)
            self.assertTrue(all(c['exit'] == 0 and c['matches_oracle'] for c in report['cases']))
            selected = [c for c in report['cases'] if c['id'].startswith('volume-sample-')]
            self.assertEqual(len(selected), 16)
            self.assertTrue(all(c['pass'] for c in selected))
            self.assertEqual({c['id'] for c in report['cases'] if not c['pass']}, {'float-strict-sign', 'half-strict-sign'})
        matrix = json.loads((root / 'matrix-volume/matrix.json').read_text())
        for op in ('v4f16', 'v4f32'):
            for backend in ('native', 'cpu', 'intel'):
                cases = matrix['operations']['air:air.sample_texture_3d.' + op]['passing_semantic_cases'][backend]
                self.assertEqual(len([c for c in cases if c.startswith('volume-sample-')]), 8)

    def test_depth_and_slice_rejections(self):
        for backend in ('native', 'cpu', 'intel'):
            root = Path(EVIDENCE) / f'{backend}-volume-rejections-v2'
            results = json.loads((root / 'results.json').read_text())
            self.assertEqual({r['case'] for r in results}, {'zero-depth', '2d-depth', 'slice-bytes'})
            for result in results:
                self.assertNotEqual(result['exit'], 0)
                self.assertTrue(result['matched'])
                self.assertFalse(result['output_exists'])
                self.assertIn(result['expected'], (root / (result['case'] + '.stderr')).read_text())


if __name__ == '__main__':
    unittest.main()
