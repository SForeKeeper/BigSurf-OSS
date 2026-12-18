"""NUC graphics pixel evidence and resource-contract rejection checks."""
import hashlib
import json
import os
from pathlib import Path
import subprocess
import tempfile
import unittest

ROOT = os.environ.get('BIGSURF_N3_ROOT')
@unittest.skipUnless(ROOT, 'set BIGSURF_N3_ROOT on NUC')
class GraphicsTests(unittest.TestCase):
    def setUp(self):
        self.root = Path(ROOT)
        self.corpus = Path(os.environ.get('BIGSURF_N3_CORPUS', str(self.root/'evaluation/native-derivatives')))
        self.run = Path(os.environ.get('BIGSURF_N3_GRAPHICS_RUN', str(self.root/'evaluation/intel-math-fixed')))
        self.build = json.loads((self.root/'build/build.json').read_text())

    def test_exact_graphics_pixels_and_provenance(self):
        report = json.loads((self.run/'results.json').read_text())
        self.assertTrue(report['pass'])
        self.assertEqual(report['build_sha256'], hashlib.sha256((self.root/'build/build.json').read_bytes()).hexdigest())
        cases = {c['id']: c for c in json.loads((self.corpus/'cases.json').read_text())['cases']}
        self.assertGreaterEqual(len(cases), 41)
        self.assertIn('dual-output',cases);self.assertIn('dual-output-blend',cases)
        self.assertIn('sparse-textures',cases);self.assertIn('volume-texture',cases)
        self.assertIn('derivative-float',cases);self.assertIn('derivative-half',cases)
        self.assertIn('framebuffer-primitive-order', cases)
        for name in ('float-scalar-round','half-scalar-round','float2-fract','float3-fract','half3-fract','float-strict-fract'):self.assertIn(name,cases)
        for name in ('blend-half-grid','blend-half-grid-source'):self.assertIn(name,cases)
        for mask in (0,5,15):self.assertIn(f'dual-fetch-mask-{mask}',cases)
        self.assertIn('framebuffer-discard-order',cases);self.assertIn('framebuffer-discard-all',cases)
        for fmt in ('rgba8unorm','bgra8unorm'):
            for draws in (1,2):self.assertIn(f'framebuffer-saved-{fmt}-{draws}', cases)
        self.assertEqual({r['id'] for r in report['cases'] if r['route']=='direct-nir'}, set(cases))
        self.assertEqual(report['excluded_cases'], [])
        self.assertEqual(len(report['cases']), len(cases)+2)
        for result in report['cases']:
            name = result['route']+'-'+result['id']
            self.assertEqual(result['exit'], 0)
            self.assertIn('vendor=8086 device_id=a780', (self.run/(name+'.stdout')).read_text())
            actual = (self.run/(name+'.bin')).read_bytes()
            for reference in (self.corpus/cases[result['id']]['expected'], self.corpus/'outputs'/(result['id']+'.bin')):
                expected = reference.read_bytes()
                if cases[result['id']].get('comparison')=='rgba8_blend_rounding':
                    self.assertEqual(len(actual), len(expected))
                    self.assertTrue(all(abs(a-b) <= (0 if i%4==3 else 1) for i,(a,b) in enumerate(zip(actual, expected))))
                else:
                    self.assertEqual(actual, expected)
        for key in ('driver', 'executable'):
            self.assertEqual(self.build[key+'_sha256'], hashlib.sha256(Path(self.build[key]).read_bytes()).hexdigest())

    def test_unsupported_state_and_missing_buffer_are_errors(self):
        case = json.loads((self.run/'direct-nir-skylight-simple-color.json').read_text())
        for change, message in (({'blend': True}, 'blend_state required'),
                                ({'samples': 4}, 'single-sample RGBA8'),
                                ({'buffers': []}, 'missing Intel graphics buffer')):
            with self.subTest(change=change), tempfile.TemporaryDirectory() as tmp:
                root = Path(tmp); (root/'case.json').write_text(json.dumps(dict(case, **change)))
                run = subprocess.run([self.build['executable'], str(self.corpus), str(root/'case.json'), str(root/'out.bin')],
                    capture_output=True, text=True, timeout=30, env=dict(os.environ, VK_DRIVER_FILES=self.build['icd']))
                self.assertEqual(run.returncode, 2, run.stderr)
                self.assertIn(message, run.stderr)
                self.assertFalse((root/'out.bin').exists())

    def test_missing_texture_and_sampler_mismatch_are_errors(self):
        original = json.loads((self.run/'direct-nir-nearest-texture.json').read_text())
        for missing, message in ((True, 'missing Intel graphics texture'), (False, 'Intel explicit sampler contract')):
            with self.subTest(missing=missing), tempfile.TemporaryDirectory() as tmp:
                case = dict(original)
                if missing: case.pop('texture')
                else: case['texture'] = dict(case['texture'], sampler_slot=1)
                root = Path(tmp); (root/'case.json').write_text(json.dumps(case))
                run = subprocess.run([self.build['executable'], str(self.corpus), str(root/'case.json'), str(root/'out.bin')],
                    capture_output=True, text=True, timeout=30, env=dict(os.environ, VK_DRIVER_FILES=self.build['icd']))
                self.assertEqual(run.returncode, 2, run.stderr)
                self.assertIn(message, run.stderr)
                self.assertFalse((root/'out.bin').exists())

    def test_sparse_texture_contract_errors(self):
        original=json.loads((self.run/'direct-nir-sparse-textures.json').read_text())
        for mode,message in [('texture','missing Intel graphics texture'),('sampler','Intel explicit sampler contract'),('extent','Intel texture byte extent'),('duplicate','Intel sampled texture contract'),('sampler_duplicate','Intel duplicate sampler slot')]:
            with self.subTest(mode=mode),tempfile.TemporaryDirectory() as tmp:
                root=Path(tmp);case=json.loads(json.dumps(original))
                if mode=='texture':case['textures'].pop()
                elif mode=='sampler':case['samplers'].pop()
                elif mode=='extent':case['textures'][1]['width']=3
                elif mode=='duplicate':case['textures'][1]['slot']=3
                else:case['samplers'].append(case['samplers'][0])
                spec=root/'case.json';spec.write_text(json.dumps(case));target=root/'out'
                run=subprocess.run([self.build['executable'],str(self.corpus),str(spec),str(target)],capture_output=True,text=True,timeout=30,env=dict(os.environ,VK_DRIVER_FILES=self.build['icd']))
                self.assertEqual(run.returncode,2,run.stderr);self.assertIn(message,run.stderr);self.assertFalse(target.exists())
        with tempfile.TemporaryDirectory() as tmp:
            root=Path(tmp);case=json.loads((self.run/'direct-nir-volume-texture.json').read_text());case['textures'][0]['type']='2d'
            spec=root/'case.json';spec.write_text(json.dumps(case))
            run=subprocess.run([self.build['executable'],str(self.corpus),str(spec),str(root/'out')],capture_output=True,text=True,timeout=30,env=dict(os.environ,VK_DRIVER_FILES=self.build['icd']))
            self.assertEqual(run.returncode,2);self.assertIn('Intel texture instruction contract',run.stderr);self.assertFalse((root/'out').exists())

    def test_auxiliary_saved_contents_and_write_masks(self):
        import struct
        for mask in (0,5,15):
            before=[8,-4,2,0.25];written=[-2,0.5,4,1]
            values=[written[i] if mask&(1<<i) else before[i] for i in range(4)]
            self.assertEqual((self.run/f'direct-nir-dual-output-preserve-{mask}.bin').read_bytes(),bytes([255,0,0,255])*512+struct.pack('<4e',*values)*512)
        original=json.loads((self.run/'direct-nir-dual-output-preserve-5.json').read_text())
        for change,message in (({'write_mask':16},'auxiliary write mask range'),({'width':1},'auxiliary input extent')):
            with self.subTest(change=change),tempfile.TemporaryDirectory() as tmp:
                case=json.loads(json.dumps(original));root=Path(tmp)
                if 'width' in change:case['width']=change['width']
                else:case['auxiliary_target'].update(change)
                spec=root/'case.json';spec.write_text(json.dumps(case))
                result=subprocess.run([self.build['executable'],str(self.corpus),str(spec),str(root/'out')],capture_output=True,text=True,timeout=30,env=dict(os.environ,VK_DRIVER_FILES=self.build['icd']))
                self.assertEqual(result.returncode,2,result.stderr);self.assertIn(message,result.stderr);self.assertFalse((root/'out').exists())

    def test_auxiliary_attachment_contract(self):
        original=json.loads((self.run/'direct-nir-dual-output.json').read_text())
        for target in ({'index':2,'format':'rgba16float'},{'index':1,'format':'rgba8unorm'}):
            with self.subTest(target=target),tempfile.TemporaryDirectory() as tmp:
                root=Path(tmp);spec=root/'case.json';spec.write_text(json.dumps(dict(original,auxiliary_target=target)))
                result=subprocess.run([self.build['executable'],str(self.corpus),str(spec),str(root/'out')],capture_output=True,text=True,timeout=30,env=dict(os.environ,VK_DRIVER_FILES=self.build['icd']))
                self.assertEqual(result.returncode,2);self.assertIn('Intel auxiliary target requires',result.stderr);self.assertFalse((root/'out').exists())
        import struct
        expected=bytes([255,0,0,255])*512+struct.pack('<4e',-2,0.5,4,1)*512
        for name in ('dual-output','dual-output-blend'):
            self.assertEqual((self.run/('direct-nir-'+name+'.bin')).read_bytes(),expected)

    def test_framebuffer_fetch_requires_bound_auxiliary(self):
        case=json.loads((self.run/'direct-nir-dual-fetch-mask-15.json').read_text());del case['auxiliary_target']
        with tempfile.TemporaryDirectory() as tmp:
            root=Path(tmp);(root/'case.json').write_text(json.dumps(case))
            result=subprocess.run([self.build['executable'],str(self.corpus),str(root/'case.json'),str(root/'out')],
                capture_output=True,text=True,timeout=30,env=dict(os.environ,VK_DRIVER_FILES=self.build['icd']))
            self.assertEqual(result.returncode,2,result.stderr)
            self.assertIn('requires configured float4 attachments',result.stderr);self.assertFalse((root/'out').exists())

    def test_framebuffer_blend_combination_is_explicitly_refused(self):
        case = json.loads((self.run/'direct-nir-framebuffer-read-1.json').read_text())
        case['blend'] = True
        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp); (root/'case.json').write_text(json.dumps(case))
            run = subprocess.run([self.build['executable'], str(self.corpus), str(root/'case.json'), str(root/'out.bin')],
                capture_output=True, text=True, timeout=30, env=dict(os.environ, VK_DRIVER_FILES=self.build['icd']))
            self.assertEqual(run.returncode, 2, run.stderr)
            self.assertIn('interlock contract excludes blend/depth', run.stderr)
            self.assertFalse((root/'out.bin').exists())

if __name__ == '__main__':
    unittest.main()
