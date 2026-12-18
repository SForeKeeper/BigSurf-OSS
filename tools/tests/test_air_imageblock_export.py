"""Native/CPU/Intel imageblock export field identity and full row pitch."""
import json
import os
from pathlib import Path
import struct
import unittest

EVIDENCE=os.environ.get('BIGSURF_IMAGEBLOCK_EXPORT_EVIDENCE')

@unittest.skipUnless(EVIDENCE,'set imageblock export evidence root')
class ImageblockExport(unittest.TestCase):
    def test_fields_rectangles_and_canaries(self):
        root=Path(EVIDENCE)
        for precision in ['half','float']:
            for width,height in [(8,8),(16,4),(4,16)]:
                name=f'imageblock-export-{precision}-{width}x{height}'
                tw=width*2+4
                expected=[]
                for y in range(8):
                    for x in range(tw):
                        group=0 if x<width+2 else 1
                        sx=x-2-group*width
                        if 3<=y<5 and 0<=sx<width-2:
                            local=(y-3)*width+sx
                            expected.extend([group*100+local,-local,0.25,1])
                        else:expected.extend([-7,13,0.125,1])
                raw=struct.pack('<%df'%len(expected),*expected)
                paths=[root/'native-imageblock-export-v2/outputs'/(name+'.bin'),
                       root/'cpu-imageblock-export-v2'/(name+'.bin'),
                       root/'intel-imageblock-export-v2'/('direct-nir-'+name+'.bin')]
                for path in paths:self.assertEqual(path.read_bytes(),raw,str(path))

    def test_full_corpus(self):
        root=Path(EVIDENCE)
        for backend,count in [('cpu',343),('intel',345)]:
            rows=json.loads((root/(backend+'-imageblock-export-v2')/'results.json').read_text())['cases']
            self.assertEqual(len(rows),count)
            self.assertTrue(all(r['exit']==0 and r['matches_oracle'] for r in rows))
            self.assertEqual({r['id'] for r in rows if not r['pass']},{'float-strict-sign','half-strict-sign'})

    def test_desktop_regressions_and_claims(self):
        root=Path(EVIDENCE)
        matrix=json.loads((root/'matrix-imageblock-export/matrix.json').read_text())
        for backend in ['cpu','intel']:
            rows=json.loads((root/('checkpoint-'+backend+'-imageblock-export')/'results.json').read_text())['runs']
            self.assertEqual(len(rows),12)
            for row in rows:
                self.assertEqual(row['different_bytes'],2 if row['scene']=='perspective' else 0)
            for precision,bs in [('half',16),('float',32)]:
                credited=matrix['operations'][f'air:air.write_imageblock_slice_to_texture_2d.i16.v4f{bs}']['passing_semantic_cases'][backend]
                for w,h in [(8,8),(16,4),(4,16)]:self.assertIn(f'imageblock-export-{precision}-{w}x{h}',credited)

if __name__=='__main__':unittest.main()
