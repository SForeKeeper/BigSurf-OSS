"""Source framebuffer fetch distinguishes native discard quad grouping."""
import json
import os
from pathlib import Path
import unittest
ROOT=os.environ.get('BIGSURF_QUAD_FETCH_ROOT')

def different(a,b):
    if len(a)!=len(b):raise AssertionError('pixel extent differs')
    return sum(a[i:i+8]!=b[i:i+8] for i in range(0,len(a),8))

@unittest.skipUnless(ROOT,'set quad fetch evaluation root')
class QuadFetch(unittest.TestCase):
    def test_native_matched_fetch_and_split_controls(self):
        root=Path(ROOT);expected=[484,480,484,0]
        names=['discard-0','discard-1','branch-0','branch-1']
        for name,count in zip(names,expected):
            fetch=(root/'quad-fetch-discard'/('fetch_'+name)/'native.rgba16').read_bytes()
            split=(root/'quad-fetch-discard-split'/('fetch_'+name)/'native.rgba16').read_bytes()
            plain=(root/'quad-uniform-discard-v2'/('uniform_'+name)/'native.rgba16').read_bytes()
            self.assertEqual(split,plain);self.assertEqual(different(fetch,split),count)
        air=(root/'quad-fetch-discard/probe.ll').read_text()
        self.assertIn('@probe_fetch_discard',air);self.assertIn('@probe_fetch_branch',air)
        self.assertIn('!"air.arg_name", !"previous"',air)

    def test_intel_matches_all_eight_controls_and_cpu_residuals(self):
        root=Path(ROOT)/'quad-fetch-admission'
        for backend,counts in [('intel',[0]*8),('cpu',[12,12,12,8,21,21,21,8])]:
            rows=json.loads((root/(backend+'-results.json')).read_text())['runs']
            self.assertEqual(len(rows),8)
            for row,count in zip(rows,counts):
                self.assertEqual(row['exit'],0)
                case=root/row['id'];native=(case/'native.rgba16').read_bytes()
                actual=(case/backend/'ca-perspective-38.rgba16').read_bytes()
                self.assertEqual(len(actual),256*128*8);self.assertEqual(different(actual,native),count)

    def test_original_all_planes_are_preserved(self):
        root=Path(ROOT);native=(root/'perspective-native/initial-0.bgra').read_bytes()
        for backend,old in [('cpu','quad-arithmetic-original.bin'),('intel','quad-flow-controls-v3/intel-original.bin')]:
            current=(root/'quad-fetch-admission'/(backend+'-original.bin')).read_bytes()
            self.assertEqual(len(current),256*128*16)
            self.assertEqual(current[:len(native)],native)
            self.assertEqual(current,(root/old).read_bytes())

    def test_other_flow_controls_match_intel(self):
        root=Path(ROOT)/'quad-fetch-flow'
        rows=json.loads((root/'intel-results.json').read_text())['runs']
        self.assertEqual([r['id'] for r in rows],['discard','select','loop','discard_varying','position_select'])
        for row in rows:
            self.assertEqual(row['exit'],0);case=root/row['id']
            self.assertEqual((case/'intel/ca-perspective-38.rgba16').read_bytes(),(case/'native.rgba16').read_bytes())

    def test_default_corpus_and_scene_regressions(self):
        root=Path(ROOT)
        for backend,count in [('cpu',347),('intel',349)]:
            rows=json.loads((root/(backend+'-quad-fetch-admission')/'results.json').read_text())['cases']
            self.assertEqual(len(rows),count);self.assertTrue(all(r['exit']==0 and r['matches_oracle'] for r in rows))
            self.assertEqual({r['id'] for r in rows if not r['pass']},{'float-strict-sign','half-strict-sign'})
            scenes=json.loads((root/('checkpoint-'+backend+'-quad-fetch')/'results.json').read_text())['runs']
            self.assertEqual(len(scenes),12)
            for row in scenes:self.assertEqual(row['different_bytes'],2 if row['scene']=='perspective' else 0)

if __name__=='__main__':unittest.main()
