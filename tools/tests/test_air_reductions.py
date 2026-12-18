"""Boundary coverage and differential evidence for clamp, dot and Boolean reductions."""
from fractions import Fraction
import json
import os
from pathlib import Path
import struct
import unittest

CORPUS=os.environ.get('BIGSURF_REDUCTION_CORPUS')
CPU=os.environ.get('BIGSURF_REDUCTION_CPU')
INTEL=os.environ.get('BIGSURF_REDUCTION_INTEL')

@unittest.skipUnless(CORPUS and CPU and INTEL,'set reduction evidence directories')
class Reductions(unittest.TestCase):
    def setUp(self):
        self.root=Path(CORPUS)
        self.cases={c['id']:c for c in json.loads((self.root/'cases.json').read_text())['cases']}
        self.names={f'{p}{w if w>1 else ""}-clamp' for p in ('float','half') for w in (1,2,3,4)}
        self.names|={f'{p}{w}-dot' for p in ('float','half') for w in (2,3,4)}
        self.names|={f'bool{w}-reduce' for w in (2,3,4)}

    def test_independent_oracles_and_boundary_inventory(self):
        self.assertEqual(len(self.names),17)
        for name in self.names:
            c=self.cases[name];data=(self.root/c['buffers'][0]['input']).read_bytes()
            expected=(self.root/c['expected']).read_bytes()
            width=int(name.split('-')[0][-1]) if name.split('-')[0][-1].isdigit() else 1
            if name.startswith('bool'):
                values=struct.unpack('<'+'I'*(len(data)//4),data);answer=[];masks=set()
                for i in range(0,len(values),width):
                    lane=values[i:i+width];mask=sum((v!=0)<<j for j,v in enumerate(lane));masks.add(mask)
                    answer.extend([int(mask!=0),int(mask==(1<<width)-1)])
                self.assertEqual(masks,set(range(1<<width)))
                self.assertEqual(expected,struct.pack('<'+'I'*len(answer),*answer))
            else:
                values=struct.unpack('<'+'f'*(len(data)//4),data);answer=[]
                stride=width*(2 if name.endswith('-dot') else 3)
                for i in range(0,len(values),stride):
                    row=values[i:i+stride];x=row[:width];y=row[width:2*width]
                    if name.endswith('-dot'):
                        # Rational products/sum avoid sharing target reassociation/rounding.
                        answer.append(float(sum((Fraction(a)*Fraction(b) for a,b in zip(x,y)),Fraction(0))))
                    else:
                        hi=row[2*width:];answer.extend(a if b<=a<=h else b if a<b else h for a,b,h in zip(x,y,hi))
                        if width==1:
                            a,b,h=x[0],y[0],hi[0];answer.extend([a if a<b else b,a if a>h else h,0 if a<0 else 1 if a>1 else a])
                self.assertEqual(expected,struct.pack('<'+'f'*len(answer),*answer),name)

    def test_all_three_backends_match_bytes(self):
        for name in self.names:
            expected=(self.root/self.cases[name]['expected']).read_bytes()
            for backend,path in [('native',self.root/'outputs'/(name+'.bin')),('cpu',Path(CPU)/(name+'.bin')),('intel',Path(INTEL)/('direct-nir-'+name+'.bin'))]:
                with self.subTest(case=name,backend=backend):self.assertEqual(path.read_bytes(),expected)
        for directory in (CPU,INTEL):
            report=json.loads((Path(directory)/'results.json').read_text())
            cases={r['id']:r for r in report['cases']}
            for name in self.names:self.assertTrue(cases[name]['pass'],name)
            self.assertEqual({r['id'] for r in cases.values() if not r['pass']},{'float-strict-sign','half-strict-sign'})

if __name__=='__main__':unittest.main()
