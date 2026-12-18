"""Intel capture/resolve/replay: native pixels, admission, and default regressions."""
import json
import hashlib
import os
from pathlib import Path
import unittest

EVIDENCE=os.environ.get('BIGSURF_QUAD_PROFILE_EVIDENCE')

@unittest.skipUnless(EVIDENCE,'set quad profile evidence root')
class IntelQuadProfile(unittest.TestCase):
    def test_original_grouped_frame(self):
        root=Path(EVIDENCE)
        report=json.loads((root/'quad-profile-intel-v2/results.json').read_text())
        self.assertEqual([(r['id'],r['exit']) for r in report['runs']], [('focused',0),('corpus',1),('scenes',0)])
        data=(root/'quad-profile-intel-v2/output.bin').read_bytes()
        self.assertEqual(len(data),256*128*16)
        for initial in [0,1]:
            self.assertEqual(data[:256*128*4],(root/f'perspective-native/initial-{initial}.bgra').read_bytes())
        self.assertIn('device_id=a780',(root/'quad-profile-intel-v2/focused.log').read_text())

    def test_refusals_without_abort_or_output(self):
        root=Path(EVIDENCE);path=root/'quad-profile-intel-negatives-v2'
        report=json.loads((path/'results.json').read_text())
        expected={'unknown-profile':'unknown quad profile', 'incomplete-triangle':'graphics draw state unsupported',
                  'overlapping-triangles':'nonoverlapping triangle coverage',
                  'memory-writing-fragment':'side-effect-free fragment shader'}
        self.assertEqual({r['id'] for r in report['runs']},set(expected))
        for row in report['runs']:
            self.assertEqual(row['exit'],2);self.assertFalse(row['output_exists'])
            self.assertIn(expected[row['id']],(path/(row['id']+'.log')).read_text())

    def test_default_regressions_and_snapshot_identity(self):
        root=Path(EVIDENCE)
        corpus=json.loads((root/'intel-quad-capture-default-v2/results.json').read_text())
        self.assertEqual(len(corpus['cases']),329)
        self.assertTrue(all(c['exit']==0 and c['matches_oracle'] for c in corpus['cases']))
        self.assertEqual({c['id'] for c in corpus['cases'] if not c['pass']},{'float-strict-sign','half-strict-sign'})
        scenes=json.loads((root/'scenes-intel-quad-capture-default-v2/results.json').read_text())
        self.assertEqual(len(scenes['runs']),11)
        self.assertTrue(all(c['exit']==0 and c['pass'] for c in scenes['runs']))
        focused=json.loads((root/'quad-profile-intel-v2/results.json').read_text())
        negative=json.loads((root/'quad-profile-intel-negatives-v2/results.json').read_text())
        self.assertEqual(scenes['executable_sha256'],focused['executable_sha256'])
        self.assertEqual(negative['executable_sha256'],focused['executable_sha256'])
        build_path=root/'quad-profile-intel-v2/build.json'
        build=json.loads(build_path.read_text())
        self.assertEqual(build['executable_sha256'],focused['executable_sha256'])
        self.assertEqual(corpus['build_sha256'],hashlib.sha256(build_path.read_bytes()).hexdigest())
