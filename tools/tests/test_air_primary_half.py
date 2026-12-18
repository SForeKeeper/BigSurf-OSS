"""RGBA16Float primary readback and transform quantization isolation."""
import json
import os
from pathlib import Path
import struct
import unittest

EVIDENCE=os.environ.get('BIGSURF_PRIMARY_HALF_EVIDENCE')

@unittest.skipUnless(EVIDENCE,'set primary half evidence root')
class PrimaryHalf(unittest.TestCase):
    def test_exact_primary_storage_and_regression(self):
        root=Path(EVIDENCE);corpus=root/'native-primary-half'
        cases={c['id']:c for c in json.loads((corpus/'cases.json').read_text())['cases']}
        for name in ('primary-half-grid','primary-half-range','primary-half-saved'):
            expected=(corpus/cases[name]['expected']).read_bytes();self.assertEqual(len(expected),64*8*8)
            if name=='primary-half-range':self.assertEqual(expected,struct.pack('<4H',0xc000,0x4400,1,0x8000)*512)
            for path in (corpus/'outputs'/(name+'.bin'),root/'cpu-primary-half'/(name+'.bin'),root/'intel-primary-half'/('direct-nir-'+name+'.bin')):
                self.assertEqual(path.read_bytes(),expected,str(path))
        for backend in ('cpu','intel'):
            report=json.loads((root/(backend+'-primary-half')/'results.json').read_text())
            direct=[r for r in report['cases'] if r.get('route','direct-nir')=='direct-nir']
            self.assertEqual({r['id'] for r in direct},set(cases));self.assertTrue(all(r['matches_oracle'] for r in direct))
            self.assertEqual({r['id'] for r in report['cases'] if not r['pass']},{'float-strict-sign','half-strict-sign'})
        # Historical refusal; current support is covered by test_air_primary_half_fetch.py.
        refusal=json.loads((root/'intel-primary-half-refusal/result-v2.json').read_text())
        self.assertNotEqual(refusal['exit'],0);self.assertFalse(refusal['output_exists'])
        self.assertIn('RGBA16Float primary framebuffer fetch unsupported',refusal['stderr'])

    def test_half_source_reconstructs_each_backend_unorm_output(self):
        root=Path(EVIDENCE);probe=root/'transform-half-probe'
        native=(probe/'native-0.rgba16').read_bytes();self.assertEqual(native,(probe/'native-1.rgba16').read_bytes())
        self.assertEqual(len(native),256*128*8)
        for backend in ('native','cpu','intel'):
            data=native if backend=='native' else (probe/backend/'ca-transformed-17.rgba16').read_bytes()
            self.assertEqual(len(data),len(native))
            if backend!='native':self.assertNotEqual(data,native)
            values=struct.unpack('<'+'e'*(len(data)//2),data)
            rounded=bytes(min(255,max(0,round(values[i+c]*255))) for i in range(0,len(values),4) for c in (2,1,0,3))
            previous=root/'transform-blend-probe'/('native-0.bgra' if backend=='native' else backend+'/encoder-9/ca-transformed-17.bgra')
            self.assertEqual(rounded,previous.read_bytes(),backend)

if __name__=='__main__':unittest.main()
