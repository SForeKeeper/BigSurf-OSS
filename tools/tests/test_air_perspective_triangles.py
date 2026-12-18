"""Evidence that native perspective derivatives change when adjacent triangles share a draw."""
import json
import os
from pathlib import Path
import struct
import unittest

EVIDENCE=os.environ.get('BIGSURF_PERSPECTIVE_TRIANGLES_EVIDENCE')
ROOT=Path(__file__).resolve().parents[2]

def pixel(path,x,y):return struct.unpack_from('<4e',path.read_bytes(),(y*256+x)*8)

@unittest.skipUnless(EVIDENCE,'set perspective triangle evidence root')
class PerspectiveTriangles(unittest.TestCase):
    def test_single_triangle_agreement_and_pair_difference(self):
        root=Path(EVIDENCE);base=root/'perspective-derivatives-current/dxdy'
        single=root/'perspective-triangles-current';pairs=root/'perspective-triangle-pairs-current'
        controls={0:[(24,116)],9:[(25,116)],14:[(82,27),(83,27)],15:[(82,26),(83,26)]}
        self.assertEqual(len(json.loads((single/'results.json').read_text())),18)
        for index,coords in controls.items():
            for x,y in coords:
                native=pixel(single/str(index)/'native.rgba16',x,y)
                cpu=pixel(single/str(index)/'cpu/ca-perspective-38.rgba16',x,y)
                self.assertEqual(native,cpu)
                self.assertEqual(cpu,pixel(base/'cpu/ca-perspective-38.rgba16',x,y))
        changed=0
        for group in json.loads((pairs/'results.json').read_text()):
            folder=pairs/str(group['triangle'])
            for index in group['indices']:
                for x,y in controls[index]:
                    native=pixel(folder/'native.rgba16',x,y)
                    cpu=pixel(folder/'cpu/ca-perspective-38.rgba16',x,y)
                    self.assertEqual(native,pixel(base/'native-0.rgba16',x,y))
                    self.assertEqual(cpu,pixel(base/'cpu/ca-perspective-38.rgba16',x,y))
                    changed+=native!=cpu
        self.assertEqual(changed,10)
        for x,y in [(82,26),(24,116)]:
            self.assertEqual(pixel(base/'cpu/ca-perspective-38.rgba16',x,y),pixel(base/'intel/ca-perspective-38.rgba16',x,y))

    def test_same_shader_resources_and_selected_indices(self):
        root=Path(EVIDENCE);base=root/'perspective-derivatives-current/dxdy'
        self.assertEqual((ROOT/'userspace/SurfinAir/corpus/perspective_derivative_probe.metal').read_bytes(),(base.parent/'probe.metal').read_bytes())
        original=(base/'assets/draw-0038-index-0.bin').read_bytes()
        for dirname in ['perspective-triangles-current','perspective-triangle-pairs-current']:
            folder=root/dirname
            for row in json.loads((folder/'results.json').read_text()):
                d=folder/str(row['triangle']);indices=row.get('indices',[row['triangle']])
                expected=b''.join(original[i*6:i*6+6] for i in indices)
                self.assertEqual((d/'assets/draw-0038-index-0.bin').read_bytes(),expected)
                self.assertEqual((d/'capture/draw-0038-index-0.bin').read_bytes(),expected)
                before=json.loads((base/'cases.json').read_text());after=json.loads((d/'cases.json').read_text())
                before[-1]['vertex_count']=len(indices)*3;self.assertEqual(after,before)
                runs=json.loads((d/'cpu/runs.json').read_text())['runs']
                self.assertEqual(len(runs),2);self.assertTrue(all(r['exit']==0 for r in runs))

    def test_native_quad_contains_multiple_primitives(self):
        root=Path(EVIDENCE);probe=root/'perspective-primitive-identity'
        self.assertEqual((ROOT/'userspace/SurfinAir/corpus/perspective_primitive_probe.metal').read_bytes(),(probe/'probe.metal').read_bytes())
        expected={(82,26):(15,15,14,14),(83,26):(15,15,14,14),
                  (82,27):(14,14,15,15),(83,27):(14,14,15,15),
                  (24,116):(0,9,0,0),(25,116):(9,0,0,0)}
        for initial in [0,1]:
            for (x,y),value in expected.items():
                self.assertEqual(pixel(probe/'identity'/f'native-{initial}.rgba16',x,y),value)

    def test_original_shader_split_draw_matches_portable(self):
        root=Path(EVIDENCE);split=root/'perspective-split-draw'
        original=json.loads((root/'ca-perspective/capture/capture.json').read_text())
        altered=json.loads((split/'capture/capture.json').read_text())
        before=next(d for d in original['draws'] if d['id']==38)
        draws=[d for d in altered['draws'] if d['scene']=='perspective']
        self.assertEqual(len(draws),19)
        all_indices=bytearray()
        for i,draw in enumerate(draws[1:]):
            adjusted=dict(draw);adjusted['id']=before['id']
            adjusted['arguments']=dict(draw['arguments'],count=54)
            adjusted['index_buffer']=before['index_buffer']
            self.assertEqual(adjusted,before)
            all_indices.extend((split/'capture'/draw['index_buffer']['file']).read_bytes())
        self.assertEqual(all_indices,(root/'ca-perspective/capture'/before['index_buffer']['file']).read_bytes()[:108])
        for initial,row in enumerate(json.loads((split/'results.json').read_text())):
            self.assertEqual(row['exit'],0)
            actual=(split/f'native-{initial}.bgra').read_bytes()
            self.assertEqual(len(actual),256*128*4)
            for backend,suffix in [('cpu',''),('intel','-v2')]:
                self.assertEqual(actual,(root/f'perspective-power-{backend}{suffix}/encoder-17/ca-perspective-38.bgra').read_bytes())
            grouped=(root/f'perspective-native/initial-{initial}.bgra').read_bytes()
            differences=[(i,a,b) for i,(a,b) in enumerate(zip(grouped,actual)) if a!=b]
            self.assertEqual(differences,[((26*256+82)*4+2,120,119),((116*256+24)*4+2,9,8)])
