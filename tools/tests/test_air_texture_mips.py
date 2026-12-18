"""Odd-sized mip chains, exact desktop reads and malformed resource rejection."""
import json
import os
from pathlib import Path
import struct
import unittest

EVIDENCE = os.environ.get('BIGSURF_TEXTURE_MIP_EVIDENCE')


@unittest.skipUnless(EVIDENCE, 'set texture mip evaluation directory')
class TextureMips(unittest.TestCase):
    def test_independent_level_contents(self):
        root = Path(EVIDENCE) / 'native-desktop-mips'
        cases = json.loads((root / 'cases.json').read_text())['cases']
        cases = [c for c in cases if c['id'].startswith('desktop-read-mip-')]
        self.assertEqual(len(cases), 8)
        for case in cases:
            texture = case['textures'][0]
            self.assertEqual((texture['width'], texture['height']), (67, 17))
            inputs = [texture['input']] + texture['mip_inputs']
            self.assertEqual(len(inputs), 7)
            level, = struct.unpack('<I', (root / case['buffers'][0]['input']).read_bytes())
            self.assertIn(level, (0, 1, 2, 6))
            width, height = max(1, 67 // 2 ** level), max(1, 17 // 2 ** level)
            self.assertEqual((case['width'], case['height']), (width, height))
            for mip, name in enumerate(inputs):
                count = max(1, 67 // 2 ** mip) * max(1, 17 // 2 ** mip)
                data = (root / name).read_bytes()
                if texture['format'] == 'rgba16float':
                    wanted = struct.pack('<' + 'e' * (count * 4), *[((i * 3 + channel) % 65 - 32) / 8 + mip * 8 for i in range(count) for channel in range(4)])
                else:
                    wanted = bytes((i * 37 + channel * 61 + mip * 19) % 256 for i in range(count) for channel in range(4))
                self.assertEqual(data, wanted)
            source = (root / inputs[level]).read_bytes()
            expected = source if texture['format'] == 'rgba16float' else struct.pack('<' + 'e' * len(source), *(v / 255 for v in source))
            self.assertEqual(expected, (root / case['expected']).read_bytes())
            self.assertEqual(expected, (root / 'outputs' / (case['id'] + '.bin')).read_bytes())

    def test_complete_backend_runs(self):
        root = Path(EVIDENCE)
        for backend, count in [('cpu', 169), ('intel', 171)]:
            report = json.loads((root / f'{backend}-desktop-mips/results.json').read_text())
            self.assertEqual(len(report['cases']), count)
            self.assertTrue(all(c['exit'] == 0 and c['matches_oracle'] for c in report['cases']))
            selected = [c for c in report['cases'] if c['id'].startswith('desktop-read-mip-')]
            self.assertEqual(len(selected), 8)
            self.assertTrue(all(c['pass'] for c in selected))
            self.assertEqual({c['id'] for c in report['cases'] if not c['pass']}, {'float-strict-sign', 'half-strict-sign'})
        matrix = json.loads((root / 'matrix-desktop-mips/matrix.json').read_text())
        for backend in ('native', 'cpu', 'intel'):
            cases = matrix['operations']['air:air.read_texture_2d.v4f16']['passing_semantic_cases'][backend]
            self.assertEqual(len([c for c in cases if c.startswith('desktop-read-mip-')]), 8)

    def test_malformed_chain_rejections(self):
        for backend in ('native', 'cpu', 'intel'):
            root = Path(EVIDENCE) / f'{backend}-mip-rejections'
            results = json.loads((root / 'results.json').read_text())
            self.assertEqual({r['case'] for r in results}, {'mip-count', 'mip-bytes'})
            self.assertTrue(all(r['exit'] != 0 and r['matched'] and not r['output_exists'] for r in results))
            for result in results:
                path = root / result['case'] / 'stderr.txt' if backend == 'native' else root / (result['case'] + '.stderr')
                message = 'mip count' if result['case'] == 'mip-count' else 'texture byte'
                self.assertIn(message, path.read_text())


if __name__ == '__main__':
    unittest.main()
