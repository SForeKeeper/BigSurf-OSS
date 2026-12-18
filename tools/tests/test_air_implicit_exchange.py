"""Implicit imageblock barriers across SIMD groups and repeated dispatches."""
import json
import os
from pathlib import Path
import struct
import unittest
ROOT=os.environ.get('BIGSURF_IMPLICIT_EXCHANGE_ROOT')

@unittest.skipUnless(ROOT,'set implicit exchange evaluation root')
class ImplicitExchange(unittest.TestCase):
    def test_closed_form_pixels(self):
        root=Path(ROOT)
        for count in [1,2]:
            expected=[]
            for y in range(32):
                for x in range(32):
                    lx,ly=x%16,y%16;rx,ry=15-lx,15-ly
                    if count==1:
                        sx,sy=x-lx+rx,y-ly+ry
                        v=[(sx+2*sy+3*c)/32 for c in range(4)]
                        expected.extend([v[1]+rx/32,v[2]+ry/32,v[3]+0.125,v[0]+0.25])
                    else:
                        v=[(x+2*y+3*c)/32 for c in range(4)]
                        # Applying rotation+tile reversal twice cancels the
                        # spatial reversal, but rotates the first additions.
                        expected.extend([v[2]+ly/32+rx/32,v[3]+0.125+ry/32,v[0]+0.375,v[1]+lx/32+0.25])
            raw=struct.pack('<4096e',*expected);name=f'implicit-tile-exchange-{count}'
            for path in [root/'native-implicit-exchange/outputs'/(name+'.bin'),root/'cpu-implicit-exchange'/(name+'.bin'),root/'intel-implicit-exchange'/('direct-nir-'+name+'.bin')]:
                self.assertEqual(path.read_bytes(),raw,str(path))

    def test_both_barriers_survive_air(self):
        air=(Path(ROOT)/'native-implicit-exchange/air/implicit_imageblocks.ll').read_text()
        body=air.split('define void @implicit_tile_exchange(',1)[1].split('}',1)[0]
        self.assertEqual(body.count('call void @air.wg.barrier(i32 8,'),2)

    def test_full_corpus_same_compiler(self):
        root=Path(ROOT)
        for backend,count,key in [('cpu',347,'cpu_sha256'),('intel',349,'build_sha256')]:
            report=json.loads((root/(backend+'-implicit-exchange')/'results.json').read_text())
            previous=json.loads((root/(backend+'-implicit-tile')/'results.json').read_text())
            self.assertEqual(report[key],previous[key])
            rows=report['cases'];self.assertEqual(len(rows),count)
            self.assertTrue(all(r['exit']==0 and r['matches_oracle'] for r in rows))
            self.assertEqual({r['id'] for r in rows if not r['pass']},{'float-strict-sign','half-strict-sign'})

if __name__=='__main__':unittest.main()
