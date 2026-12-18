"""Explicit imageblock layout, cross-thread visibility and workgroup isolation."""
import json
import os
from pathlib import Path
import struct
import unittest

EVIDENCE=os.environ.get('BIGSURF_IMAGEBLOCK_EVIDENCE')

@unittest.skipUnless(EVIDENCE,'set imageblock evidence root')
class ImageblockRoundtrip(unittest.TestCase):
    def test_rectangular_layouts_and_group_isolation(self):
        root=Path(EVIDENCE)
        matrix=json.loads((root/'matrix-imageblock-roundtrip/matrix.json').read_text())
        cases=json.loads((root/'native-imageblock-roundtrip/cases.json').read_text())['cases']
        expected=struct.pack('<512f',*(v for group in range(2) for local in range(64)
                                      for v in [group*100+(local^63),-(local^63),0.25,1]))
        for width,height in [(8,8),(16,4),(4,16)]:
            name=f'imageblock-roundtrip-{width}x{height}'
            case=next(c for c in cases if c['id']==name)
            self.assertEqual(case['imageblock'],dict(width=width,height=height))
            self.assertEqual(case['constants'],{'0':width})
            self.assertEqual((case['threads'],case['group']),(128,64))
            for backend,path in [('native',root/'native-imageblock-roundtrip/outputs'/(name+'.bin')),
                                 ('cpu',root/'cpu-imageblock-roundtrip'/(name+'.bin')),
                                 ('intel',root/'intel-imageblock-roundtrip'/('direct-nir-'+name+'.bin'))]:
                self.assertEqual(path.read_bytes(),expected)
                self.assertIn(name,matrix['operations']['air:air.imageblock_data']['passing_semantic_cases'][backend])

    def test_geometry_is_required_and_bounded(self):
        root=Path(EVIDENCE)
        for backend in ['cpu','intel']:
            rows=json.loads((root/('imageblock-negatives-'+backend)/'results.json').read_text())
            self.assertEqual([r['id'] for r in rows],['missing','zero','oversize'])
            for row in rows:
                self.assertEqual(row['exit'],2);self.assertFalse(row['output_exists'])
                self.assertIn('imageblock requires positive geometry within 64 KiB',row['stderr'])

    def test_corpus_and_desktop_regressions(self):
        root=Path(EVIDENCE)
        for backend,count in [('cpu',337),('intel',339)]:
            report=json.loads((root/(backend+'-imageblock-roundtrip')/'results.json').read_text())
            self.assertEqual(len(report['cases']),count)
            self.assertTrue(all(c['exit']==0 and c['matches_oracle'] for c in report['cases']))
            self.assertEqual({c['id'] for c in report['cases'] if not c['pass']},{'float-strict-sign','half-strict-sign'})
            scenes=json.loads((root/('checkpoint-'+backend+'-imageblock')/'results.json').read_text())['runs']
            self.assertEqual(len(scenes),12)
            for scene in scenes:
                self.assertEqual(scene['different_bytes'],2 if scene['scene']=='perspective' else 0)
                self.assertEqual(scene['pass'],scene['scene']!='perspective')

if __name__=='__main__':unittest.main()
