"""Captured animation timing and text scaling, including unresolved CPU sampling."""
import hashlib
import json
import os
from pathlib import Path
import struct
import subprocess
import sys
import tempfile
import unittest

EVIDENCE = os.environ.get('BIGSURF_ANIMATION_SCALE_EVIDENCE')
SCENES = ('animation-start', 'animation-mid', 'animation-end', 'text-scale-1x', 'text-scale-2x')


@unittest.skipUnless(EVIDENCE, 'set animation/scale evaluation directory')
class AnimationScale(unittest.TestCase):
    def setUp(self):
        self.root = Path(EVIDENCE).resolve()
        self.capture = self.root / 'ca-animation-scale/capture'
        self.state = json.loads((self.capture / 'capture.json').read_text())

    def pixels(self, scene, backend):
        bundle = self.root / f'ca-as-{scene}-bundle'
        last = json.loads((bundle / 'manifest.json').read_text())['passes'][-1]
        case = json.loads((bundle / last / 'manifest.json').read_text())['cases'][-1]
        return (self.root / f'ca-as-{scene}-{backend}' / last / (case['id'] + '.bgra')).read_bytes()

    def test_capture_and_complete_replays(self):
        report = json.loads((self.capture.parent / 'report.json').read_text())
        for name, digest in report['artifacts'].items():
            self.assertEqual(hashlib.sha256((self.capture / name).read_bytes()).hexdigest(), digest)
        self.assertEqual(report['frames'], 11)
        first = self.root / 'ca-as-animation-start-native/results.json'
        for scene in SCENES:
            native = self.root / f'ca-as-{scene}-native'
            result = json.loads((native / 'results.json').read_text())
            self.assertTrue(result['pass'])
            self.assertEqual(len(result['runs']), 2)
            if scene != SCENES[0]:
                self.assertEqual(result['reused_build_report_sha256'], hashlib.sha256(first.read_bytes()).hexdigest())
            expected = (self.capture / (scene + '.bgra')).read_bytes()
            for initial in (0, 1):
                self.assertEqual((native / f'initial-{initial}.bgra').read_bytes(), expected)
            ids = [d['id'] for d in self.state['draws'] if d['scene'] == scene]
            for backend in ('cpu', 'intel'):
                replay = json.loads((self.root / f'ca-as-{scene}-{backend}/results.json').read_text())
                self.assertEqual(replay['draw_ids'], ids)
                self.assertTrue(all(r['exit'] == 0 for p in replay['passes'] for r in p['report']['runs']))

    def test_animation_full_frame_oracle(self):
        for index, scene in enumerate(SCENES[:3]):
            frame = next(f for f in self.state['frames'] if f['scene'] == scene)
            self.assertEqual(frame['frame_time'], index + 1)
            expected = b''.join(bytes([0, 0, 255, 255]) if 24 + 24 * index <= x < 184 + 24 * index and 28 <= y < 108
                                else bytes([0, 0, 0, 255]) for y in range(128) for x in range(256))
            self.assertEqual((self.capture / (scene + '.bgra')).read_bytes(), expected)
            for backend in ('cpu', 'intel'):
                self.assertEqual(self.pixels(scene, backend), expected)

    def test_text_scaling_and_box_filter_oracle(self):
        for scale in (1, 2):
            scene = f'text-scale-{scale}x'
            frame = next(f for f in self.state['frames'] if f['scene'] == scene)
            self.assertEqual(frame['text_contents_scale'], scale)
            expected = (self.capture / (scene + '.bgra')).read_bytes()
            self.assertEqual(self.pixels(scene, 'intel'), expected)
            if scale == 1:
                self.assertEqual(self.pixels(scene, 'cpu'), expected)
        bundle = self.root / 'ca-as-text-scale-2x-bundle'
        last = json.loads((bundle / 'manifest.json').read_text())['passes'][-1]
        case = json.loads((bundle / last / 'manifest.json').read_text())['cases'][-1]
        texture = case['textures'][0]
        self.assertEqual((texture['width'], texture['height'], texture['format']), (360, 80, 'bgra8unorm'))
        data = (bundle / last / texture['input']).read_bytes()
        oracle = bytearray(bytes([0, 0, 0, 255]) * 256 * 128)
        for y in range(40):
            for x in range(180):
                for c in range(3):
                    total = sum(data[((2 * y + dy) * 360 + 2 * x + dx) * 4 + c]
                                for dy in range(2) for dx in range(2))
                    half = struct.unpack('<e', struct.pack('<e', total / (4 * 255)))[0]
                    oracle[((y + 43) * 256 + x + 40) * 4 + c] = round(half * 255)
        self.assertEqual(oracle, (self.capture / 'text-scale-2x.bgra').read_bytes())
        self.assertEqual(oracle, self.pixels('text-scale-2x', 'intel'))
        cpu = self.pixels('text-scale-2x', 'cpu')
        self.assertEqual(sum(a != b for a, b in zip(cpu, oracle)), 552)
        self.assertLessEqual(max(abs(a - b) for a, b in zip(cpu, oracle)), 1)
        self.assertEqual(cpu[3::4], oracle[3::4])
        report = json.loads((self.root / 'ca-as-text-scale-2x-cpu/results.json').read_text())
        self.assertFalse(report['pass'])

    def test_stale_native_build_rejected(self):
        source = Path(__file__).resolve().parents[2] / 'userspace/SurfinAir/corpus/replay_ca.py'
        previous = self.root / 'ca-as-animation-start-native'
        with tempfile.TemporaryDirectory() as directory:
            temp = Path(directory)
            prior = json.loads((previous / 'results.json').read_text())
            prior['source_sha256'] = '0' * 64
            (temp / 'results.json').write_text(json.dumps(prior))
            (temp / 'replay-ca').symlink_to(previous / 'replay-ca')
            run = subprocess.run([sys.executable, '-I', str(source), '--capture', str(self.capture.parent),
                                  '--corpus', str(self.root / 'native-unpack-bounded'), '--scene', 'animation-start',
                                  '--output', str(temp / 'out'), '--reuse-build', str(temp)], capture_output=True)
            self.assertNotEqual(run.returncode, 0)
            self.assertIn(b'replay build source or executable integrity mismatch', run.stderr)
            self.assertFalse((temp / 'out/initial-0.bgra').exists())


if __name__ == '__main__':
    unittest.main()
