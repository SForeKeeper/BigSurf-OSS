"""Power classifications, finite witnesses, comparison limits and GPU evidence."""
import json
import math
import os
from pathlib import Path
import runpy
import struct
import unittest

ROOT=Path(__file__).resolve().parents[2]
POWER=runpy.run_path(str(ROOT/'userspace/SurfinAir/corpus/power_semantics.py'))
EVIDENCE=os.environ.get('BIGSURF_POWER_EVIDENCE')
pack=lambda x:struct.pack('<f',x)

class PowerSemantics(unittest.TestCase):
    def test_independent_witnesses(self):
        for precision,count in [('half',425),('float',429)]:
            rows=POWER['pairs'](precision);self.assertEqual(len(rows),count)
            for x,y in rows:
                expected=POWER['expected'](x,y)
                if x and math.isfinite(x) and math.isfinite(y) and (x>0 or y.is_integer()):
                    self.assertEqual(pack(expected),pack(math.pow(x,y)))
            for x in [-0.0,-math.inf]:
                for y in [-.5,.5]:self.assertEqual(math.copysign(1,POWER['expected'](x,y)),1)
            self.assertEqual(POWER['expected'](math.nan,0),1)
            self.assertEqual(POWER['expected'](1,math.nan),1)
            self.assertTrue(math.isnan(POWER['expected'](-2,.5)))
        for x,y in POWER['restricted_pairs']():
            self.assertEqual(pack(POWER['expected'](x,y)),pack(math.pow(x,y)))

    def test_comparison_boundaries(self):
        compare=POWER['compare_power']
        for precision in ['half','float']:
            case=dict(id='strict-power-'+precision,power_precision=precision)
            rows=POWER['pairs'](precision)
            good=b''.join(pack(POWER['expected'](x,y)) for x,y in rows)
            self.assertTrue(compare(case,good,good))
            for pair,bad_value in [((-2,3),8),((-0.0,.5),-0.0),((math.inf,2),0)]:
                index=next(i for i,(x,y) in enumerate(rows) if pack(x)==pack(pair[0]) and y==pair[1])
                bad=good[:index*4]+pack(bad_value)+good[index*4+4:]
                self.assertFalse(compare(case,bad,good));self.assertFalse(compare(case,good,bad))
            index=rows.index((2.0,3.0));bits=struct.unpack('<I',pack(8))[0]
            def changed(offset):return good[:index*4]+struct.pack('<I',bits+offset)+good[index*4+4:]
            self.assertEqual(compare(case,changed(16),good),precision=='float')
            self.assertFalse(compare(case,changed(17),good))
            with self.assertRaises(ValueError):compare(dict(case,id='unrelated'),good,good)

    @unittest.skipUnless(EVIDENCE,'set power evidence root')
    def test_execution_and_scene_regressions(self):
        root=Path(EVIDENCE);corpus=root/'native-power-semantics'
        baseline=root/'power-sign-probe-small'
        expected=[-8,4,-.125,-.125,.25,-8,8,.125]
        self.assertEqual(list(struct.unpack('<8f',(baseline/'outputs/half_power.bin').read_bytes())),expected)
        for filename in ['cpu-half.bin','intel-half.bin']:
            values=struct.unpack('<8f',(baseline/filename).read_bytes())
            self.assertTrue(all(math.isnan(x) for x in values[:6]))
            self.assertEqual(list(values[6:]),expected[6:])
        matrix=json.loads((root/'matrix-power-semantics/matrix.json').read_text())
        cases=json.loads((corpus/'cases.json').read_text())['cases']
        for name,operation in [('strict-power-half','air.pow.f16'),('half-powr-powers-v1','air.powr.f16'),('half-powr-powers-v4','air.powr.v4f16')]:
            for backend in ['native','cpu','intel']:
                self.assertIn(name,matrix['operations']['air:'+operation]['passing_semantic_cases'][backend])
        for width in [1,4]:
            case=next(c for c in cases if c['id']=='half-powr-powers-v'+str(width))
            pairs=POWER['restricted_pairs']();ordered=[pairs[(i+c*37)%len(pairs)] for i in range(len(pairs)) for c in range(width)]
            data=(corpus/next(b for b in case['buffers'] if b['slot']==0)['input']).read_bytes()
            self.assertEqual(data,b''.join(pack(v) for pair in ordered for v in pair))
        for backend,count,scene in [('cpu',324,'scenes-power-cpu'),('intel',326,'scenes-power-intel-v2')]:
            report=json.loads((root/(backend+'-power-semantics-v2')/'results.json').read_text())
            self.assertEqual(len(report['cases']),count)
            self.assertTrue(all(c['exit']==0 and c['matches_oracle'] for c in report['cases']))
            self.assertEqual({c['id'] for c in report['cases'] if not c['pass']},{'float-strict-sign','half-strict-sign'})
            scenes=json.loads((root/scene/'results.json').read_text())['runs']
            self.assertEqual(len(scenes),11);self.assertTrue(all(s['pass'] and s['exit']==0 for s in scenes))
            for s in scenes:
                detail=json.loads((root/scene/s['scene']/'results.json').read_text())
                self.assertTrue(detail['pass'])
            suffix='-v2' if backend=='intel' else ''
            perspective=json.loads((root/('perspective-power-'+backend+suffix)/'results.json').read_text())
            self.assertEqual(perspective['different_bytes'],2)
