"""Reference diagnostics explain failures without converting them to passes."""
import copy
import json
import os
from pathlib import Path
import runpy
import tempfile
import unittest

ROOT = Path(__file__).resolve().parents[2]
MODULES = ROOT / 'userspace/SurfinAir/corpus'
evaluate = runpy.run_path(str(MODULES / 'replay_coverage.py'))['evaluate']
explain = runpy.run_path(str(MODULES / 'sign_reference_evidence.py'))['explain']
EVIDENCE = os.environ.get('BIGSURF_REFERENCE_EVIDENCE_ROOT')


@unittest.skipUnless(EVIDENCE, 'set BIGSURF_REFERENCE_EVIDENCE_ROOT')
class ReferenceEvidence(unittest.TestCase):
    def setUp(self):
        self.root = Path(EVIDENCE)
        self.evidence = json.loads((self.root / 'sign-reference-current-verified.json').read_text())
        self.arguments = [self.root / p for p in (
            'color-transition-joined-index.json', 'pipeline-registry-color-transitions/registry.json',
            'matrix-quad-fetch-resolved/matrix.json', 'cpu-quad-fetch-admission/results.json',
            'intel-quad-fetch-admission/results.json', 'quad-fetch-admission/intel-build.json')]

    def test_recomputed_controls_match_recorded_diagnostics(self):
        actual = explain(*[self.root / p for p in ('native-implicit-exchange', 'sign-reference-profiles-v1',
                         'cpu-quad-fetch-admission', 'intel-quad-fetch-admission')])
        self.assertEqual(actual, self.evidence)
        self.assertEqual(len(actual['controls']), 6)
        self.assertEqual({f['case'] for f in actual['findings']}, {'float-strict-sign', 'half-strict-sign'})
        self.assertTrue(all(f['failure_waived'] is False for f in actual['findings']))

    def test_annotation_does_not_change_any_verdict(self):
        before = evaluate(*self.arguments)
        after = evaluate(*self.arguments, self.root / 'sign-reference-current-verified.json')
        diagnostic = after.pop('native_reference_diagnostics')
        self.assertEqual(before, after)
        self.assertEqual(diagnostic['evidence'], self.evidence)
        self.assertFalse(after['observed_pipeline_replay_complete'])

    def test_stale_sources_waivers_and_non_failures_rejected(self):
        changes = [lambda e: e['source_reports'].update(cpu='stale'),
                   lambda e: e['findings'][0].update(failure_waived=True),
                   lambda e: e['findings'][0].update(case='integer-branch-guard')]
        with tempfile.TemporaryDirectory() as tmp:
            path = Path(tmp) / 'evidence.json'
            for change in changes:
                evidence = copy.deepcopy(self.evidence)
                change(evidence)
                path.write_text(json.dumps(evidence))
                with self.assertRaises(ValueError):
                    evaluate(*self.arguments, path)


if __name__ == '__main__':
    unittest.main()
