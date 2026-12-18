"""Runtime-disabled discard still changes native derivative grouping."""
import json
import os
from pathlib import Path
import unittest

EVIDENCE=os.environ.get('BIGSURF_QUAD_PROFILE_EVIDENCE')

@unittest.skipUnless(EVIDENCE,'set quad profile evidence root')
class UniformDiscard(unittest.TestCase):
    def test_native_split_equivalence_and_disabled_discard(self):
        root=Path(EVIDENCE);base=root/'quad-uniform-discard-v2';split=root/'quad-uniform-discard-split-v2'
        rows=json.loads((split/'results.json').read_text());self.assertEqual(len(rows),4)
        for row in rows:
            self.assertEqual(row['exit'],0);self.assertEqual(row['different_pixels'],0)
            a=(base/row['id']/'native.rgba16').read_bytes();b=(split/row['id']/'native.rgba16').read_bytes()
            self.assertEqual(len(a),256*128*8);self.assertEqual(a,b)
        grouped=(root/'quad-raster-controls-v2/full/native.rgba16').read_bytes()
        for function in ['uniform_discard','uniform_branch']:
            cases=[]
            for enabled in [0,1]:
                path=base/f'{function}-{enabled}'
                self.assertEqual((path/'assets/control.bin').read_bytes(),enabled.to_bytes(4,'little'))
                cases.append(json.loads((path/'cases.json').read_text()))
                self.assertEqual(cases[-1][-1]['fragment_buffers'][-1],{'slot':13,'input':'control.bin','offset':0})
            self.assertEqual(*cases)
            disabled=(base/f'{function}-0/native.rgba16').read_bytes()
            self.assertEqual(sum(disabled[i:i+8]!=grouped[i:i+8] for i in range(0,len(grouped),8)),484)

    def test_current_backend_failures_are_retained(self):
        root=Path(EVIDENCE)/'quad-uniform-discard-v2'
        names=['uniform_discard-0','uniform_discard-1','uniform_branch-0','uniform_branch-1']
        for backend,expected in [('cpu',[491,487,491,8]),('intel',[484,480,484,0])]:
            report=json.loads((root/(backend+'-results.json')).read_text())
            self.assertEqual([r['id'] for r in report['runs']],names)
            self.assertTrue(all(r['exit']==0 for r in report['runs']))
            for name,count in zip(names,expected):
                native=(root/name/'native.rgba16').read_bytes();actual=(root/name/backend/'ca-perspective-38.rgba16').read_bytes()
                self.assertEqual(len(actual),len(native))
                self.assertEqual(sum(native[i:i+8]!=actual[i:i+8] for i in range(0,len(native),8)),count)

    def test_expanded_admission_still_regresses_original(self):
        root=Path(EVIDENCE);path=root/'quad-uniform-discard'
        self.assertIn('quad admission merge=0',(path/'original-admission.log').read_text())
        candidate=(path/'original-admission.bin').read_bytes();self.assertEqual(len(candidate),256*128*16)
        native=(root/'perspective-native/initial-0.bgra').read_bytes()
        self.assertEqual(sum(a!=b for a,b in zip(candidate[:len(native)],native)),2)
        patch=(path/'rejected-admission.patch').read_text()
        self.assertIn('nir_opt_if',patch);self.assertIn('nir_opt_remove_phis',patch)
