"""Vertex clip capture: surviving-edge behavior, refusals, and regressions."""
import hashlib
import json
import os
import struct
from pathlib import Path
import unittest

EVIDENCE=os.environ.get('BIGSURF_QUAD_PROFILE_EVIDENCE')

@unittest.skipUnless(EVIDENCE,'set quad profile evidence root')
class QuadClipCapture(unittest.TestCase):
    def test_focused_native_frame_and_default_regressions(self):
        root=Path(EVIDENCE)
        for backend,count in [('cpu',327),('intel',329)]:
            focused=root/f'quad-profile-{backend}-clip-v2'
            report=json.loads((focused/'results.json').read_text())
            self.assertEqual(report['runs'][0]['exit'],0)
            image=(focused/'output.bin').read_bytes();self.assertEqual(len(image),256*128*16)
            for initial in [0,1]:self.assertEqual(image[:256*128*4],(root/f'perspective-native/initial-{initial}.bgra').read_bytes())
            corpus=json.loads((root/f'{backend}-quad-clip-default-v2/results.json').read_text())
            self.assertEqual(len(corpus['cases']),count)
            self.assertTrue(all(c['exit']==0 and c['matches_oracle'] for c in corpus['cases']))
            self.assertEqual({c['id'] for c in corpus['cases'] if not c['pass']},{'float-strict-sign','half-strict-sign'})
            scenes=json.loads((root/f'scenes-{backend}-quad-clip-default-v2/results.json').read_text())
            self.assertEqual(len(scenes['runs']),11);self.assertTrue(all(c['exit']==0 and c['pass'] for c in scenes['runs']))
            self.assertEqual(scenes['executable_sha256'],report['executable_sha256'])
            if backend=='cpu':self.assertEqual(corpus['cpu_sha256'],report['executable_sha256'])
            else:
                build=focused/'build.json';self.assertEqual(corpus['build_sha256'],hashlib.sha256(build.read_bytes()).hexdigest())
                self.assertEqual(json.loads(build.read_text())['executable_sha256'],report['executable_sha256'])

    def test_refusal_boundaries(self):
        root=Path(EVIDENCE)
        for backend in ['cpu','intel']:
            path=root/f'quad-profile-{backend}-clip-v2-negatives';report=json.loads((path/'results.json').read_text())
            expected={'unknown-profile':'unknown quad profile','incomplete-triangle':'requires triangle lists' if backend=='cpu' else 'graphics draw state unsupported','overlapping-triangles':'nonoverlapping triangle coverage','memory-writing-fragment':'side-effect-free fragment shader'}
            self.assertEqual({r['id'] for r in report['runs']},set(expected))
            for row in report['runs']:
                self.assertEqual(row['exit'],2);self.assertFalse(row['output_exists'])
                self.assertIn(expected[row['id']],(path/(row['id']+'.log')).read_text())
            focused=json.loads((root/f'quad-profile-{backend}-clip-v2/results.json').read_text())
            self.assertEqual(report['executable_sha256'],focused['executable_sha256'])

    def test_clipped_images_improve_and_remaining_errors_are_counted(self):
        root=Path(EVIDENCE);base=root/'quad-geometry-controls'
        expected={'cpu':[12,12,351,421],'intel':[0,0,115,154]}
        names=['duplicate-indexed','nonindexed','clip-near','clip-far']
        for backend,counts in expected.items():
            report=json.loads((base/(backend+'-clip-v2-results.json')).read_text());self.assertEqual(len(report['runs']),4)
            self.assertTrue(all(r['exit']==0 for r in report['runs']))
            for name,count in zip(names,counts):
                path=base/name;native=(path/'native.rgba16').read_bytes();actual=(path/(backend+'-clip-v2')/'ca-perspective-38.rgba16').read_bytes()
                self.assertEqual(len(actual),len(native))
                self.assertEqual(sum(actual[i:i+8]!=native[i:i+8] for i in range(0,len(native),8)),count)
            focused=json.loads((root/f'quad-profile-{backend}-clip-v2/results.json').read_text())
            self.assertEqual(report['executable_sha256'],focused['executable_sha256'])

    def test_raster_controls_unchanged(self):
        root=Path(EVIDENCE)/'quad-raster-controls-v2'
        for backend in ['cpu','intel']:
            report=json.loads((root/(backend+'-clip-v2-results.json')).read_text());self.assertEqual(len(report['runs']),8)
            for row in report['runs']:
                self.assertEqual(row['exit'],0);path=root/row['id']
                self.assertEqual((path/(backend+'-clip-v2')/'ca-perspective-38.rgba16').read_bytes(),(path/backend/'ca-perspective-38.rgba16').read_bytes())

    def test_visible_neighbor_derivatives_follow_captured_half_inputs(self):
        root=Path(EVIDENCE)
        for name,eligible,explained in [('clip-near',7433,35),('clip-far',8627,63)]:
            identity=list(struct.iter_unpack('<4e',(root/'quad-clipped-identity'/name/'native.rgba16').read_bytes()))
            inputs={b:list(struct.iter_unpack('<4e',(root/'quad-clipped-inputs'/name/('native.rgba16' if b=='native' else 'intel/ca-perspective-38.rgba16')).read_bytes())) for b in ['native','intel']}
            outputs={b:(root/'quad-geometry-controls'/name/('native.rgba16' if b=='native' else 'intel-clip-v2/ca-perspective-38.rgba16')).read_bytes() for b in inputs}
            checked=differences=0
            for i,ids in enumerate(identity):
                if ids==(0,0,0,1):continue
                h,v=i^1,i^256
                if any(identity[j]==(0,0,0,1) for j in [h,v]):continue
                if identity[h][0]!=ids[1] or identity[v][0]!=ids[2]:continue
                left,right=(h,i) if i%256&1 else (i,h)
                top,bottom=(v,i) if i//256&1 else (i,v)
                for backend,values in inputs.items():
                    predicted=struct.pack('<4e',*[values[right][c]-values[left][c] for c in [0,1]],*[values[bottom][c]-values[top][c] for c in [0,1]])
                    self.assertEqual(predicted,outputs[backend][i*8:i*8+8],(name,backend,i%256,i//256))
                checked+=1
                differences+=outputs['native'][i*8:i*8+8]!=outputs['intel'][i*8:i*8+8]
            self.assertEqual((checked,differences),(eligible,explained))

    def test_remaining_clipped_input_differences(self):
        root=Path(EVIDENCE)
        for name,input_count,derivative_count,unmatched in [('clip-near',120,115,7),('clip-far',141,154,6)]:
            path=root/'quad-clipped-inputs'/name
            native=(path/'native.rgba16').read_bytes();actual=(path/'intel/ca-perspective-38.rgba16').read_bytes()
            self.assertEqual(len(actual),len(native))
            points={(i%256,i//256) for i in range(256*128) if native[i*8:i*8+8]!=actual[i*8:i*8+8]}
            self.assertEqual(len(points),input_count);quads={(x//2,y//2) for x,y in points}
            path=root/'quad-geometry-controls'/name
            native=(path/'native.rgba16').read_bytes();actual=(path/'intel-clip-v2/ca-perspective-38.rgba16').read_bytes()
            diff=[(i%256,i//256) for i in range(256*128) if native[i*8:i*8+8]!=actual[i*8:i*8+8]]
            self.assertEqual(len(diff),derivative_count)
            self.assertEqual(sum((x//2,y//2) not in quads for x,y in diff),unmatched)
