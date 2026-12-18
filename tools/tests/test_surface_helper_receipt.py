#!/usr/bin/env python3
"""root-script helper receipts (tools/surface.py): a script runs on the Surface only at a hash a host run
recorded, and the host run counts only against recorded Surface output (tools/surface_doubles.py replaying
tools/tests/fixtures/surface/). R18 and R19 lost about ten cases to helpers never run anywhere; later runs lost
cases to helpers that passed against doubles written from memory."""
import contextlib
import importlib.util
import io
import json
from pathlib import Path
import subprocess
import sys
import tempfile
from unittest import mock
import unittest

ROOT = Path(__file__).resolve().parents[2]

# The hibernation run's wake helper: v1's check passed against a hand-written double (`by bigsurf-h`) and exited 1
# on the Surface, where macOS 26 prints the owner quoted; v2 is the check that shipped after that run.
WAKE = '''#!/bin/sh
R=${SURFACE_DOUBLE_ROOT:-}
S=$("$R/usr/bin/pmset" -g sched 2>&1); echo "$S"
if echo "$S" | /usr/bin/grep -q -E "%s"; then echo "== wake scheduled"; exit 0; fi
echo "== wake NOT scheduled"; exit 1
'''
WAKE_V1 = WAKE % 'wake at .* by bigsurf-h'
WAKE_V2 = WAKE % "wake at .* by '?bigsurf-h"


def load(name):
    spec = importlib.util.spec_from_file_location(name.replace('.py', '_under_test'), ROOT / 'tools' / name)
    module = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(module)
    return module


class ReceiptTests(unittest.TestCase):
    def setUp(self):
        self.tmp = Path(tempfile.mkdtemp(prefix='surface-receipts-'))
        self.addCleanup(subprocess.run, ['rm', '-rf', str(self.tmp)])
        self.s = load('surface.py')
        self.doubles = load('surface_doubles.py')
        self.s.RECEIPTS = self.tmp / 'receipts'
        self.ran = []
        # The Surface double: root_sh records the script bytes it would have sent and succeeds.
        p = mock.patch.object(self.s, 'root_sh', self.root_sh)
        p.start()
        self.addCleanup(p.stop)
        self.script = self.tmp / 'probe.sh'
        self.script.write_text('#!/bin/sh\nnvram boot-args | tr "\\t" "\\n" | tail -1 | tr " " "\\n" | grep -c .\n')
        self.log = self.tmp / 'host-run.log'

    def root_sh(self, script, timeout=None, capture=False):
        self.ran.append(script)
        return subprocess.CompletedProcess('root_sh', 0, b'', b'')

    def host_run(self, script=None, **kwargs):
        with contextlib.redirect_stdout(io.StringIO()):
            return self.doubles.run(script or self.script, [], self.log, **kwargs)

    def cli(self, *argv):
        out, err = io.StringIO(), io.StringIO()
        with mock.patch.object(sys, 'argv', ['surface.py', *argv]), contextlib.redirect_stdout(out), \
                contextlib.redirect_stderr(err), self.assertRaises(SystemExit) as raised:
            self.s.main()
            raise SystemExit(0)
        return raised.exception.code or 0, out.getvalue(), err.getvalue()

    def receipts(self):
        return sorted(self.s.RECEIPTS.iterdir()) if self.s.RECEIPTS.exists() else []

    def test_a_script_without_a_receipt_is_refused(self):
        rc, out, err = self.cli('root-script', str(self.script))
        self.assertEqual(rc, 2)
        self.assertIn('no helper receipt', err)
        self.assertEqual(self.ran, [])

    def test_a_host_run_against_recorded_output_gets_a_receipt_and_lets_it_run(self):
        self.assertEqual(self.host_run(), 0)
        rc, out, err = self.cli('helper-receipt', str(self.script), '--host-run-log', str(self.log))
        self.assertEqual(rc, 0, err)
        digest = self.s.sha256(self.script.read_bytes())
        receipt = json.loads((self.s.RECEIPTS / f'{digest}.json').read_text())
        fixture = ROOT / 'tools/tests/fixtures/surface/nvram-boot-args.txt'
        self.assertEqual(receipt['sha256'], digest)
        self.assertEqual(receipt['log'], self.log.read_text())
        self.assertEqual(receipt['fixtures'], [{'name': fixture.name, 'sha256': self.s.sha256(fixture.read_bytes())}])
        self.assertFalse(receipt['no_device_commands'])
        rc, out, err = self.cli('root-script', str(self.script))
        self.assertEqual(rc, 0)
        self.assertEqual(self.ran, [self.script.read_bytes()])
        self.assertNotIn('warning', out + err)

    def test_a_log_that_shows_no_served_fixture_is_refused_and_writes_nothing(self):
        # What every receipt was until now: the log of a run against doubles the helper's author wrote.
        self.log.write_text('R=/tmp/doubles sh probe.sh\n12\nrc=0\n')
        rc, _, err = self.cli('helper-receipt', str(self.script), '--host-run-log', str(self.log))
        self.assertEqual(rc, 2)
        self.assertIn('surface_doubles.py run', err)
        self.assertEqual(self.receipts(), [])
        self.assertEqual(self.cli('root-script', str(self.script))[0], 2)

    def test_a_served_line_for_other_bytes_than_the_fixture_holds_is_refused(self):
        self.log.write_text('surface-double: served fixtures/surface/nvram-boot-args.txt sha256=' + '0' * 64 + '\n')
        rc, _, err = self.cli('helper-receipt', str(self.script), '--host-run-log', str(self.log))
        self.assertEqual(rc, 2)
        self.assertIn('nvram-boot-args.txt has changed', err)
        self.log.write_text('surface-double: served fixtures/surface/made-up.txt sha256=' + '0' * 64 + '\n')
        self.assertEqual(self.cli('helper-receipt', str(self.script), '--host-run-log', str(self.log))[0], 2)
        self.assertEqual(self.receipts(), [])

    def test_the_log_of_another_version_of_the_script_is_refused(self):
        self.host_run()
        self.script.write_text(self.script.read_text() + 'exit 0\n')
        rc, _, err = self.cli('helper-receipt', str(self.script), '--host-run-log', str(self.log))
        self.assertEqual(rc, 2)
        self.assertIn('another version', err)
        self.assertEqual(self.receipts(), [])

    def test_the_log_directory_is_refused_by_name(self):
        self.host_run()
        rc, _, err = self.cli('helper-receipt', str(self.script), '--host-run-log', str(self.tmp))
        self.assertEqual(rc, 2)
        self.assertIn('pass the log file, not its directory', err)
        self.assertEqual(self.receipts(), [])

    def test_no_device_commands_is_recorded_and_root_script_warns(self):
        self.script.write_text('#!/bin/sh\nmkdir -p "$TMPDIR/x" && echo made\n')
        self.log.write_text('sh probe.sh\nmade\nrc=0\n')
        rc, _, err = self.cli('helper-receipt', str(self.script), '--host-run-log', str(self.log),
                              '--no-device-commands')
        self.assertEqual(rc, 0, err)
        self.assertTrue(json.loads(self.receipts()[0].read_text())['no_device_commands'])
        rc, _, err = self.cli('root-script', str(self.script))
        self.assertEqual((rc, len(self.ran)), (0, 1))
        self.assertIn('--no-device-commands', err)

    def test_no_device_commands_is_refused_for_a_log_that_shows_device_commands(self):
        self.host_run()
        rc, _, err = self.cli('helper-receipt', str(self.script), '--host-run-log', str(self.log),
                              '--no-device-commands')
        self.assertEqual(rc, 2)
        self.assertEqual(self.receipts(), [])

    def test_a_command_line_without_a_fixture_fails_the_helper_and_is_named_in_the_receipt(self):
        self.script.write_text('#!/bin/sh\nset -e\nnvram boot-args > /dev/null\npmset schedule wake "01/01/27 00:00:00" x\n')
        self.assertEqual(self.host_run(), 64)
        self.assertIn('surface-double: no fixture for: pmset schedule wake', self.log.read_text())
        self.assertEqual(self.host_run(unserved_rc=0), 0)
        rc, _, err = self.cli('helper-receipt', str(self.script), '--host-run-log', str(self.log))
        self.assertEqual(rc, 0, err)
        self.assertEqual(json.loads(self.receipts()[0].read_text())['unserved'],
                         ["pmset schedule wake '01/01/27 00:00:00' x"])

    def test_a_receipt_written_before_the_fixture_requirement_still_runs_with_a_note(self):
        # Receipts in private/helper-receipts/ from before this rule (a run in flight holds them) stay valid for
        # root-script; only a new helper-receipt write needs served fixtures.
        digest = self.s.sha256(self.script.read_bytes())
        self.s.RECEIPTS.mkdir()
        (self.s.RECEIPTS / f'{digest}.json').write_text(json.dumps({
            'sha256': digest, 'script': str(self.script), 'recorded': '20261121T134940',
            'host_run_log': str(self.log), 'host_run_log_sha256': '0' * 64, 'log': 'sh probe.sh\nrc=0\n'}))
        rc, out, err = self.cli('root-script', str(self.script))
        self.assertEqual(rc, 0)
        self.assertEqual(self.ran, [self.script.read_bytes()])
        self.assertEqual(err.count('\n'), 1)
        self.assertIn('predates the fixture requirement', err)

    def test_a_one_byte_change_after_the_receipt_is_refused(self):
        self.host_run()
        self.cli('helper-receipt', str(self.script), '--host-run-log', str(self.log))
        data = bytearray(self.script.read_bytes())
        data[-2] ^= 1  # one byte
        self.script.write_bytes(bytes(data))
        rc, _, err = self.cli('root-script', str(self.script))
        self.assertEqual(rc, 2)
        self.assertIn('no helper receipt', err)
        self.assertEqual(self.ran, [])

    def test_no_receipt_runs_with_a_warning_recorded_in_the_output(self):
        rc, out, err = self.cli('root-script', str(self.script), '--no-receipt')
        self.assertEqual(rc, 0)
        self.assertEqual(len(self.ran), 1)
        self.assertIn('warning', err)
        self.assertIn('root-script: --no-receipt', out)

    def test_an_empty_host_run_log_writes_no_receipt(self):
        self.log.write_text('')
        rc, _, _ = self.cli('helper-receipt', str(self.script), '--host-run-log', str(self.log))
        self.assertEqual(rc, 2)
        self.assertEqual(self.receipts(), [])

    def test_the_v1_wake_check_fails_against_the_recorded_pmset_schedule(self):
        v1, v2 = self.tmp / 'hib-wake-v1.sh', self.tmp / 'hib-wake-v2.sh'
        v1.write_text(WAKE_V1)
        v2.write_text(WAKE_V2)
        self.assertEqual(self.host_run(v1, use=['pmset-g-sched-wake']), 1)
        self.assertIn("by 'bigsurf-h'", self.log.read_text())
        self.assertEqual(self.host_run(v2, use=['pmset-g-sched-wake']), 0)
        self.assertIn('served fixtures/surface/pmset-g-sched-wake.txt', self.log.read_text())
        self.assertEqual(self.host_run(v2), 1)     # the other recording of the same command: no event scheduled
        self.assertIn('served fixtures/surface/pmset-g-sched.txt', self.log.read_text())


if __name__ == '__main__':
    unittest.main()
