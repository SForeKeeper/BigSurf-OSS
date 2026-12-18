"""Oracle/native separation for signed-zero and non-finite sign profiles."""
import hashlib
import json
import os
from pathlib import Path
import runpy
import struct
import unittest

ROOT=Path(__file__).resolve().parents[2]
compare=runpy.run_path(str(ROOT/'userspace/SurfinAir/corpus/compare.py'))['compare']
CORPUS=os.environ.get('BIGSURF_SIGN_CORPUS');CPU=os.environ.get('BIGSURF_SIGN_CPU');INTEL=os.environ.get('BIGSURF_SIGN_INTEL')

@unittest.skipUnless(CORPUS and CPU and INTEL,'set sign-profile evidence')
class SignProfiles(unittest.TestCase):
    def test_complete_runs_preserve_reference_failures(self):
        corpus=Path(CORPUS);cases={c['id']:c for c in json.loads((corpus/'cases.json').read_text())['cases']}
        failures={'float-strict-sign','half-strict-sign'}
        for backend,root in [('cpu',Path(CPU)),('intel',Path(INTEL))]:
            report=json.loads((root/'results.json').read_text());self.assertFalse(report['pass'])
            direct=[r for r in report['cases'] if r.get('route','direct-nir')=='direct-nir']
            self.assertEqual({r['id'] for r in direct},set(cases))
            self.assertEqual({r['id'] for r in direct if not r['pass']},failures)
            for r in direct:
                with self.subTest(backend=backend,case=r['id']):
                    case=cases[r['id']];name=('direct-nir-' if backend=='intel' else '')+r['id']+'.bin'
                    actual=(root/name).read_bytes();expected=(corpus/case['expected']).read_bytes();native=(corpus/'outputs'/(r['id']+'.bin')).read_bytes()
                    self.assertEqual(r['exit'],0);self.assertTrue(compare(case,actual,expected));self.assertTrue(r['matches_oracle'])
                    self.assertEqual(r['matches_native'],compare(case,actual,native))
                    self.assertEqual(r['native_matches_oracle'],compare(case,native,expected))

    def test_zero_and_nan_sign_bits(self):
        expected=(0x80000000,0,0xbf800000,0x3f800000,0xbf800000,0x3f800000,0,0)
        for name in ('float-strict-sign','half-strict-sign'):
            for backend,root in [('cpu',Path(CPU)),('intel',Path(INTEL))]:
                with self.subTest(backend=backend,case=name):
                    path=root/(('direct-nir-' if backend=='intel' else '')+name+'.bin')
                    self.assertEqual(struct.unpack('<8I',path.read_bytes()),expected)
            native=struct.unpack('<8I',(Path(CORPUS)/'outputs'/(name+'.bin')).read_bytes())
            self.assertEqual(native,(0,)+expected[1:])

NATIVE_PROFILES=os.environ.get('BIGSURF_NATIVE_SIGN_PROFILES')

@unittest.skipUnless(NATIVE_PROFILES,'set native sign-profile evidence')
class NativeSignProfiles(unittest.TestCase):
    def test_compiler_profiles_and_raw_bit_controls(self):
        root=Path(NATIVE_PROFILES)
        provenance=json.loads((root/'provenance.json').read_text())
        for name,digest in provenance['files'].items():
            self.assertEqual(hashlib.sha256((root/name).read_bytes()).hexdigest(),digest,name)
        commands=json.loads((root/'commands.json').read_text())
        self.assertTrue(all(c['exit']==0 for c in commands))
        report=json.loads((root/'report.json').read_text())
        expected=(0x80000000,0,0xbf800000,0x3f800000,0xbf800000,0x3f800000,0,0)
        inputs=(0x80000000,0,0xff800000,0x7f800000,0xc0500000,0x40500000,0x7fc00000,0xffc00000)
        profiles={'legacy-o0','legacy-o2','safe-o2'}
        self.assertEqual({r['id'] for r in report['cases']},{p+'-'+t for p in profiles for t in ('float','half')})
        self.assertFalse(report['pass_all'])
        for r in report['cases']:
            with self.subTest(case=r['id']):
                values=struct.unpack('<24I',(root/'outputs'/(r['id']+'.bin')).read_bytes())
                self.assertEqual(values[::3],inputs)
                self.assertEqual(values[1::3][:6],inputs[:6])
                self.assertEqual(values[2::3],(0,)+expected[1:])
                self.assertTrue(r['controls_pass']);self.assertFalse(r['matches_oracle'])
                self.assertEqual(r['differing_inputs'],[0])
        for profile in profiles:
            ir=(root/(profile+'.ll')).read_text()
            self.assertIn('air.sign.f32',ir);self.assertIn('air.sign.f16',ir)
            self.assertIn('air.compile.fast_math_disable',ir)

if __name__=='__main__':unittest.main()
