"""Native geometry controls and the surviving shared-edge clipping contract."""
import json
import os
from pathlib import Path
import struct
import unittest

EVIDENCE=os.environ.get('BIGSURF_QUAD_PROFILE_EVIDENCE')

@unittest.skipUnless(EVIDENCE,'set quad profile evidence root')
class QuadGeometry(unittest.TestCase):
    def test_duplicate_and_nonindexed_draws(self):
        root=Path(EVIDENCE);base=root/'quad-geometry-controls'
        original=root/'perspective-derivatives-current/dxdy/assets'
        vertices=(original/'draw-0038-vertex-1.bin').read_bytes()
        indices=struct.unpack('<54H',(original/'draw-0038-index-0.bin').read_bytes()[:108])
        expanded=b''.join(vertices[i*48:(i+1)*48] for i in indices)
        outputs=[]
        for name in ['duplicate-indexed','nonindexed']:
            path=base/name
            self.assertEqual((path/'assets/draw-0038-vertex-1.bin').read_bytes(),expanded)
            cases=json.loads((path/'cases.json').read_text());state=json.loads((path/'capture/capture.json').read_text())
            draw=next(d for d in state['draws'] if d['id']==38)
            self.assertEqual(draw['arguments']['indexed'],name=='duplicate-indexed')
            self.assertEqual('index_buffer' in cases[-1],name=='duplicate-indexed')
            native=(path/'native.rgba16').read_bytes();actual=(path/'intel/ca-perspective-38.rgba16').read_bytes()
            self.assertEqual(len(native),256*128*8);self.assertEqual(native,actual);outputs.append(native)
        self.assertEqual(*outputs)

    def test_native_merges_only_surviving_shared_edges(self):
        root=Path(EVIDENCE);base=root/'quad-geometry-controls'
        for name in ['clip-near','clip-far']:
            a=base/name/'assets';indices=list(struct.iter_unpack('<3H',(a/'draw-0038-index-0.bin').read_bytes()[:108]))
            data=(a/'draw-0038-vertex-1.bin').read_bytes();matrix=struct.unpack('<16f',(a/'draw-0038-vertex-2.bin').read_bytes()[:64])
            inside={}
            for i in set(v for t in indices for v in t):
                v=struct.unpack_from('<4f',data,i*48)
                x,y,z,w=[sum(matrix[col*4+row]*v[col] for col in range(4)) for row in range(4)]
                inside[i]=-w<=x<=w and -w<=y<=w and 0<=z<=w
            self.assertTrue(any(inside.values()));self.assertFalse(all(inside.values()))
            image=(root/'quad-clipped-identity'/name/'native.rgba16').read_bytes();mixed=0
            for row in struct.iter_unpack('<4e',image):
                if row==(0,0,0,1) or len(set(row))==1:continue
                ids=set(map(int,row));self.assertEqual(len(ids),2)
                first,second=ids;shared=set(indices[first])&set(indices[second]);self.assertEqual(len(shared),2)
                self.assertTrue(all(inside[v] for v in shared));mixed+=1
            self.assertGreater(mixed,0)
        models=json.loads((root/'quad-clipped-edge-model.json').read_text())
        self.assertTrue(all(not m['contradictions'] for m in models))
        prior=json.loads((root/'quad-clipped-group-model.json').read_text())
        self.assertEqual(len(prior[1]['contradictions']),180)

    def test_clipping_failures_remain_visible(self):
        root=Path(EVIDENCE)/'quad-geometry-controls'
        expected={'cpu':[12,12,487,545],'intel':[0,0,294,373]}
        names=['duplicate-indexed','nonindexed','clip-near','clip-far']
        native=json.loads((root/'native-results.json').read_text())
        self.assertEqual([c['id'] for c in native],names);self.assertTrue(all(c['exit']==0 for c in native))
        for backend,counts in expected.items():
            report=json.loads((root/(backend+'-results.json')).read_text())
            self.assertEqual([r['exit'] for r in report['runs']],[0]*4)
            for name,count in zip(names,counts):
                path=root/name;a=(path/'native.rgba16').read_bytes();b=(path/backend/'ca-perspective-38.rgba16').read_bytes()
                self.assertEqual(len(a),len(b))
                self.assertEqual(sum(a[i:i+8]!=b[i:i+8] for i in range(0,len(a),8)),count)
