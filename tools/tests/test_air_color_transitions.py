"""Offscreen output color-space changes, restoration and captured replay."""
import hashlib
import json
import os
from pathlib import Path
import unittest

EVIDENCE = os.environ.get('BIGSURF_COLOR_TRANSITION_ROOT')
SCENES = ['color-srgb-start', 'color-display-p3', 'color-srgb-return']


@unittest.skipUnless(EVIDENCE, 'set BIGSURF_COLOR_TRANSITION_ROOT')
class ColorTransitions(unittest.TestCase):
    def setUp(self):
        self.root = Path(EVIDENCE)
        self.capture = self.root / 'capture-color-transitions'
        self.replays = self.root / 'color-transition-replays'

    def test_output_contract_and_exact_srgb_geometry(self):
        state = json.loads((self.capture / 'capture/capture.json').read_text())
        self.assertEqual([f['scene'] for f in state['frames']], SCENES)
        self.assertEqual([f['output_color_space'] for f in state['frames']], ['sRGB', 'Display P3', 'sRGB'])
        # Layer bounds (24,20,160,80) in a flipped 256x128 root.
        expected = b''.join(bytes([0, 0, 255 if 24 <= x < 184 and 28 <= y < 108 else 0, 255])
                            for y in range(128) for x in range(256))
        first, p3, returned = [(self.capture / 'capture' / (s + '.bgra')).read_bytes() for s in SCENES]
        self.assertEqual(first, expected)
        self.assertEqual(returned, expected)
        self.assertEqual(len(p3), len(expected))
        self.assertNotEqual(p3, first)
        self.assertEqual(p3[3::4], first[3::4])

    def test_capture_artifact_integrity(self):
        report = json.loads((self.capture / 'report.json').read_text())
        self.assertTrue(report['capture_pass'])
        self.assertEqual(report['frames'], 3)
        for name, digest in report['artifacts'].items():
            self.assertEqual(hashlib.sha256((self.capture / 'capture' / name).read_bytes()).hexdigest(), digest, name)

    def test_all_frames_replayed_on_three_backends(self):
        local = json.loads((self.replays / 'results.json').read_text())
        intel = json.loads((self.replays / 'intel-results.json').read_text())
        self.assertEqual([r['scene'] for r in local], SCENES)
        self.assertEqual([r['scene'] for r in intel], SCENES)
        for row in local:
            self.assertTrue(row['native']['pass'], row['scene'])
            self.assertEqual(len(row['native']['runs']), 2)
            self.assertTrue(row['cpu']['pass'], row['scene'])
            self.assertEqual(row['cpu']['different_bytes'], 0)
        for row in intel:
            self.assertEqual(row['exit'], 0)
            self.assertTrue(row['result']['pass'], row['scene'])
            self.assertEqual(row['result']['different_bytes'], 0)

    def test_join_counts_new_observations_without_erasing_old_failures(self):
        joined = json.loads((self.root / 'joined-color-transitions/results.json').read_text())
        prior = json.loads((self.root / 'joined-checkpoint-quad-fetch/results.json').read_text())
        comparison = json.loads((self.root / 'pipeline-registry-color-transitions/comparison.json').read_text())
        self.assertEqual(comparison['new_pipeline_keys'], [])
        self.assertEqual(comparison['new_profile_keys'], [])
        self.assertEqual(joined['required_observed_draw_count'], prior['required_observed_draw_count'] + 6)
        for backend in ('cpu', 'intel'):
            self.assertEqual(joined['observed_draw_counts'][backend], prior['observed_draw_counts'][backend] + 6)
            self.assertEqual(joined['missing_pipeline_keys'][backend], prior['missing_pipeline_keys'][backend])
            self.assertEqual(joined['missing_observed_draws'][backend], prior['missing_observed_draws'][backend])
            rows = [r for r in joined['replays'] if r['backend'] == backend and r['scene'] in SCENES]
            self.assertEqual(len(rows), 3)
            self.assertTrue(all(r['pass'] and r['draws'] == 2 for r in rows))
        self.assertEqual(joined['replay_gaps'], prior['replay_gaps'])
        self.assertFalse(joined['observed_pipeline_replay_complete'])


if __name__ == '__main__':
    unittest.main()
