"""Composed fast math intervals use independent high-precision references."""
from decimal import Decimal, localcontext
import math
import json
import os
import hashlib
from pathlib import Path
import runpy
import struct
import unittest

ROOT=Path(__file__).resolve().parents[2]/'userspace/SurfinAir/corpus'
M=runpy.run_path(str(ROOT/'fast_binary.py'))
EVIDENCE=os.environ.get('BIGSURF_FAST_BINARY_EVIDENCE')

class FastBinary(unittest.TestCase):
    def test_oracles_and_quadrants(self):
        self.assertEqual(len(M['pairs']('atan2')),1444)
        self.assertEqual(len(M['pairs']('pow')),1221)
        with localcontext() as ctx:
            ctx.prec=80
            self.assertLess(abs(M['pi']()-Decimal('3.1415926535897932384626433832795028841971693993751')),Decimal('1e-48'))
            for operation in ['atan2','pow','powr']:
                for (x,y),(real,low,high,rounded) in zip(M['pairs'](operation),M['oracle'](operation)):
                    reference=math.atan2(x,y) if operation=='atan2' else math.pow(x,y)
                    self.assertLessEqual(low,Decimal.from_float(reference))
                    self.assertGreaterEqual(high,Decimal.from_float(reference))
                    self.assertLessEqual(low,Decimal.from_float(rounded))
                    self.assertGreaterEqual(high,Decimal.from_float(rounded))
                    if operation=='atan2':self.assertEqual(math.copysign(1,rounded),math.copysign(1,x))

    def test_declared_cases_and_rejection(self):
        for operation,width in [('atan2',1),('pow',1),('pow',3),('powr',1),('powr',4)]:
            case=dict(id=f'fast-{operation}-normal-v{width}',fast_binary_operation=operation,fast_binary_width=width)
            rows=M['oracle'](operation);order=M['indices'](operation,width)
            data=b''.join(struct.pack('<f',rows[i][3]) for i in order)
            self.assertTrue(M['compare_fast_binary'](case,data,data))
            self.assertFalse(M['compare_fast_binary'](case,struct.pack('<f',math.nan)+data[4:],data))
            self.assertFalse(M['compare_fast_binary'](case,data[:-4],data))
            with self.assertRaises(ValueError):M['compare_fast_binary'](dict(case,id='other'),data,data)
            if operation!='atan2':
                upper=M['round_float'](rows[order[0]][2]);bits=struct.unpack('<I',struct.pack('<f',upper))[0]
                outside=struct.pack('<I',bits+2)+data[4:]
                self.assertFalse(M['compare_fast_binary'](case,outside,data))

@unittest.skipUnless(EVIDENCE,'set fast binary evidence root')
class FastBinaryExecution(unittest.TestCase):
    def test_backend_evidence_and_operation_claims(self):
        root=Path(EVIDENCE);matrix=json.loads((root/'matrix-fast-binary-v2/matrix.json').read_text())
        helper_hash=hashlib.sha256((ROOT/'fast_binary.py').read_bytes()).hexdigest()
        for backend,count in [('cpu',332),('intel',334)]:
            report=json.loads((root/(backend+'-fast-binary-v2')/'results.json').read_text())
            self.assertEqual(len(report['cases']),count)
            self.assertTrue(all(c['exit']==0 and c['matches_oracle'] for c in report['cases']))
            self.assertEqual({c['id'] for c in report['cases'] if not c['pass']},{'float-strict-sign','half-strict-sign'})
            self.assertEqual(report['comparison_helpers_sha256']['fast_binary.py'],helper_hash)
            scenes=json.loads((root/('scenes-'+backend+'-fast-binary')/'results.json').read_text())['runs']
            self.assertEqual(len(scenes),11);self.assertTrue(all(s['pass'] and s['different_bytes']==0 for s in scenes))
            for operation,width in [('atan2',1),('pow',1),('pow',3),('powr',1),('powr',4)]:
                name=f'fast-{operation}-normal-v{width}'
                signature=f'air:air.fast_{operation}.'+('f32' if width==1 else f'v{width}f32')
                for target in ['native','cpu','intel']:
                    self.assertIn(name,matrix['operations'][signature]['passing_semantic_cases'][target])
                case=dict(id=name,fast_binary_operation=operation,fast_binary_width=width)
                native=(root/'native-fast-binary-v3/outputs'/(name+'.bin')).read_bytes()
                prefix='direct-nir-' if backend=='intel' else ''
                actual=(root/(backend+'-fast-binary-v2')/(prefix+name+'.bin')).read_bytes()
                self.assertTrue(M['compare_fast_binary'](case,actual,native))

if __name__=='__main__':unittest.main()

