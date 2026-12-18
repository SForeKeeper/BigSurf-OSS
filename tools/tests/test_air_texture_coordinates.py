"""Lossless coordinate capture and independent bilinear reconstruction."""
import hashlib
import json
import os
from pathlib import Path
import unittest

EVIDENCE = os.environ.get('BIGSURF_TEXTURE_COORDINATE_EVIDENCE')


@unittest.skipUnless(EVIDENCE, 'set coordinate probe evaluation directory')
class TextureCoordinates(unittest.TestCase):
    def test_integrity_and_complete_capture(self):
        root = Path(EVIDENCE) / 'text-coordinate-probe'
        for name, digest in json.loads((root / 'files.json').read_text()).items():
            self.assertEqual(hashlib.sha256((root / name).read_bytes()).hexdigest(), digest, name)
        provenance = json.loads((root / 'provenance.json').read_text())
        self.assertTrue(provenance['diagnostic_only'])
        self.assertEqual(provenance['maintained_source_sha256'], provenance['compiled_source_sha256'])
        commands = json.loads((root / 'commands.json').read_text())
        self.assertEqual(len(commands), 11)
        self.assertTrue(all(c['exit'] == 0 for c in commands))
        for mode in ('u_bits', 'v_bits', 'sample'):
            self.assertEqual((root / mode / 'native-0.rgba16').read_bytes(), (root / mode / 'native-1.rgba16').read_bytes())
            for backend in ('cpu', 'intel'):
                runs = json.loads((root / mode / backend / 'runs.json').read_text())['runs']
                self.assertEqual(len(runs), 2)
                self.assertTrue(all(r['exit'] == 0 for r in runs))

    def test_reconstructed_shader_and_sampling_models(self):
        root = Path(EVIDENCE)
        report = json.loads((root / 'text-coordinate-probe/analysis.json').read_text())
        self.assertTrue(report['diagnostic_only'])
        backends = report['backends']
        self.assertEqual(set(backends), {'native', 'cpu', 'intel'})
        for backend in backends.values():
            self.assertTrue(backend['reproduced_captured_sample'])
            self.assertEqual(backend['compared_pixels'], 7200)
        self.assertEqual(backends['cpu']['model_pixel_differences']['float_coords'], 0)
        self.assertEqual(backends['cpu']['model_pixel_differences']['ideal'], 17)
        for backend in ('native', 'intel'):
            self.assertEqual(backends[backend]['model_pixel_differences']['ideal'], 0)
            self.assertEqual(backends[backend]['model_pixel_differences']['quantized_256'], 0)
        for backend in ('cpu', 'intel'):
            self.assertTrue(all(n > 0 for n in backends[backend]['coordinate_differences_from_native']))
            self.assertTrue(all(n < 1e-7 for n in backends[backend]['max_coordinate_difference_from_native']))
        scene = json.loads((root / 'sampling-final-text-scale-2x-cpu/results.json').read_text())
        self.assertFalse(scene['pass'])
        self.assertEqual(scene['different_bytes'], 15)


if __name__ == '__main__':
    unittest.main()
