#!/usr/bin/env python3
"""The everyday boot-arg tokens survive a lane's boot-args value (tools/surface.py)."""
import importlib.util
from pathlib import Path
import plistlib
import shlex
import unittest

ROOT = Path(__file__).resolve().parents[2]


def load_surface():
    spec = importlib.util.spec_from_file_location('surface_under_test', ROOT / 'tools/surface.py')
    module = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(module)
    return module


class EverydayArgs(unittest.TestCase):
    def setUp(self):
        self.merge = load_surface().with_everyday_args
        self.everyday = '-bsp-hwp bsp-policy=turbo=1,pepp=0,eepp=0\n'

    def test_a_lane_value_without_them_gets_them(self):
        value, added = self.merge('keepsyms=1 bigsurfxe=1', self.everyday)
        self.assertEqual(value, 'keepsyms=1 bigsurfxe=1 -bsp-hwp bsp-policy=turbo=1,pepp=0,eepp=0')
        self.assertEqual(added, ['-bsp-hwp', 'bsp-policy=turbo=1,pepp=0,eepp=0'])

    def test_local_everyday_file_cannot_silently_arm_a_recorder(self):
        saved = self.everyday + ' bigsurf-present-trace=1 -bsp-telemetry bigsurf-gpu-stats=1'
        value, added = self.merge('bigsurf-gpu-stats=1', saved)
        self.assertEqual(added, self.everyday.split())
        self.assertEqual(value.split(), ['bigsurf-gpu-stats=1', *self.everyday.split()])

    def test_a_value_that_sets_a_key_keeps_its_own(self):
        value, added = self.merge('bigsurfxe=1 -bsp-hwp bsp-policy=turbo=1,sample=100', self.everyday)
        self.assertEqual(value, 'bigsurfxe=1 -bsp-hwp bsp-policy=turbo=1,sample=100')
        self.assertEqual(added, [])

    def test_a_flag_is_not_matched_by_a_longer_flag(self):
        value, added = self.merge('-bsp-hwp-off', '-bsp-hwp')
        self.assertEqual(value, '-bsp-hwp-off -bsp-hwp')

    def test_an_empty_file_changes_nothing(self):
        self.assertEqual(self.merge('a=1  b', ''), ('a=1 b', []))


class SetBootArgs(unittest.TestCase):
    """surface.py boot-args writes NVRAM through the root helper and the booted ESP's live config (a fake ESP
    directory; ssh runs the same commands with sh); without --exact a value that would drop another lane's token is
    refused before the write."""

    def setUp(self):
        import subprocess
        import tempfile
        self.tmp = tempfile.TemporaryDirectory()
        self.addCleanup(self.tmp.cleanup)
        self.s = load_surface()
        tmp = Path(self.tmp.name)
        self.s.EVERYDAY_ARGS = tmp / 'everyday.txt'
        self.s.EVERYDAY_ARGS.write_text('keepsyms=1 bigsurf-depth10=2\n')
        self.s.MOUNT = str(tmp / 'esp')
        self.s.OCVALIDATE = tmp / 'no-ocvalidate'
        self.s.record_esp = lambda: None
        self.live = tmp / 'esp/EFI/OC/config.plist'
        self.live.parent.mkdir(parents=True)
        self.live.write_bytes(plistlib.dumps({'NVRAM': {'Add': {self.s.APPLE_BOOT_GUID: {'csr-active-config': b'\0'}},
                                                         'Delete': {self.s.APPLE_BOOT_GUID: ['csr-active-config']},
                                                         'WriteFlash': True}}))
        self.everyday = 'keepsyms=1 bigsurf-depth10=2 bigsurfxe=1 bigsurf-display=2 bigsurf-accel-boot=1 bigsurfaudio=1'
        self.nvram, self.writes = self.everyday, []

        def remote(command, data=None, timeout=300):
            if command == 'nvram boot-args':
                if self.nvram is None:
                    return subprocess.CompletedProcess(command, 1, b'', b"nvram: Error getting variable - "
                                                       b"'boot-args': (iokit/common) data was not found\n")
                return subprocess.CompletedProcess(command, 0, f'boot-args\t{self.nvram}\n'.encode(), b'')
            if command.startswith(f'sudo -n {self.s.HELPER} '):
                if ' boot-args ' in command:
                    self.writes.append(command)
                    self.nvram = shlex.split(command)[-1]
                return subprocess.CompletedProcess(command, 0, b'boot-args set\n', b'')
            return subprocess.run(['sh', '-c', command], input=data, capture_output=True, timeout=timeout)
        self.s.ssh_run = remote

    def set(self, value, exact=False, run=False, inert_ok=False):
        import contextlib
        import io
        with contextlib.redirect_stdout(io.StringIO()), contextlib.redirect_stderr(io.StringIO()):
            self.s.set_boot_args(value, exact, run, inert_ok)

    def live_boot_args(self):
        return self.s.config_boot_args(plistlib.loads(self.live.read_bytes()))

    def test_a_value_that_drops_another_lanes_token_is_refused(self):
        with self.assertRaises(SystemExit) as e:
            self.set('bigsurf-vrr=1 bigsurf-xe-display-vrr=1')
        self.assertIn('bigsurfxe=1 bigsurf-display=2 bigsurf-accel-boot=1 bigsurfaudio=1', str(e.exception.code))
        self.assertEqual(self.writes, [])

    def test_a_value_that_keeps_or_replaces_every_token_is_written(self):
        self.set('bigsurfxe=2 bigsurf-display=2 bigsurf-accel-boot=1 bigsurfaudio=1 bigsurf-vrr=1')
        self.assertEqual(len(self.writes), 1)
        want = 'bigsurfxe=2 bigsurf-display=2 bigsurf-accel-boot=1 bigsurfaudio=1 bigsurf-vrr=1 keepsyms=1 bigsurf-depth10=2'
        self.assertIn(repr(want), self.writes[0])
        # The live config's Add follows, and the live config never deletes boot-args (the NVRAM value persists).
        self.assertEqual(self.live_boot_args(), (want, False, None))
        nvram = plistlib.loads(self.live.read_bytes())['NVRAM']
        self.assertEqual(nvram['Delete'][self.s.APPLE_BOOT_GUID], ['csr-active-config'])
        self.assertEqual(nvram['Add'][self.s.APPLE_BOOT_GUID]['csr-active-config'], b'\0')

    def test_exact_and_unset_boot_args_write_without_the_check(self):
        self.set('bigsurf-vrr=1', exact=True)
        self.assertTrue(self.writes[-1].endswith(' boot-args bigsurf-vrr=1'))
        self.nvram = None
        self.set('bigsurf-vrr=1')
        self.assertIn("'bigsurf-vrr=1 keepsyms=1 bigsurf-depth10=2'", self.writes[-1])

    def test_a_run_value_marks_the_everyday_value_and_a_plain_set_clears_it(self):
        inert = 'keepsyms=1 bigsurf-depth10=2 bigsurfxe=1 bigsurfaudio=1'
        self.set(inert, exact=True, run=True, inert_ok=True)
        self.assertEqual(self.live_boot_args(), (inert, False, self.everyday))
        # A second run value keeps the first everyday value, not the run value NVRAM holds now.
        self.set(inert + ' trace=1', exact=True, run=True, inert_ok=True)
        self.assertEqual(self.live_boot_args(), (inert + ' trace=1', False, self.everyday))
        self.set(self.everyday, exact=True)
        self.assertEqual(self.live_boot_args(), (self.everyday, False, None))
        self.assertEqual(self.nvram, self.everyday)

    def test_a_value_that_leaves_xe_stage_1_unstarted_needs_inert_ok(self):
        for value in ('keepsyms=1 bigsurf-depth10=2 bigsurfxe=1 bigsurfaudio=1',
                      'keepsyms=1 bigsurf-depth10=2 bigsurfxe=1 bigsurf-display=2 bigsurfaudio=1',
                      'keepsyms=1 bigsurf-depth10=2 bigsurfxe=1 bigsurf-display=1 bigsurf-accel-boot=1'):
            with self.assertRaises(SystemExit) as e:
                self.set(value, exact=True, run=True)
            self.assertIn('--inert-ok', str(e.exception.code))
        self.assertEqual(self.writes, [])
        self.assertEqual(self.live_boot_args()[0], None)

    def test_an_empty_value_is_refused_before_nvram(self):
        with self.assertRaises(SystemExit):
            self.set('', exact=True)
        self.assertEqual(self.writes, [])


if __name__ == '__main__':
    unittest.main()
