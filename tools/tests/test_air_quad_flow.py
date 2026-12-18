"""Native quad controls distinguish discard admission from divergent loops."""
import json
import os
from pathlib import Path
import unittest

EVIDENCE=os.environ.get('BIGSURF_QUAD_PROFILE_EVIDENCE')

@unittest.skipUnless(EVIDENCE,'set quad profile evidence root')
class QuadFlow(unittest.TestCase):
    def test_select_and_original_images_and_rejected_candidate(self):
        root=Path(EVIDENCE);base=root/'quad-flow-controls-v3'
        report=json.loads((base/'intel-results.json').read_text())
        self.assertEqual([r['exit'] for r in report['runs']],[0]*5)
        for name in ['select','position_select']:
            native=(base/name/'native.rgba16').read_bytes();actual=(base/name/'intel/ca-perspective-38.rgba16').read_bytes()
            self.assertEqual(len(actual),256*128*8);self.assertEqual(actual,native)
        candidate=(root/'quad-flow-controls/intel-original-v3.bin').read_bytes()[:256*128*4]
        native=(root/'perspective-native/initial-0.bgra').read_bytes()
        self.assertEqual(sum(a!=b for a,b in zip(candidate,native)),2)
        for backend in ['cpu','intel']:
            output=(base/(backend+'-original.bin')).read_bytes();self.assertEqual(len(output),256*128*16)
            for pattern in [0,1]:self.assertEqual(output[:256*128*4],(root/f'perspective-native/initial-{pattern}.bgra').read_bytes())

    def test_split_draw_native_controls_and_air(self):
        root=Path(EVIDENCE);base=root/'quad-flow-controls-v3';split=root/'quad-flow-split-v4'
        report=json.loads((split/'results.json').read_text());self.assertTrue(all(r['exit']==0 for r in report))
        self.assertEqual([r['different_pixels'] for r in report],[0,484,485,0,484])
        self.assertEqual((split/'discard/native.rgba16').read_bytes(),(base/'discard/native.rgba16').read_bytes())
        for name in ['discard','select','loop','discard_varying','position_select']:
            state=json.loads((split/name/'capture.json').read_text());draws=[d for d in state['draws'] if d['id']>=38]
            self.assertEqual(len(draws),18);self.assertTrue(all(d['arguments']['count']==3 for d in draws))
            indices=b''.join((split/name/d['index_buffer']['file']).read_bytes() for d in draws)
            self.assertEqual(indices,(base/name/'assets/draw-0038-index-0.bin').read_bytes()[:108])
        air=(base/'probe.ll').read_text();discard=air.split('@probe_discard(',1)[1].split('\n}',1)[0]
        self.assertLess(discard.index('@air.dfdx'),discard.index('@air.discard_fragment'))
        loop=air.split('@probe_loop(',1)[1].split('\n}',1)[0]
        self.assertIn('phi <2 x half>',loop);self.assertIn('!llvm.loop',loop)

    def test_remaining_errors_are_retained(self):
        root=Path(EVIDENCE)/'quad-flow-controls-v3'
        expected={'cpu':[301,21,207,487,22],'intel':[294,0,153,480,0]}
        for backend,counts in expected.items():
            report=json.loads((root/(backend+'-results.json')).read_text())
            self.assertEqual([r['different_pixels'] for r in report['runs']],counts)
            self.assertTrue(all(r['exit']==0 for r in report['runs']))
            for name,count in zip(['discard','select','loop','discard_varying','position_select'],counts):
                path=root/name;native=(path/'native.rgba16').read_bytes();actual=(path/backend/'ca-perspective-38.rgba16').read_bytes()
                self.assertEqual(len(actual),len(native));self.assertEqual(sum(actual[i:i+8]!=native[i:i+8] for i in range(0,len(native),8)),count)
