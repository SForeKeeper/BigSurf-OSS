"""Exhaustive blend evidence and the remaining captured-scene discrepancy."""
import hashlib
import json
import os
from pathlib import Path
import struct
import unittest

EVIDENCE = os.environ.get('BIGSURF_BLEND_PRECISION_EVIDENCE')

@unittest.skipUnless(EVIDENCE, 'set blend precision evidence root')
class BlendPrecision(unittest.TestCase):
    def test_provenance_and_source_control(self):
        root = Path(EVIDENCE)
        manifest = json.loads((root / 'blend-precision-evidence.json').read_text())
        for name, digest in manifest['artifacts'].items():
            self.assertEqual(hashlib.sha256((root / name).read_bytes()).hexdigest(), digest, name)
        maintained = Path(__file__).resolve().parents[2] / 'userspace/SurfinAir/corpus/blend_precision_probe.metal'
        self.assertEqual(maintained.read_bytes(), (root / 'blend-color-sweep/probe.metal').read_bytes())
        self.assertTrue(maintained.read_bytes().startswith((root / 'blend-alpha-sweep/probe.metal').read_bytes()))
        expected = b''.join(struct.pack('<4H', value, value, value, value) for value in range(0x3c01))
        for name in ('outputs/source.bin', 'cpu-source.bin', 'intel-source.bin'):
            self.assertEqual((root / 'blend-alpha-sweep' / name).read_bytes(), expected)
        for group in ('blend-alpha-sweep', 'blend-color-sweep'):
            self.assertTrue(all(c['exit'] == 0 for c in json.loads((root / group / 'commands.json').read_text())))
        self.assertTrue(all(c['exit'] == 0 for c in json.loads((root / 'blend-alpha-sweep/cpu-runs.json').read_text())))
        self.assertTrue(all(c['exit'] == 0 for c in json.loads((root / 'blend-alpha-sweep/intel-runs.json').read_text())['runs']))

    def test_exhaustive_models(self):
        root = Path(EVIDENCE)
        alpha = json.loads((root / 'blend-alpha-sweep/native-analysis.json').read_text())
        self.assertEqual(alpha['source_half_encodings'], 15361)
        self.assertEqual(alpha['destination_bytes'], 256)
        self.assertEqual(alpha['pixels'], 3932416)
        self.assertEqual(alpha['model_errors']['half-separated'], 0)
        self.assertEqual(alpha['model_errors']['float'], 90525)
        self.assertEqual(alpha['model_errors']['half-fused'], 45295)
        colors = json.loads((root / 'blend-color-sweep/analysis.json').read_text())
        self.assertEqual(set(colors), {'low', 'mid', 'high'})
        for row in colors.values():
            self.assertEqual(row['pixels'], 3932416)
            self.assertEqual(row['model_errors']['half-separated'], 0)
            self.assertEqual(row['alpha_errors'], 0)
            self.assertGreater(row['model_errors']['float'], 0)
        self.assertEqual(sum(row['pixels'] for row in colors.values()) + alpha['pixels'], 15729664)

    def test_capture_residual_and_encoder_split(self):
        root = Path(EVIDENCE)
        reconstruction = json.loads((root / 'blend-shadow-reconstruction.json').read_text())
        self.assertEqual(reconstruction['compared_pixels'], 27904)
        self.assertEqual(reconstruction['model_errors'], [{'x': 19, 'y': 93, 'predicted': 98, 'native': 99}])
        for initial in (0, 1):
            split = (root / f'shadow-split-encoder/native-{initial}.bgra').read_bytes()
            original = (root / f'shadow-prefix-isolation/prefix-5-initial-{initial}.bgra').read_bytes()
            for y in range(128):
                self.assertEqual(split[y*1024:y*1024+218*4], original[y*1024:y*1024+218*4])
        native = (root / 'shadow-draw5-half-replayed-input/native-0.rgba16').read_bytes()
        cpu = (root / 'shadow-draw5-half-replayed-input/cpu/ca-rounded-shadow-5.rgba16').read_bytes()
        for y in range(128):
            for x in range(218):
                offset = (y*256+x)*8+6
                self.assertEqual(native[offset:offset+2], cpu[offset:offset+2])
        for backend in ('cpu', 'intel'):
            row = json.loads((root / f'scenes-unorm-profile-{backend}/shadow/encoder-4/results.json').read_text())
            self.assertFalse(row['pass'])
            self.assertEqual(row['different_defined_bytes'], 3)

if __name__ == '__main__':
    unittest.main()
