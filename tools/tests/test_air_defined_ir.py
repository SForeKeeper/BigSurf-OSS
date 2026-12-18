"""Current execution evidence for defined-vector freeze and half fdiv boundaries."""
import bisect
from fractions import Fraction
import json
import math
import os
from pathlib import Path
import struct
import unittest

EVIDENCE=os.environ.get('BIGSURF_DEFINED_IR_EVIDENCE')

@unittest.skipUnless(EVIDENCE,'set current IR evidence directory')
class DefinedIR(unittest.TestCase):
    def check_outputs(self,name,expected):
        root=Path(EVIDENCE);corpus=root/'native-integer-narrowing'
        case=next(c for c in json.loads((corpus/'cases.json').read_text())['cases'] if c['id']==name)
        for path in [corpus/case['expected'],corpus/'outputs'/(name+'.bin'),root/'cpu-integer-narrowing'/(name+'.bin'),root/'intel-integer-narrowing'/('direct-nir-'+name+'.bin')]:
            self.assertEqual(path.read_bytes(),expected,str(path))

    def test_half_division_exact_rational_rounding(self):
        root=Path(EVIDENCE)/'native-integer-narrowing'
        # Finite half lattice plus the hypothetical next even overflow endpoint.
        lattice=[Fraction(struct.unpack('<e',struct.pack('<H',i))[0]) for i in range(0x7c00)]+[Fraction(65536)]
        pairs=list(struct.iter_unpack('<ff',(root/'inputs/half-division-boundary-0.bin').read_bytes()))
        self.assertEqual(len(pairs),20);expected=bytearray()
        for a,b in pairs:
            q=abs(Fraction(a)/Fraction(b));upper=bisect.bisect_left(lattice,q)
            if upper==len(lattice):bits=0x7c00
            elif upper==0 or lattice[upper]==q:bits=upper
            else:
                lo=q-lattice[upper-1];hi=lattice[upper]-q
                bits=upper if hi<lo or (hi==lo and upper%2==0) else upper-1
            if math.copysign(1,a)!=math.copysign(1,b):bits|=0x8000
            expected.extend(struct.pack('<f',struct.unpack('<e',struct.pack('<H',bits))[0]))
        self.check_outputs('half-division-boundary',expected)

    def test_defined_vectors_survive_freeze_and_quad_shuffle(self):
        for precision in ['float','half']:
            for mask,clipped in [(1,False),(2,False),(3,False),(3,True)]:
                name=f'quad-vector-{precision}-{mask}'+('-clipped' if clipped else '')
                expected=bytearray()
                for y in range(8):
                    for x in range(64):
                        sx=x^(mask&1);sy=y^((mask>>1)&1)
                        values=[3*sx+5*sy,sx*sx-sy*sy,0,1] if precision=='float' else [sx,sy,sx*sx-sy*sy,-0.0 if sx==0 else sx*(sy-32)]
                        if clipped and not (1<=x<62 and 1<=y<6):values=[-2,3,4,5]
                        expected.extend(struct.pack('<4e',*values))
                self.check_outputs(name,expected)

    def test_claims_are_present_and_executed(self):
        root=Path(EVIDENCE);matrix=json.loads((root/'matrix-defined-ir/matrix.json').read_text())
        for op,names in [('llvm:fdiv',['half-division-boundary']),('llvm:freeze',[f'quad-vector-{p}-{m}'+s for p in ['float','half'] for m,s in [(1,''),(2,''),(3,''),(3,'-clipped')]])]:
            for backend in ['native','cpu','intel']:
                self.assertTrue(set(names).issubset(matrix['operations'][op]['passing_semantic_cases'][backend]))
        for backend in ['cpu','intel']:
            r=json.loads((root/(backend+'-integer-narrowing')/'results.json').read_text())
            self.assertTrue(all(c['exit']==0 and c['matches_oracle'] for c in r['cases']))
