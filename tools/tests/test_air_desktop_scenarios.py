"""Captured transform and clipped scrolling replay evidence."""
import hashlib
import json
import os
from pathlib import Path
import unittest

EVIDENCE=os.environ.get('BIGSURF_SCENARIO_EVIDENCE')

@unittest.skipUnless(EVIDENCE,'set transform/scroll evidence root')
class DesktopScenarios(unittest.TestCase):
    def setUp(self):
        self.root=Path(EVIDENCE);self.capture=self.root/'ca-transforms-scroll-v2/capture'
        self.state=json.loads((self.capture/'capture.json').read_text())

    def final_pixels(self,scene,backend):
        bundle=self.root/f'ca-v2-{scene}-bundle';output=self.root/f'ca-v2-{scene}-{backend}'
        manifest=json.loads((bundle/'manifest.json').read_text());last=manifest['passes'][-1]
        case=json.loads((bundle/last/'manifest.json').read_text())['cases'][-1]
        return (output/last/(case['id']+'.bgra')).read_bytes()

    def test_capture_and_complete_native_replays(self):
        report=json.loads((self.capture.parent/'report.json').read_text())
        for name,digest in report['artifacts'].items():
            self.assertEqual(hashlib.sha256((self.capture/name).read_bytes()).hexdigest(),digest)
        self.assertEqual({f['scene'] for f in self.state['frames']},{'solid','rounded-shadow','gradient-text','transformed','scroll-start','scroll-end'})
        for scene in ('transformed','scroll-start','scroll-end'):
            expected=(self.capture/(scene+'.bgra')).read_bytes()
            output=self.root/f'ca-v2-{scene}-native';native=json.loads((output/'results.json').read_text())
            self.assertTrue(native['pass']);self.assertEqual(len(native['runs']),2)
            for initial in (0,1):self.assertEqual((output/f'initial-{initial}.bgra').read_bytes(),expected)
            ids=[d['id'] for d in self.state['draws'] if d['scene']==scene]
            for backend in ('cpu','intel'):
                replay=json.loads((self.root/f'ca-v2-{scene}-{backend}/results.json').read_text())
                self.assertEqual(replay['draw_ids'],ids)
                self.assertTrue(all(r['exit']==0 for p in replay['passes'] for r in p['report']['runs']))

    def test_scrolling_full_pixel_oracle(self):
        colors=[bytes([0,0,255,255]),bytes([0,255,0,255]),bytes([255,0,0,255])]
        for scene,offset in [('scroll-start',0),('scroll-end',24)]:
            expected=bytearray()
            for y in range(128):
                # Readback is bottom-up; the layer viewport starts at y=16.
                content_y=127-y-16+offset
                for x in range(256):
                    expected.extend(colors[(content_y//32)%3] if 32<=x<192 and 16<=y<112 else bytes([0,0,0,255]))
            self.assertEqual((self.capture/(scene+'.bgra')).read_bytes(),expected)
            for backend in ('cpu','intel'):
                self.assertEqual(self.final_pixels(scene,backend),expected)
                report=json.loads((self.root/f'ca-v2-{scene}-{backend}/results.json').read_text())
                self.assertTrue(report['pass']);self.assertEqual(report['different_bytes'],0)

    def test_transform_mismatch_remains_visible(self):
        expected=(self.capture/'transformed.bgra').read_bytes()
        for backend in ('cpu','intel'):
            actual=self.final_pixels('transformed',backend)
            report=json.loads((self.root/f'ca-v2-transformed-{backend}/results.json').read_text())
            difference=sum(a!=b for a,b in zip(actual,expected))
            self.assertEqual(len(actual),len(expected));self.assertGreater(difference,0)
            self.assertEqual(report['different_bytes'],difference);self.assertFalse(report['pass'])

if __name__=='__main__':unittest.main()
