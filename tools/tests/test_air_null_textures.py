"""Explicit null identities do not become texture descriptor indices."""
import json
import os
from pathlib import Path
import struct
import unittest

EVIDENCE=os.environ.get('BIGSURF_NULL_TEXTURE_EVIDENCE')
ROOT=Path(__file__).resolve().parents[2]

@unittest.skipUnless(EVIDENCE,'set null texture evidence root')
class NullTextures(unittest.TestCase):
    def test_constructor_predicates_and_claims(self):
        root=Path(EVIDENCE);matrix=json.loads((root/'matrix-null-textures/matrix.json').read_text())
        for dimension in [2,3]:
            name=f'null-texture-{dimension}d'
            expected=struct.pack('<64I',*(dimension*0x1000+i for i in range(64)))
            paths=[root/'native-null-textures/outputs'/(name+'.bin'),
                   root/'cpu-null-textures'/(name+'.bin'),root/'intel-null-textures'/('direct-nir-'+name+'.bin')]
            for path in paths:self.assertEqual(path.read_bytes(),expected)
            operation=matrix['operations'][f'air:air.get_null_texture_{dimension}d']
            for backend in ['native','cpu','intel']:
                self.assertIn(name,operation['passing_semantic_cases'][backend])

    def test_unsupported_access_and_binding_query_refuse(self):
        root=Path(EVIDENCE)/'null-texture-negatives'
        self.assertEqual((root/'negative.metal').read_bytes(),
                         (ROOT/'tools/tests/fixtures/null_texture_refusals.metal').read_bytes())
        for backend in ['cpu','intel']:
            rows=json.loads((root/(backend+'-results.json')).read_text())
            self.assertEqual([r['id'] for r in rows],['null_access','runtime_null'])
            for row,message in zip(rows,['explicit null texture access unsupported',
                                         'runtime texture null query requires binding presence']):
                self.assertEqual(row['exit'],2);self.assertFalse(row['output_exists'])
                self.assertIn(message,row['stderr'])

    def test_corpus_and_scene_regressions(self):
        root=Path(EVIDENCE)
        for backend,count in [('cpu',334),('intel',336)]:
            report=json.loads((root/(backend+'-null-textures')/'results.json').read_text())
            self.assertEqual(len(report['cases']),count)
            self.assertTrue(all(c['exit']==0 and c['matches_oracle'] for c in report['cases']))
            self.assertEqual({c['id'] for c in report['cases'] if not c['pass']},{'float-strict-sign','half-strict-sign'})
            scenes=json.loads((root/('checkpoint-'+backend+'-null-textures')/'results.json').read_text())['runs']
            self.assertEqual(len(scenes),12)
            for scene in scenes:
                self.assertEqual(scene['different_bytes'],2 if scene['scene']=='perspective' else 0)
                self.assertEqual(scene['pass'],scene['scene']!='perspective')

if __name__=='__main__':unittest.main()
