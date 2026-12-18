"""Attachment-backed implicit tile execution, lifecycle and admission."""
import json
import os
from pathlib import Path
import struct
import unittest
ROOT=os.environ.get('BIGSURF_IMPLICIT_TILE_ROOT')

@unittest.skipUnless(ROOT,'set implicit tile evaluation root')
class ImplicitTile(unittest.TestCase):
    def test_attachment_persistence(self):
        root=Path(ROOT)
        for count in [1,2]:
            expected=[]
            for y in range(32):
                for x in range(32):
                    value=[(x+2*y+3*c)/32 for c in range(4)]
                    for _ in range(count):value=[value[1]+(x%16)/32,value[2]+(y%16)/32,value[3]+0.125,value[0]+0.25]
                    expected.extend(value)
            raw=struct.pack('<4096e',*expected);name=f'implicit-tile-{count}'
            for path in [root/'native-implicit-tile/outputs'/(name+'.bin'),root/'cpu-implicit-tile'/(name+'.bin'),root/'intel-implicit-tile'/('direct-nir-'+name+'.bin')]:
                self.assertEqual(path.read_bytes(),raw,str(path))

    def test_admission(self):
        for backend in ['cpu','intel']:
            rows=json.loads((Path(ROOT)/'implicit-imageblock-contract'/('negatives-'+backend)/'results.json').read_text())
            self.assertEqual([r['id'] for r in rows],['missing-tile','wrong-format','partial-tile','zero-passes','wrong-group'])
            for r in rows:
                self.assertEqual(r['exit'],2);self.assertFalse(r['output_exists'])
                self.assertIn('implicit',r['stderr'])

    def test_corpus_and_scenes(self):
        for backend,count in [('cpu',345),('intel',347)]:
            rows=json.loads((Path(ROOT)/(backend+'-implicit-tile')/'results.json').read_text())['cases']
            self.assertEqual(len(rows),count);self.assertTrue(all(r['exit']==0 and r['matches_oracle'] for r in rows))
            self.assertEqual({r['id'] for r in rows if not r['pass']},{'float-strict-sign','half-strict-sign'})
            scenes=json.loads((Path(ROOT)/('checkpoint-'+backend+'-implicit-tile')/'results.json').read_text())['runs']
            self.assertEqual(len(scenes),12)
            for r in scenes:self.assertEqual(r['different_bytes'],2 if r['scene']=='perspective' else 0)

    def test_explicit_operation_credit(self):
        matrix=json.loads((Path(ROOT)/'matrix-implicit-tile/matrix.json').read_text())
        for op in ['load','store']:
            credit=matrix['operations'][f'air:air.{op}.implicit_imageblock.v4f16']['passing_semantic_cases']
            for backend in ['native','cpu','intel']:
                for count in [1,2]:self.assertIn(f'implicit-tile-{count}',credit[backend])

if __name__=='__main__':unittest.main()
