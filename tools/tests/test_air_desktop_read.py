"""Installed QuartzCore read-sampler execution and cross-library attribution."""
import hashlib
import json
import os
from pathlib import Path
import struct
import unittest

EVIDENCE = os.environ.get('BIGSURF_DESKTOP_READ_EVIDENCE')


@unittest.skipUnless(EVIDENCE, 'set desktop read evaluation directory')
class DesktopRead(unittest.TestCase):
    def test_native_texels_and_installed_function(self):
        root = Path(EVIDENCE) / 'native-desktop-read'
        cases = json.loads((root / 'cases.json').read_text())['cases']
        selected = [c for c in cases if c['id'].startswith('desktop-read-surf-')]
        self.assertEqual(len(selected), 2)
        matrix = json.loads((Path(EVIDENCE) / 'matrix-desktop-read/matrix.json').read_text())
        fragment = next(f for f in matrix['functions'] if f['identity'] == 'QuartzCore/air64-13/read_surf_frag')
        vertex = next(f for f in matrix['functions'] if f['name'] == 'fullscreen')
        self.assertEqual(fragment['air_version'], [2, 9])
        self.assertEqual(hashlib.sha256((root / fragment['file']).read_bytes()).hexdigest(), fragment['sha256'])
        self.assertIn('air.get_read_sampler', fragment['inspection']['direct_callees'])
        for case in selected:
            self.assertEqual(case['library'], fragment['library_file'])
            self.assertEqual(case['vertex_library'], vertex['library_file'])
            self.assertIn(case['id'], fragment['cases'])
            self.assertIn(case['id'], vertex['cases'])
            self.assertEqual((root / case['buffers'][0]['input']).read_bytes(), bytes(4))
            source = (root / case['textures'][0]['input']).read_bytes()
            expected = source if case['textures'][0]['format'] == 'rgba16float' else struct.pack('<2048e', *(v / 255 for v in source))
            self.assertEqual(len(expected), 4096)
            self.assertEqual(expected, (root / case['expected']).read_bytes())
            self.assertEqual(expected, (root / 'outputs' / (case['id'] + '.bin')).read_bytes())

    def test_backends_and_read_sampler_claim(self):
        root = Path(EVIDENCE)
        names = {'desktop-read-surf-rgba8unorm', 'desktop-read-surf-rgba16float'}
        for backend, count in [('cpu', 161), ('intel', 163)]:
            report = json.loads((root / f'{backend}-desktop-read/results.json').read_text())
            self.assertEqual(len(report['cases']), count)
            self.assertTrue(all(c['exit'] == 0 and c['matches_oracle'] for c in report['cases']))
            self.assertEqual({c['id'] for c in report['cases'] if c['pass'] and c['id'] in names}, names)
            self.assertEqual({c['id'] for c in report['cases'] if not c['pass']}, {'float-strict-sign', 'half-strict-sign'})
        matrix = json.loads((root / 'matrix-desktop-read/matrix.json').read_text())
        for backend in ('native', 'cpu', 'intel'):
            self.assertTrue(names <= set(matrix['operations']['air:air.get_read_sampler']['passing_semantic_cases'][backend]))


if __name__ == '__main__':
    unittest.main()
