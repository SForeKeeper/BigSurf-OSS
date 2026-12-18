"""Exact conversion boundary oracles and backend regression evidence."""
import json
import os
from pathlib import Path
import struct
import unittest

CORPUS=os.environ.get('BIGSURF_CONVERSION_CORPUS')
CPU=os.environ.get('BIGSURF_CONVERSION_CPU')
INTEL=os.environ.get('BIGSURF_CONVERSION_INTEL')

@unittest.skipUnless(CORPUS and CPU and INTEL,'set conversion evidence directories')
class Conversions(unittest.TestCase):
    def test_literal_half_boundary_bits(self):
        root=Path(CORPUS);cases={c['id']:c for c in json.loads((root/'cases.json').read_text())['cases']}
        bits=[0x8000,0,0x3c00,0x3c02,0xbc00,0xbc02,1,0x8001,0,0x8000,2,0x8002,
              0x0400,0x0400,0x7bff,0xfbff,0x7c00,0xfc00]
        for width in (2,3,4):
            values=[struct.unpack('<e',struct.pack('<H',bits[(r+c)%len(bits)]))[0] for r in range(len(bits)) for c in range(width)]
            oracle=struct.pack('<'+'f'*len(values),*values)
            self.assertEqual((root/cases[f'half-round{width}']['expected']).read_bytes(),oracle)

    def test_cast_domains_and_all_backend_bytes(self):
        root=Path(CORPUS);cases=json.loads((root/'cases.json').read_text())['cases']
        casts=[c for c in cases if '-cast-' in c['id']]
        self.assertEqual(len(casts),13)
        for case in casts:
            name=case['id'];source,target=name.split('-cast-');target=target[:-1]
            data=(root/case['buffers'][0]['input']).read_bytes();count=len(data)//4
            raw=struct.unpack('<'+'I'*count,data)
            if source=='bool':
                expected=struct.pack('<'+'f'*count,*(1.0 if v else 0.0 for v in raw))
            elif target=='bool':
                # Half magnitudes at/below the smallest-subnormal tie round to zero.
                # Other nonzero patterns, including infinities/NaNs, become true.
                expected=struct.pack('<'+'I'*count,*(int((v&0x7fffffff)>(0x33000000 if source=='half' else 0)) for v in raw))
            else:
                values=struct.unpack('<'+'f'*count,data);answer=[]
                for v in values:
                    if source=='half':v=struct.unpack('<e',struct.pack('<e',v))[0]
                    numerator,denominator=v.as_integer_ratio()
                    value=(abs(numerator)//denominator)*(-1 if numerator<0 else 1)
                    lo,hi=(-2**31,2**31-1) if target=='int' else (0,65535 if target=='ushort' else 2**32-1)
                    self.assertLessEqual(lo,value);self.assertLessEqual(value,hi)
                    answer.append(value&0xffffffff)
                expected=struct.pack('<'+'I'*count,*answer)
            self.assertEqual((root/case['expected']).read_bytes(),expected,name)
            for path in (root/'outputs'/(name+'.bin'),Path(CPU)/(name+'.bin'),Path(INTEL)/('direct-nir-'+name+'.bin')):
                self.assertEqual(path.read_bytes(),expected,str(path))

    def test_conversion_outputs_and_complete_regression(self):
        root=Path(CORPUS);cases={c['id']:c for c in json.loads((root/'cases.json').read_text())['cases']}
        names={n for n in cases if '-to-' in n or n in ('half-round2','half-round3','half-round4')}
        self.assertEqual(len(names),14)
        for name in names:
            expected=(root/cases[name]['expected']).read_bytes()
            for backend,path in [('native',root/'outputs'/(name+'.bin')),('cpu',Path(CPU)/(name+'.bin')),('intel',Path(INTEL)/('direct-nir-'+name+'.bin'))]:
                with self.subTest(case=name,backend=backend):self.assertEqual(path.read_bytes(),expected)
        for backend,directory in [('cpu',CPU),('intel',INTEL)]:
            report=json.loads((Path(directory)/'results.json').read_text())
            direct=[r for r in report['cases'] if r.get('route','direct-nir')=='direct-nir']
            self.assertEqual({r['id'] for r in direct},set(cases))
            self.assertTrue(all(r['matches_oracle'] for r in direct))
            self.assertEqual({r['id'] for r in direct if not r['pass']},{'float-strict-sign','half-strict-sign'})

if __name__=='__main__':unittest.main()
