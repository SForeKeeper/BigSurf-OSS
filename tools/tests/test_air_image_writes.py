"""Sparse storage-image writes, binding refusals, and desktop regressions."""
import json
import os
from pathlib import Path
import struct
import unittest

EVIDENCE = os.environ.get('BIGSURF_IMAGE_WRITE_EVIDENCE')


@unittest.skipUnless(EVIDENCE, 'set image write evidence root')
class ImageWrites(unittest.TestCase):
    def test_sparse_texels_and_canaries(self):
        root = Path(EVIDENCE)
        corpus = root/'native-image-writes'
        cases = json.loads((corpus/'cases.json').read_text())['cases']
        selected = [c for c in cases if c['id'].startswith('image-write-')]
        self.assertEqual(len(selected), 4)
        for case in selected:
            image = case['storage_image']
            self.assertEqual((image['slot'], image['width'], image['height'], image['format']), (3, 17, 9, 'rgba16float'))
            source = next(b for b in case['buffers'] if b['slot'] == 0)
            colors = list(struct.iter_unpack('<4f', (corpus/source['input']).read_bytes()))
            initial = (corpus/image['input']).read_bytes()
            expected = bytearray(initial)
            changed = preserved = 0
            for y in range(9):
                for x in range(17):
                    offset = (y*17+x)*8
                    if (x+2*y) % 3:
                        expected[offset:offset+8] = struct.pack('<4e', *colors[y*17+x])
                        changed += 1
                    else:
                        preserved += 1
            self.assertEqual((changed, preserved), (102, 51))
            for path in [corpus/case['expected'], corpus/'outputs'/(case['id']+'.bin'),
                         root/'cpu-image-writes-v3'/(case['id']+'.bin'),
                         root/'intel-image-writes-v2'/('direct-nir-'+case['id']+'.bin')]:
                self.assertEqual(path.read_bytes(), expected, str(path))

    def test_missing_binding_and_mip_refusals(self):
        root = Path(EVIDENCE)
        for backend in ['cpu', 'intel']:
            rows = json.loads((root/('image-write-negatives-'+backend)/'results.json').read_text())
            self.assertEqual({r['case'] for r in rows}, {'missing-image', 'wrong-slot', 'nonzero-mip'})
            for row in rows:
                self.assertEqual(row['exit'], 2)
                self.assertFalse(row['output_exists'])
                self.assertIn('nonzero mip' if row['case']=='nonzero-mip' else 'storage', row['stderr'])

    def test_full_execution_and_explicit_signatures(self):
        root = Path(EVIDENCE)
        for backend, version, count in [('cpu', 'v3', 274), ('intel', 'v2', 276)]:
            report = json.loads((root/(backend+'-image-writes-'+version)/'results.json').read_text())
            self.assertEqual(len(report['cases']), count)
            self.assertTrue(all(r['exit']==0 and r['matches_oracle'] for r in report['cases']))
            self.assertEqual({r['id'] for r in report['cases'] if not r['pass']}, {'float-strict-sign', 'half-strict-sign'})
        matrix = json.loads((root/'matrix-image-writes/matrix.json').read_text())
        for precision, scalar in [('float','f32'), ('half','f16')]:
            for coord, prefix in [('u32',''), ('u16','i16.')]:
                key = 'air:air.write_texture_2d.'+prefix+'v4'+scalar
                name = f'image-write-{precision}-{coord}'
                for backend in ['native','cpu','intel']:
                    self.assertIn(name, matrix['operations'][key]['passing_semantic_cases'][backend])

    def test_captured_scenes_and_precision_gap(self):
        root = Path(EVIDENCE)
        for backend in ['cpu', 'intel']:
            directory = root/('scenes-image-writes-'+backend)
            rows = json.loads((directory/'results.json').read_text())['runs']
            self.assertEqual(len(rows), 11)
            for row in rows:
                report = json.loads((directory/row['scene']/'results.json').read_text())
                self.assertTrue(report['pass'])
                passes = [p['report'] for p in report['passes']] if 'passes' in report else [report]
                self.assertTrue(all(p['different_defined_bytes']==0 for p in passes))
            report = json.loads((root/('perspective-'+backend+'-image-writes')/'results.json').read_text())
            self.assertFalse(report['pass'])
            self.assertEqual(report['different_bytes'], 2)
            self.assertTrue(all(r['exit']==0 for p in report['passes'] for r in p['report']['runs']))
