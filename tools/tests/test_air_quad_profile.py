"""Experimental quad profile: measured grouping, exact scene, and refusal boundaries."""
import json
import os
from pathlib import Path
import struct
import unittest

EVIDENCE=os.environ.get('BIGSURF_QUAD_PROFILE_EVIDENCE')

@unittest.skipUnless(EVIDENCE,'set quad profile evidence root')
class QuadProfile(unittest.TestCase):
    def test_native_pairs_share_edges_and_coverage_is_local(self):
        root=Path(EVIDENCE)
        indices=list(struct.iter_unpack('<3H',(root/'perspective-bundle-v2/encoder-17/draw-0038-index-0.bin').read_bytes()[:108]))
        native=list(struct.iter_unpack('<4e',(root/'perspective-primitive-identity/identity/native-0.rgba16').read_bytes()))
        mixed=0;pairs=set()
        for row in native:
            if row==(0,0,0,1):continue
            ids=set(map(int,row));self.assertLessEqual(len(ids),2)
            if len(ids)==2:
                a,b=sorted(ids);self.assertEqual(len(set(indices[a])&set(indices[b])),2)
                pairs.add((a,b));mixed+=1
        self.assertEqual(mixed,1006);self.assertEqual(len(pairs),15)
        # Global primitive pairing failed; the validated model resolves each quad.
        global_model=json.loads((root/'quad-topology-check.json').read_text())
        self.assertEqual(len(global_model['contradictions']),420)
        local_model=json.loads((root/'perspective-primitive-coverage/results.json').read_text())
        self.assertEqual(len(local_model['commands']),18)
        self.assertTrue(all(c['exit']==0 for c in local_model['commands']))
        self.assertEqual(local_model['contradictions'],[])
        self.assertEqual(local_model['group_counts'],{'1':2784,'2':258})
        self.assertEqual(local_model['mixed_pixels'],1006)

    def test_original_grouped_frame_and_negative_contracts(self):
        root=Path(EVIDENCE)
        data=(root/'quad-profile-probe/perspective-v11.bin').read_bytes()
        self.assertEqual(len(data),256*128*16)
        for initial in [0,1]:self.assertEqual(data[:256*128*4],(root/f'perspective-native/initial-{initial}.bgra').read_bytes())
        expected={'unknown-profile':'unknown quad profile','incomplete-triangle':'requires triangle lists',
                  'overlapping-triangles':'nonoverlapping triangle coverage','memory-writing-fragment':'side-effect-free fragment shader'}
        report=json.loads((root/'quad-profile-negatives-v11/results.json').read_text())
        self.assertEqual({r['id'] for r in report['runs']},set(expected))
        for row in report['runs']:
            self.assertEqual(row['exit'],2);self.assertFalse(row['output_exists'])
            self.assertIn(expected[row['id']],(root/'quad-profile-negatives-v11'/(row['id']+'.log')).read_text())

    def test_default_mode_regressions(self):
        root=Path(EVIDENCE);report=json.loads((root/'cpu-quad-profile-default-v11/results.json').read_text())
        self.assertEqual(len(report['cases']),327)
        self.assertTrue(all(c['exit']==0 and c['matches_oracle'] for c in report['cases']))
        self.assertEqual({c['id'] for c in report['cases'] if not c['pass']},{'float-strict-sign','half-strict-sign'})
        scenes=json.loads((root/'scenes-quad-profile-default-v11/results.json').read_text())
        self.assertEqual(scenes['executable_sha256'],report['cpu_sha256'])
        self.assertEqual(len(scenes['runs']),11)
        self.assertTrue(all(c['exit']==0 and c['pass'] for c in scenes['runs']))
        negatives=json.loads((root/'quad-profile-negatives-v11/results.json').read_text())
        self.assertEqual(negatives['executable_sha256'],report['cpu_sha256'])

    def test_historical_pre_intel_stage_refuses_mode_and_keeps_default(self):
        root=Path(EVIDENCE);negative=json.loads((root/'quad-profile-intel-rejection/results.json').read_text())
        self.assertEqual(negative['exit'],2);self.assertFalse(negative['output_exists'])
        self.assertIn('Intel implementation pending',(root/'quad-profile-intel-rejection/run.log').read_text())
        report=json.loads((root/'intel-quad-profile-default/results.json').read_text())
        self.assertEqual(len(report['cases']),329)
        self.assertTrue(all(c['exit']==0 and c['matches_oracle'] for c in report['cases']))
        self.assertEqual({c['id'] for c in report['cases'] if not c['pass']},{'float-strict-sign','half-strict-sign'})
