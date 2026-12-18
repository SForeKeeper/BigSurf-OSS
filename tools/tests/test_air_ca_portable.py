"""Captured portable replay evidence and resource-boundary checks."""
import hashlib
import json
import os
from pathlib import Path
import runpy
import subprocess
import tempfile
import unittest

ROOT=Path(__file__).resolve().parents[2]
portable=runpy.run_path(str(ROOT/'userspace/SurfinAir/corpus/portable_ca.py'))
BUNDLE=os.environ.get('BIGSURF_CA_BUNDLE')
RUN=os.environ.get('BIGSURF_CA_RUN')
CPU=os.environ.get('BIGSURF_CA_EXECUTABLE') or os.environ.get('BIGSURF_N2_CPU')

class PixelMetricTests(unittest.TestCase):
    def test_channel_sign_and_defined_area(self):
        expected=bytes([10]*16);actual=bytearray(expected)
        actual[0]=9;actual[3]=11;actual[7]=255;actual[11]=8
        result=portable['pixel_error_metrics'](actual,expected,[2,2],[1,2])
        self.assertEqual(result['compared_pixels'],2)
        self.assertEqual(result['channels']['B']['signed_error_histogram'],{'-1':1})
        self.assertEqual(result['channels']['A']['signed_error_histogram'],{'1':1,'-2':1})
        self.assertEqual(result['channels']['A']['maximum_absolute_error'],2)
        self.assertEqual(result['channels']['G']['different_bytes'],0)
        self.assertEqual(portable['pixel_error_metrics'](actual,expected)['channels']['A']['maximum_absolute_error'],245)

    def test_extent_and_geometry(self):
        self.assertFalse(portable['pixel_error_metrics'](b'',b'1234')['extent_match'])
        self.assertFalse(portable['pixel_error_metrics'](b'123',b'123')['extent_match'])
        with self.assertRaisesRegex(ValueError,'geometry'):
            portable['pixel_error_metrics'](b'1234',b'1234',[1,1],[2,1])

class IntegrityTests(unittest.TestCase):
    def test_timeout_is_a_failed_recorded_draw(self):
        from unittest.mock import patch
        with tempfile.TemporaryDirectory() as tmp:
            root=Path(tmp);bundle=root/'bundle';bundle.mkdir()
            (bundle/'initial.bgra').write_bytes(b'pixel');(bundle/'expected.bgra').write_bytes(b'pixel')
            (bundle/'manifest.json').write_text(json.dumps(dict(cases=[dict(id='timed-out')],expected='expected.bgra')))
            (bundle/'files.json').write_text(json.dumps({p.name:hashlib.sha256(p.read_bytes()).hexdigest() for p in bundle.iterdir()}))
            executable=root/'runner';executable.write_bytes(b'fixture')
            with patch('subprocess.run',side_effect=subprocess.TimeoutExpired(['runner'],120)):
                self.assertFalse(portable['execute'](bundle,executable,root/'run'))
            report=json.loads((root/'run/results.json').read_text())
            self.assertEqual(report['runs'][0]['exit'],124);self.assertFalse(report['pass'])

    def test_changed_bundle_is_rejected_before_execution(self):
        with tempfile.TemporaryDirectory() as tmp:
            root=Path(tmp);(root/'input.bin').write_bytes(b'altered')
            (root/'files.json').write_text(json.dumps({'input.bin':hashlib.sha256(b'original').hexdigest()}))
            with self.assertRaisesRegex(ValueError,'bundle integrity'):
                portable['execute'](root,Path('/unused-executable'),root/'run')
            self.assertFalse((root/'run').exists())

@unittest.skipUnless(BUNDLE and RUN and CPU,'set captured bundle, replay run and executable')
class ReplayTests(unittest.TestCase):
    def test_exact_frame_and_intermediate_pixel_provenance(self):
        bundle=Path(BUNDLE);run=Path(RUN);manifest=json.loads((bundle/'manifest.json').read_text())
        report=json.loads((run/'results.json').read_text())
        self.assertTrue(report['pass']);self.assertEqual(report['different_bytes'],0)
        self.assertEqual(len(report['runs']),2)
        self.assertEqual(report['executable_sha256'],hashlib.sha256(Path(CPU).read_bytes()).hexdigest())
        self.assertEqual(report['bundle_sha256'],hashlib.sha256((bundle/'files.json').read_bytes()).hexdigest())
        previous=bundle/'initial.bgra'
        for case,result in zip(manifest['cases'],report['runs']):
            self.assertEqual(result['id'],case['id']);self.assertEqual(result['exit'],0)
            self.assertEqual(result['input_sha256'],hashlib.sha256(previous.read_bytes()).hexdigest())
            previous=run/(case['id']+'.bgra')
            self.assertEqual(result['output_sha256'],hashlib.sha256(previous.read_bytes()).hexdigest())
        self.assertEqual(previous.stat().st_size,256*128*4)
        self.assertEqual(previous.read_bytes(),(bundle/manifest['expected']).read_bytes())

    def test_short_indices_and_unknown_attribute_format_fail(self):
        bundle=Path(BUNDLE);original=json.loads((bundle/'manifest.json').read_text())['cases'][0]
        for mode,diagnostic in [('indices','index extent'),('attribute','unsupported vertex format')]:
            with self.subTest(mode=mode),tempfile.TemporaryDirectory() as tmp:
                root=Path(tmp);case=json.loads(json.dumps(original))
                if mode=='indices':
                    (root/'short.bin').write_bytes(b'\0\0');case['index_buffer']['input']=os.path.relpath(root/'short.bin',bundle)
                else:case['vertex_attributes'][0]['format']='unsupported'
                spec=root/'case.json';spec.write_text(json.dumps(case));target=root/'output.bin'
                result=subprocess.run([CPU,str(bundle),str(spec),str(target)],capture_output=True,text=True,timeout=120)
                self.assertEqual(result.returncode,2,result.stderr);self.assertIn(diagnostic,result.stderr)
                self.assertFalse(target.exists())

@unittest.skipUnless(os.environ.get('BIGSURF_CA_MASK_BUNDLE') and os.environ.get('BIGSURF_CA_MASK_RUN') and CPU,'set mask replay evidence')
class MaskTests(unittest.TestCase):
    def test_defined_pixels_and_excluded_passes(self):
        bundle=Path(os.environ['BIGSURF_CA_MASK_BUNDLE']);run=Path(os.environ['BIGSURF_CA_MASK_RUN'])
        manifest=json.loads((bundle/'manifest.json').read_text());report=json.loads((run/'results.json').read_text())
        self.assertTrue(report['pass']);self.assertEqual(report['different_defined_bytes'],0)
        self.assertEqual(report['excluded_draws'],[4,5,6,7]);self.assertEqual(report['n3_acceptance'],'incomplete')
        self.assertEqual(manifest['render_area'],[298,218]);self.assertEqual(len(report['runs']),2)
        actual=(run/(manifest['cases'][-1]['id']+'.bgra')).read_bytes();expected=(bundle/'expected.bgra').read_bytes()
        self.assertEqual(len(actual),320*256*4)
        for y in range(218):self.assertEqual(actual[y*1280:y*1280+298*4],expected[y*1280:y*1280+298*4])
        self.assertEqual(report['executable_sha256'],hashlib.sha256(Path(CPU).read_bytes()).hexdigest())

    def test_invalid_raster_state_is_refused(self):
        bundle=Path(os.environ['BIGSURF_CA_MASK_BUNDLE']);original=json.loads((bundle/'manifest.json').read_text())['cases'][0]
        for change,diagnostic in [({'scissor':[0,0,321,256]},'scissor extent'),({'viewport':[0,0,0,256,0,1]},'viewport extent/depth')]:
            with self.subTest(change=change),tempfile.TemporaryDirectory() as tmp:
                root=Path(tmp);spec=root/'case.json';spec.write_text(json.dumps(dict(original,**change)));target=root/'out'
                result=subprocess.run([CPU,str(bundle),str(spec),str(target)],capture_output=True,text=True,timeout=120)
                self.assertEqual(result.returncode,2);self.assertIn(diagnostic,result.stderr);self.assertFalse(target.exists())

@unittest.skipUnless(os.environ.get('BIGSURF_CA_GRAPH_BUNDLE') and os.environ.get('BIGSURF_CA_GRAPH_RUN') and CPU,'set graph replay evidence')
class GraphTests(unittest.TestCase):
    def test_all_passes_and_generated_resource_provenance(self):
        bundle=Path(os.environ['BIGSURF_CA_GRAPH_BUNDLE']);run=Path(os.environ['BIGSURF_CA_GRAPH_RUN'])
        manifest=json.loads((bundle/'manifest.json').read_text());report=json.loads((run/'results.json').read_text())
        self.assertEqual(report['draw_ids'],[2,3,4,5,6,7]);self.assertEqual(len(report['passes']),3)
        self.assertEqual(report['executable_sha256'],hashlib.sha256(Path(CPU).read_bytes()).hexdigest())
        self.assertEqual(report['bundle_sha256'],hashlib.sha256((bundle/'files.json').read_bytes()).hexdigest())
        generated={};seen=[];links=[]
        for name,p in zip(manifest['passes'],report['passes']):
            m=json.loads((bundle/name/'manifest.json').read_text());previous_aux=None
            for case,r in zip(m['cases'],p['report']['runs']):
                self.assertEqual(r['exit'],0);seen.append(r['id'])
                for t in r['texture_inputs']:
                    if t['generated']:
                        self.assertEqual(t['sha256'],generated[t['resource']]);links.append((r['id'],t['resource']))
                if previous_aux is not None:self.assertEqual(r['auxiliary_input_sha256'],previous_aux)
                previous_aux=r.get('auxiliary_output_sha256')
            generated[m['primary_resource']]=p['report']['runs'][-1]['output_sha256']
        self.assertEqual(len(seen),6)
        self.assertEqual(links,[('ca-rounded-shadow-5',3),('ca-rounded-shadow-7',5)])
        # Final-frame equality alone cannot pass a graph with a failing intermediate.
        self.assertEqual(report['pass'],all(p['report']['pass'] for p in report['passes']) and report['different_bytes']==0)
        self.assertEqual(report['n3_acceptance'],'incomplete')

@unittest.skipUnless(os.environ.get('BIGSURF_CA_GRADIENT_BUNDLE') and os.environ.get('BIGSURF_CA_GRADIENT_CPU') and os.environ.get('BIGSURF_CA_GRADIENT_INTEL') and os.environ.get('BIGSURF_CA_GRADIENT_NATIVE'),'set gradient replay evidence')
class GradientReplayTests(unittest.TestCase):
    def test_native_and_portable_full_scene_evidence(self):
        bundle=Path(os.environ['BIGSURF_CA_GRADIENT_BUNDLE']);manifest=json.loads((bundle/'manifest.json').read_text())
        native=json.loads((Path(os.environ['BIGSURF_CA_GRADIENT_NATIVE'])/'results.json').read_text())
        self.assertTrue(native['pass']);self.assertEqual(native['draws'],8)
        self.assertEqual(manifest['draw_ids'],list(range(8,16)))
        for backend in ('CPU','INTEL'):
            with self.subTest(backend=backend):
                root=Path(os.environ['BIGSURF_CA_GRADIENT_'+backend]);report=json.loads((root/'results.json').read_text())
                self.assertEqual(report['draw_ids'],manifest['draw_ids']);self.assertEqual(len(report['passes']),3)
                self.assertEqual(report['bundle_sha256'],hashlib.sha256((bundle/'files.json').read_bytes()).hexdigest())
                seen=[];generated={};links=[]
                for name,record in zip(manifest['passes'],report['passes']):
                    case=json.loads((bundle/name/'manifest.json').read_text());previous_aux=None
                    self.assertEqual(len(record['report']['runs']),len(case['cases']))
                    for run in record['report']['runs']:
                        seen.append(run['id']);self.assertEqual(run['exit'],0)
                        self.assertEqual(run['output_sha256'],hashlib.sha256((root/name/(run['id']+'.bgra')).read_bytes()).hexdigest())
                        if previous_aux:self.assertEqual(run['auxiliary_input_sha256'],previous_aux)
                        previous_aux=run.get('auxiliary_output_sha256')
                        for texture in run['texture_inputs']:
                            if texture['generated']:
                                self.assertEqual(texture['sha256'],generated[texture['resource']]);links.append(texture['resource'])
                    generated[case['primary_resource']]=record['report']['runs'][-1]['output_sha256']
                self.assertEqual(len(seen),8);self.assertEqual(links,[3,5])
                final=(root/manifest['passes'][-1]/(seen[-1]+'.bgra')).read_bytes();expected=(bundle/'expected.bgra').read_bytes()
                self.assertEqual(len(final),len(expected));different=sum(a!=b for a,b in zip(final,expected))
                self.assertEqual(report['different_bytes'],different)
                self.assertEqual(report['pass'],different==0 and all(p['report']['pass'] for p in report['passes']))
                self.assertEqual(report['n3_acceptance'],'incomplete')

if __name__=='__main__':unittest.main()
