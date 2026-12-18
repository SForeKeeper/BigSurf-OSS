"""Fast exp/log/log2 domains, accuracy limits, and executed evidence."""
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
EVIDENCE=os.environ.get('BIGSURF_FAST_MATH_EVIDENCE')


class FastTranscendentals(unittest.TestCase):
    def test_domains_and_analytic_limits(self):
        exp=MATH['inputs']('exp');self.assertEqual(len(exp),5844)
        self.assertEqual((min(exp),max(exp)),(-87,88))
        self.assertEqual({math.copysign(1,x) for x in exp if x==0},{-1,1})
        for op in ['log','log2']:
            values=MATH['inputs'](op);self.assertEqual(len(values),25654)
            bits=[struct.unpack('<I',struct.pack('<f',x))[0] for x in values]
            self.assertEqual({b>>23 for b in bits},set(range(1,255)))
            rows=MATH['oracle'](op)
            self.assertEqual(rows[values.index(1.0)][0],0)
            self.assertEqual(rows[values.index(1.0)][1],Decimal(2)**(-21 if op=='log' else -22))
        with localcontext() as context:
            context.prec=80
            rows=MATH['oracle']('exp')
            self.assertEqual(rows[exp.index(0)][0],1)
            self.assertEqual(rows[exp.index(1)][1],5*Decimal(2)**-22)
            self.assertEqual(rows[exp.index(-1)][1],5*Decimal(2)**-25)
            values=MATH['inputs']('log');below=struct.unpack('<f',struct.pack('<I',0x3effffff))[0]
            self.assertEqual(MATH['oracle']('log')[values.index(below)][1],3*Decimal(2)**-24)
        for op in ['log','log2','exp']:
            self.assertTrue(all(math.isfinite(r[2]) for r in MATH['oracle'](op)))

    def test_comparator_checks_both_operands(self):
        for op in ['exp','log','log2']:
            case=dict(id='fast-'+op+'-normal-domain',fast_transcendental_operation=op)
            rows=MATH['oracle'](op)
            good=b''.join(struct.pack('<f',r[2]) for r in rows)
            compare=MATH['compare_fast_transcendentals'];self.assertTrue(compare(case,good,good))
            for value in [math.inf,math.nan,rows[0][2]*1.01]:
                bad=struct.pack('<f',value)+good[4:]
                self.assertFalse(compare(case,bad,good));self.assertFalse(compare(case,good,bad))
            with self.assertRaises(ValueError):compare(dict(case,id='unrelated'),good,good)

    @unittest.skipUnless(EVIDENCE,'set fast math evidence root')
    def test_complete_runs_and_claims(self):
        root=Path(EVIDENCE);corpus=root/'native-fast-transcendentals'
        cases=json.loads((corpus/'cases.json').read_text())['cases']
        matrix=json.loads((root/'matrix-fast-transcendentals/matrix.json').read_text())
        for op in ['exp','log','log2']:
            name='fast-'+op+'-normal-domain';case=next(c for c in cases if c['id']==name)
            source=next(b for b in case['buffers'] if b['slot']==0)
            self.assertEqual((corpus/source['input']).read_bytes(),b''.join(struct.pack('<f',v) for v in MATH['inputs'](op)))
            expected=(corpus/case['expected']).read_bytes()
            for path in [corpus/'outputs'/(name+'.bin'),root/'cpu-fast-transcendentals'/(name+'.bin'),
                         root/'intel-fast-transcendentals'/('direct-nir-'+name+'.bin')]:
                self.assertTrue(MATH['compare_fast_transcendentals'](case,path.read_bytes(),expected))
            row=matrix['operations']['air:air.fast_'+op+'.f32']
            for backend in ['native','cpu','intel']:self.assertIn(name,row['passing_semantic_cases'][backend])
        for backend,count,key in [('cpu',318,'cpu_sha256'),('intel',320,'build_sha256')]:
            report=json.loads((root/(backend+'-fast-transcendentals')/'results.json').read_text())
            prior=json.loads((root/(backend+'-image-formats')/'results.json').read_text())
            self.assertEqual(report[key],prior[key])
            self.assertEqual(len(report['cases']),count)
            self.assertTrue(all(r['exit']==0 and r['matches_oracle'] for r in report['cases']))
            self.assertEqual({r['id'] for r in report['cases'] if not r['pass']},{'float-strict-sign','half-strict-sign'})
            self.assertIn('fast_transcendentals.py',report['comparison_helpers_sha256'])
