"""Unsigned ordering and narrowing across every low16 encoding and high-bit boundaries."""
import json
import os
from pathlib import Path
import struct
import unittest

EVIDENCE=os.environ.get('BIGSURF_INTEGER_NARROWING_EVIDENCE')

@unittest.skipUnless(EVIDENCE,'set integer narrowing evidence root')
class IntegerNarrowing(unittest.TestCase):
    def test_independent_byte_oracle_and_domain(self):
        root=Path(EVIDENCE);corpus=root/'native-integer-narrowing'
        cases=json.loads((corpus/'cases.json').read_text())['cases']
        for bits in [8,16,32]:
            name='integer-narrow-max-u'+str(bits);case=next(c for c in cases if c['id']==name)
            source=(corpus/next(b for b in case['buffers'] if b['slot']==0)['input']).read_bytes()
            pairs=list(struct.iter_unpack('<II',source));self.assertEqual(len(pairs),65732)
            self.assertEqual({x%65536 for x,y in pairs},set(range(65536)))
            self.assertEqual({y%65536 for x,y in pairs},set(range(65536)))
            edges=[0,1,127,128,255,256,32767,32768,65535,65536,0x7fffffff,0x80000000,0xfffffffe,0xffffffff]
            self.assertTrue({(x,y) for x in edges for y in edges}.issubset(set(pairs)))
            expected=bytearray()
            for x,y in pairs:
                low,high=sorted((x,y))
                for value in [x,y,high,low]:expected.extend(value.to_bytes(4,'little')[:bits//8])
            for path in [corpus/case['expected'],corpus/'outputs'/(name+'.bin'),root/'cpu-integer-narrowing'/(name+'.bin'),root/'intel-integer-narrowing'/('direct-nir-'+name+'.bin')]:
                self.assertEqual(path.read_bytes(),expected,str(path))

    def test_explicit_ir_and_executed_claims(self):
        root=Path(EVIDENCE);matrix=json.loads((root/'matrix-integer-narrowing/matrix.json').read_text())
        for bits in [8,16,32]:
            name='integer-narrow-max-u'+str(bits)
            # The matrix denominator contains installed desktop operations;
            # umin is an additional fixture control, absent from that inventory.
            for op in ['intrinsic:llvm.umax.i32']+(['llvm:trunc'] if bits<32 else []):
                for backend in ['native','cpu','intel']:
                    self.assertIn(name,matrix['operations'][op]['passing_semantic_cases'][backend])

    def test_full_execution_and_unchanged_compilers(self):
        root=Path(EVIDENCE)
        for backend,count,key in [('cpu',327,'cpu_sha256'),('intel',329,'build_sha256')]:
            report=json.loads((root/(backend+'-integer-narrowing')/'results.json').read_text())
            prior=json.loads((root/(backend+'-power-semantics-v2')/'results.json').read_text())
            self.assertEqual(report[key],prior[key]);self.assertEqual(len(report['cases']),count)
            self.assertTrue(all(c['exit']==0 and c['matches_oracle'] for c in report['cases']))
            self.assertEqual({c['id'] for c in report['cases'] if not c['pass']},{'float-strict-sign','half-strict-sign'})
