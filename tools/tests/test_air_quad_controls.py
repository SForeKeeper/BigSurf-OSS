"""Native derivative controls for primitive order, scissor and winding."""
import json
import os
from pathlib import Path
import struct
import unittest

EVIDENCE=os.environ.get('BIGSURF_QUAD_PROFILE_EVIDENCE')

@unittest.skipUnless(EVIDENCE,'set quad profile evidence root')
class QuadControls(unittest.TestCase):
    def test_order_controls_exact_on_both_backends(self):
        root=Path(EVIDENCE)
        for backend,folder in [('cpu-v2','quad-order-controls'),('intel-v2','quad-order-controls-intel')]:
            report=json.loads((root/folder/(backend+'-results.json')).read_text())
            self.assertEqual(len(report['runs']),5)
            for row in report['runs']:
                self.assertEqual(row['exit'],0);self.assertEqual(row['different_pixels'],0)
                native=(root/'perspective-quad-grouping-current'/str(row['group'])/'native.rgba16').read_bytes()
                actual=(root/folder/str(row['group'])/backend/'ca-perspective-38.rgba16').read_bytes()
                self.assertEqual(len(actual),256*128*8);self.assertEqual(actual,native)

    def test_raster_controls_and_intel_native_pixels(self):
        root=Path(EVIDENCE)/'quad-raster-controls-v2'
        controls=json.loads((root/'native-results.json').read_text())
        self.assertEqual(len(controls),8)
        report=json.loads((root/'intel-results.json').read_text())
        self.assertEqual({r['id'] for r in report['runs']},{c['id'] for c in controls})
        for c in controls:
            self.assertEqual(c['exit'],0);path=root/c['id']
            state=json.loads((path/'capture/capture.json').read_text())
            draw=next(d for d in state['draws'] if d['id']==38)
            cases=json.loads((path/'cases.json').read_text())
            self.assertEqual(cases[-1]['scissor'],draw['scissor'])
            self.assertTrue(all(x['quad_profile']=='apple-g13-experimental' for x in cases))
            if c['scissor']:self.assertEqual(draw['scissor'],c['scissor'])
            native=(path/'native.rgba16').read_bytes();actual=(path/'intel/ca-perspective-38.rgba16').read_bytes()
            self.assertEqual(len(actual),256*128*8);self.assertEqual(native,actual)
            runs=json.loads((path/'intel/runs.json').read_text())['runs']
            self.assertEqual(len(runs),2);self.assertTrue(all(r['exit']==0 for r in runs))
        original=(root/'full/assets/draw-0038-index-0.bin').read_bytes()
        reversed_data=(root/'reverse-winding/assets/draw-0038-index-0.bin').read_bytes()
        expected=b''.join(struct.pack('<3H',a,c,b) for a,b,c in struct.iter_unpack('<3H',original[:108]))+original[108:]
        self.assertEqual(reversed_data,expected)
        self.assertNotEqual(original[:108],reversed_data[:108])

    def test_cpu_interpolation_gap_is_retained(self):
        root=Path(EVIDENCE);path=root/'quad-raster-controls-v2'
        report=json.loads((path/'cpu-results.json').read_text())
        expected={'full':21,'odd-left':17,'odd-top':21,'small-odd':0,'small-even':0,'bottom-quad':0,'reverse-winding':21,'reverse-winding-small':0}
        self.assertEqual({r['id']:r['different_pixels'] for r in report['runs']},expected)
        correlation=json.loads((root/'quad-raster-input-correlation.json').read_text())
        half=set(map(tuple,correlation['half_input_differences']));self.assertEqual(len(half),8)
        native=(path/'full/native.rgba16').read_bytes();cpu=(path/'full/cpu/ca-perspective-38.rgba16').read_bytes()
        mismatches=[(i%256,i//256) for i in range(256*128) if native[i*8:i*8+8]!=cpu[i*8:i*8+8]]
        self.assertEqual(len(mismatches),21)
        unmatched=[(x,y) for x,y in mismatches if not any(x//2==a//2 and y//2==b//2 for a,b in half)]
        self.assertEqual(unmatched,[(23,116)])
