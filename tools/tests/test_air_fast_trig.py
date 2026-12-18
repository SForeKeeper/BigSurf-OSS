"""Fast trig domain, independent oracle check, exact error boundary and execution."""
from decimal import Decimal, localcontext
import json
import math
import os
from pathlib import Path
import runpy
import struct
import unittest

ROOT=Path(__file__).resolve().parents[2]
MATH=runpy.run_path(str(ROOT/'userspace/SurfinAir/corpus/fast_transcendentals.py'))
EVIDENCE=os.environ.get('BIGSURF_FAST_TRIG_EVIDENCE')


class FastTrig(unittest.TestCase):
    def test_domain_and_independent_reference(self):
        pi=Decimal('3.141592653589793238462643383279502884197169399375105820974944592307816406286')
        for op,reference in [('sin',math.sin),('cos',math.cos)]:
            values=MATH['inputs'](op);rows=MATH['oracle'](op)
            self.assertEqual(len(values),49392)
            self.assertTrue(all(abs(Decimal.from_float(x))<=pi for x in values))
            self.assertEqual({math.copysign(1,x) for x in values if x==0},{-1,1})
            self.assertIn(2**-126,values);self.assertIn(-2**-126,values)
            for bits in [0x40490fda,0x40490fd9,0x3fc90fda,0x3fc90fdb,0x3f490fda,0x3f490fdb]:
                self.assertIn(struct.unpack('<f',struct.pack('<I',bits))[0],values)
            self.assertTrue(all(r[1]==Decimal(2)**-13 for r in rows))
            for i in list(range(0,len(values),257))+[values.index(0.0)]:
                self.assertLessEqual(abs(float(rows[i][0])-reference(values[i])),3e-16)
            self.assertEqual(rows[values.index(0.0)][0],0 if op=='sin' else 1)
        with localcontext() as context:
            context.prec=80
            for value in [0.125,0.5,1.0,2.0,3.0]:
                sine,cosine=MATH['_trig_pair'](value)
                self.assertLess(abs(sine*sine+cosine*cosine-1),Decimal('1e-75'))

    def test_absolute_error_boundary_and_reference(self):
        compare=MATH['compare_fast_transcendentals']
        for op in ['sin','cos']:
            case=dict(id='fast-'+op+'-normal-domain',fast_transcendental_operation=op)
            values=MATH['inputs'](op);rows=MATH['oracle'](op)
            good=b''.join(struct.pack('<f',r[2]) for r in rows)
            index=values.index(0.0);edge=2**-13 if op=='sin' else 1-2**-13
            accepted=good[:index*4]+struct.pack('<f',edge)+good[(index+1)*4:]
            self.assertTrue(compare(case,accepted,good))
            bits=struct.unpack('<I',struct.pack('<f',edge))[0]+(1 if op=='sin' else -1)
            outside=good[:index*4]+struct.pack('<I',bits)+good[(index+1)*4:]
            self.assertFalse(compare(case,outside,good));self.assertFalse(compare(case,good,outside))
            for value in [math.nan,math.inf]:
                bad=struct.pack('<f',value)+good[4:]
                self.assertFalse(compare(case,bad,good))
            with self.assertRaises(ValueError):compare(dict(case,id='unrelated'),good,good)

    @unittest.skipUnless(EVIDENCE,'set fast trig evidence root')
    def test_complete_execution_and_claims(self):
        root=Path(EVIDENCE);corpus=root/'native-fast-trig'
        cases=json.loads((corpus/'cases.json').read_text())['cases']
        matrix=json.loads((root/'matrix-fast-trig/matrix.json').read_text())
        for op in ['sin','cos']:
            name='fast-'+op+'-normal-domain';case=next(c for c in cases if c['id']==name)
            source=next(b for b in case['buffers'] if b['slot']==0)
            self.assertEqual((corpus/source['input']).read_bytes(),b''.join(struct.pack('<f',x) for x in MATH['inputs'](op)))
            expected=(corpus/case['expected']).read_bytes()
            for path in [corpus/'outputs'/(name+'.bin'),root/'cpu-fast-trig'/(name+'.bin'),root/'intel-fast-trig'/('direct-nir-'+name+'.bin')]:
                self.assertTrue(MATH['compare_fast_transcendentals'](case,path.read_bytes(),expected))
            for backend in ['native','cpu','intel']:
                self.assertIn(name,matrix['operations']['air:air.fast_'+op+'.f32']['passing_semantic_cases'][backend])
        for backend,count,key in [('cpu',320,'cpu_sha256'),('intel',322,'build_sha256')]:
            report=json.loads((root/(backend+'-fast-trig')/'results.json').read_text())
            prior=json.loads((root/(backend+'-fast-transcendentals')/'results.json').read_text())
            self.assertEqual(report[key],prior[key]);self.assertEqual(len(report['cases']),count)
            self.assertTrue(all(r['exit']==0 and r['matches_oracle'] for r in report['cases']))
            self.assertEqual({r['id'] for r in report['cases'] if not r['pass']},{'float-strict-sign','half-strict-sign'})
