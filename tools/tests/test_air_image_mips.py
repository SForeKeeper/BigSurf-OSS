"""Storage mip selection, preservation, invalid contracts and regressions."""
import json
import os
from pathlib import Path
import struct
import unittest

EVIDENCE = os.environ.get('BIGSURF_IMAGE_MIP_EVIDENCE')


@unittest.skipUnless(EVIDENCE, 'set image mip evidence root')
class ImageMips(unittest.TestCase):
    def test_independent_per_level_oracle(self):
        root = Path(EVIDENCE)
        corpus = root/'native-image-mips'
        cases = [c for c in json.loads((corpus/'cases.json').read_text())['cases'] if c['id'].startswith('image-mips-')]
        self.assertEqual(len(cases), 5)
        shapes = [(17,9),(8,4),(4,2),(2,1),(1,1)]
        for case in cases:
            image = case['storage_image']
            initial = [(corpus/name).read_bytes() for name in [image['input']]+image['mip_inputs']]
            self.assertEqual([len(data) for data in initial], [w*h*8 for w,h in shapes])
            expected = [bytearray(data) for data in initial]
            buffers = {b['slot']: (corpus/b['input']).read_bytes() for b in case['buffers']}
            colors = list(struct.iter_unpack('<4f', buffers[0]))
            controls = list(struct.iter_unpack('<4I', buffers[2]))
            self.assertEqual({(x,y,level) for x,y,level,_ in controls},
                             {(x,y,level) for level,(w,h) in enumerate(shapes) for y in range(h) for x in range(w)})
            self.assertEqual(len(controls), 196)
            self.assertGreater(sum(a[2]!=b[2] for a,b in zip(controls, controls[1:])), 20)
            touched = [0]*5
            for (x,y,requested,enabled),color in zip(controls,colors):
                if not enabled:
                    continue
                level = 2 if case['id']=='image-mips-constant-two' else requested
                offset = (y*shapes[level][0]+x)*8
                expected[level][offset:offset+8] = struct.pack('<4e', *color)
                touched[level] += 1
            if case['id']=='image-mips-constant-two':
                self.assertEqual([i for i,n in enumerate(touched) if n], [2])
                for i in [0,1,3,4]:self.assertEqual(expected[i], initial[i])
            else:
                self.assertTrue(all(touched))
                self.assertTrue(all(touched[i]<shapes[i][0]*shapes[i][1] for i in range(4)))
            raw = b''.join(expected)
            for path in [corpus/case['expected'], corpus/'outputs'/(case['id']+'.bin'),
                         root/'cpu-image-mips'/(case['id']+'.bin'), root/'intel-image-mips'/('direct-nir-'+case['id']+'.bin')]:
                self.assertEqual(path.read_bytes(), raw, str(path))

    def test_invalid_resource_contracts(self):
        root = Path(EVIDENCE)
        for backend in ['cpu','intel']:
            rows = json.loads((root/('image-mip-negatives-'+backend)/'results.json').read_text())
            self.assertEqual({r['case'] for r in rows}, {'missing-image','wrong-slot','out-of-range-constant','mip-count','mip-size'})
            for row in rows:
                self.assertEqual(row['exit'], 2)
                self.assertFalse(row['output_exists'])
                self.assertIn('storage', row['stderr'])
                if row['case']=='out-of-range-constant':self.assertIn('outside configured chain', row['stderr'])

    def test_full_runs_and_semantic_claims(self):
        root = Path(EVIDENCE)
        for backend,count in [('cpu',279),('intel',281)]:
            rows = json.loads((root/(backend+'-image-mips')/'results.json').read_text())['cases']
            self.assertEqual(len(rows),count)
            self.assertTrue(all(r['exit']==0 and r['matches_oracle'] for r in rows))
            self.assertEqual({r['id'] for r in rows if not r['pass']}, {'float-strict-sign','half-strict-sign'})
        matrix = json.loads((root/'matrix-image-mips/matrix.json').read_text())
        for precision,scalar in [('float','f32'),('half','f16')]:
            for coord,prefix in [('u32',''),('u16','i16.')]:
                row = matrix['operations']['air:air.write_texture_2d.'+prefix+'v4'+scalar]
                names = {f'image-mips-{precision}-{coord}'}
                if (precision,coord)==('float','u32'):names.add('image-mips-constant-two')
                for backend in ['native','cpu','intel']:self.assertTrue(names.issubset(row['passing_semantic_cases'][backend]))

    def test_captured_scene_regressions(self):
        root = Path(EVIDENCE)
        for backend in ['cpu','intel']:
            directory = root/('scenes-image-mips-'+backend)
            rows = json.loads((directory/'results.json').read_text())['runs']
            self.assertEqual(len(rows),11)
            for row in rows:
                report = json.loads((directory/row['scene']/'results.json').read_text())
                self.assertTrue(report['pass'])
                passes = [p['report'] for p in report['passes']] if 'passes' in report else [report]
                self.assertTrue(all(p['different_defined_bytes']==0 for p in passes))
            report = json.loads((root/('perspective-'+backend+'-image-mips')/'results.json').read_text())
            self.assertFalse(report['pass'])
            self.assertEqual(report['different_bytes'],2)
            self.assertTrue(all(r['exit']==0 for p in report['passes'] for r in p['report']['runs']))
