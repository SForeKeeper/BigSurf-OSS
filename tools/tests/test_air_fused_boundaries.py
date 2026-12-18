"""Required fusion and preserved half-subnormal arithmetic profile."""
from fractions import Fraction
import json
import os
from pathlib import Path
import struct
import unittest

CORPUS=os.environ.get('BIGSURF_FUSED_CORPUS');CPU=os.environ.get('BIGSURF_FUSED_CPU');INTEL=os.environ.get('BIGSURF_FUSED_INTEL')

@unittest.skipUnless(CORPUS and CPU and INTEL,'set fused-boundary evidence')
class FusedBoundaries(unittest.TestCase):
    def test_exact_rational_results_and_zero_sign(self):
        root=Path(CORPUS);cases=json.loads((root/'cases.json').read_text())['cases']
        cases=[c for c in cases if c['id'].endswith('-fused-boundary')]
        self.assertEqual(len(cases),5)
        for case in cases:
            width=int(case['id'].split('-')[0][-1])
            data=(root/case['buffers'][0]['input']).read_bytes();values=struct.unpack('<'+'f'*(len(data)//4),data)
            expected=(root/case['expected']).read_bytes();answers=struct.unpack('<'+'f'*(len(expected)//4),expected)
            exact=[]
            for i in range(0,len(values),3*width):
                row=values[i:i+3*width]
                exact.extend(Fraction(row[c])*Fraction(row[width+c])+Fraction(row[2*width+c]) for c in range(width))
            self.assertEqual([Fraction(v) for v in answers],exact,case['id'])
            for row in range(8):
                for lane in range(width):
                    index=row*width+lane;scenario=(row+lane)%8
                    if scenario in (5,6,7):
                        bits=struct.unpack_from('<I',expected,index*4)[0]
                        self.assertEqual(bits,0x80000000 if scenario==5 else 0)
            for backend,path in [('native',root/'outputs'/(case['id']+'.bin')),('cpu',Path(CPU)/(case['id']+'.bin')),('intel',Path(INTEL)/('direct-nir-'+case['id']+'.bin'))]:
                with self.subTest(case=case['id'],backend=backend):self.assertEqual(path.read_bytes(),expected)

    def test_complete_backend_oracles_keep_reference_failure(self):
        cases=json.loads((Path(CORPUS)/'cases.json').read_text())['cases'];names={c['id'] for c in cases}
        for directory in (CPU,INTEL):
            report=json.loads((Path(directory)/'results.json').read_text())
            direct=[r for r in report['cases'] if r.get('route','direct-nir')=='direct-nir']
            self.assertEqual({r['id'] for r in direct},names)
            self.assertTrue(all(r['matches_oracle'] for r in direct))
            self.assertEqual({r['id'] for r in report['cases'] if not r['pass']},{'float-strict-sign','half-strict-sign'})

if __name__=='__main__':unittest.main()
