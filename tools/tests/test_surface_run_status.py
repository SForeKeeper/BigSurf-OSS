#!/usr/bin/env python3
"""run-status (tools/surface.py): the header and per-case lines from a run's handoff JSON, read
from local files only (ssh is a double that fails the test)."""
import contextlib
import importlib.util
import io
from pathlib import Path
import sys
from unittest import mock
import unittest

ROOT = Path(__file__).resolve().parents[2]
FIX = ROOT / 'tools/tests/fixtures/run-status'


def load_surface():
    spec = importlib.util.spec_from_file_location('surface_under_test', ROOT / 'tools/surface.py')
    module = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(module)
    return module


class RunStatusTests(unittest.TestCase):
    def setUp(self):
        self.s = load_surface()
        no_ssh = mock.patch.object(self.s, 'ssh_run', side_effect=AssertionError('run-status used ssh'))
        no_ssh.start()
        self.addCleanup(no_ssh.stop)

    def run_status(self, run):
        out = io.StringIO()
        with mock.patch.object(sys, 'argv', ['surface.py', 'run-status', str(run)]), contextlib.redirect_stdout(out):
            self.s.main()
        return out.getvalue().splitlines()

    def test_final_handoff_with_a_results_list(self):
        lines = self.run_status(FIX / 'R-list')
        self.assertEqual(lines[0], 'run R-list: boots 1/2  lease lane-t released  '
                                   'start 2026-11-17T03:39:15Z  end 2026-11-17T04:14:34Z')
        self.assertEqual(lines[1], f'handoff: {FIX / "R-list/operator/FINAL-handoff.json"}')
        self.assertEqual(lines[2:], ['752  FAIL  evidence: package-install.txt, final-check.txt',
                                     '676  PASS  evidence: boot2-readouts.txt',
                                     '458  DEFERRED  evidence: -'])

    def test_a_handoff_json_with_a_case_map(self):
        lines = self.run_status(FIX / 'R-map')
        self.assertEqual(lines[0], 'run R-map: boots 0/2  lease RELEASED  start 2026-11-17T05:39:38Z  end 2026-11-17T05:44:59Z')
        self.assertEqual(lines[2:], ['116  NOT_RUN  evidence: -', '711  PASS  evidence: b1/711'])

    def test_a_directory_without_a_handoff_is_refused(self):
        with self.assertRaises(SystemExit) as raised:
            self.run_status(FIX)
        self.assertIn('no FINAL-handoff.json', str(raised.exception))


if __name__ == '__main__':
    unittest.main()
