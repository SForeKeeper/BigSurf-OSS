#!/usr/bin/env python3
"""Run the production S0ix helper against command doubles for policy cleanup faults."""
import json
import os
from pathlib import Path
import plistlib
import subprocess
import tempfile
import textwrap
import unittest

ROOT = Path(__file__).resolve().parents[2]
HELPER = ROOT / 'tools' / 's0ix-run-helper.sh'
STANDING = {
    'SleepDisabled': '1',
    'sleep': '0',
    'hibernatemode': '0',
    'standby': '0',
    'autopoweroff': '0',
    'powernap': '0',
}


class S0ixRunHelperTests(unittest.TestCase):
    def setUp(self):
        self.temp = tempfile.TemporaryDirectory()
        self.base = Path(self.temp.name)
        self.double_root = self.base / 'double-root'
        (self.double_root / 'usr/bin').mkdir(parents=True)
        (self.double_root / 'usr/sbin').mkdir(parents=True)
        self.state = self.base / 'pmset.json'
        self.log = self.base / 'pmset.log'
        self.write_state(STANDING)
        self.write_executable(self.double_root / 'usr/bin/pmset', self.pmset_double())
        self.write_executable(self.double_root / 'usr/sbin/sysctl', self.sysctl_double())
        self.write_executable(self.double_root / 'usr/sbin/ioreg', self.ioreg_double())
        self.env = os.environ.copy()
        self.env.update({
            'SURFACE_DOUBLE_ROOT': str(self.double_root),
            'S0IX_TEST_STATE': str(self.state),
            'S0IX_TEST_LOG': str(self.log),
            'S0IX_TEST_BOOTARGS': 'keepsyms=1 bigsurf-s0ix=1',
        })

    def tearDown(self):
        self.temp.cleanup()

    @staticmethod
    def write_executable(path, body):
        path.write_text(body)
        path.chmod(0o755)

    def write_state(self, values):
        self.state.write_text(json.dumps(values))

    def read_state(self):
        return json.loads(self.state.read_text())

    def run_helper(self, mode, **environment):
        env = self.env.copy()
        env.update({key: str(value) for key, value in environment.items()})
        return subprocess.run(
            ['/bin/sh', str(HELPER), mode], env=env,
            text=True, capture_output=True, timeout=10,
        )

    def restore_commands(self):
        if not self.log.exists():
            return []
        exact = 'set disablesleep=1 sleep=0 hibernatemode=0 standby=0 autopoweroff=0 powernap=0'
        return [line for line in self.log.read_text().splitlines() if line == exact]

    @staticmethod
    def pmset_double():
        return textwrap.dedent(r'''
            #!/usr/bin/python3
            import json
            import os
            from pathlib import Path
            import sys

            state_path = Path(os.environ['S0IX_TEST_STATE'])
            log_path = Path(os.environ['S0IX_TEST_LOG'])
            state = json.loads(state_path.read_text())
            args = sys.argv[1:]

            if args == ['-g']:
                print('System-wide power settings:')
                readback = os.environ.get('S0IX_TEST_ENABLED_READBACK', 'exact') if state['SleepDisabled'] == '0' else 'exact'
                if readback == 'exact':
                    print(' SleepDisabled\t\t' + state['SleepDisabled'])
                elif readback == 'malformed':
                    print(' SleepDisabled enabled')
                elif readback == 'wrong':
                    print(' SleepDisabled 2')
                elif readback == 'duplicate':
                    print(' SleepDisabled 0')
                    print(' SleepDisabled 1')
                elif readback != 'missing':
                    sys.exit(65)
                print('Currently in use:')
                for key in ('standby', 'sleep', 'hibernatemode', 'powernap'):
                    print(f' {key:<20} {state[key]}')
                sys.exit(0)
            if args == ['-g', 'custom']:
                print('AC Power:')
                for key in ('standby', 'sleep', 'hibernatemode', 'powernap'):
                    print(f' {key:<20} {state[key]}')
                sys.exit(0)
            if args and args[0] == '-a':
                pairs = dict(zip(args[1::2], args[2::2]))
                log_path.open('a').write('set ' + ' '.join(f'{key}={value}' for key, value in pairs.items()) + '\n')
                ignore_arm = os.environ.get('S0IX_TEST_IGNORE_ARM') == '1' and pairs.get('disablesleep') == '0'
                ignore_restore = os.environ.get('S0IX_TEST_IGNORE_RESTORE') == '1' and pairs.get('disablesleep') == '1'
                if not ignore_arm and not ignore_restore:
                    for key, value in pairs.items():
                        state['SleepDisabled' if key == 'disablesleep' else key] = value
                    state_path.write_text(json.dumps(state))
                sys.exit(0)
            if args == ['sleepnow']:
                log_path.open('a').write('sleepnow\n')
                sys.exit(int(os.environ.get('S0IX_TEST_SLEEP_RC', '0')))
            sys.exit(64)
        ''').lstrip()

    @staticmethod
    def sysctl_double():
        return textwrap.dedent(r'''
            #!/usr/bin/python3
            import os
            import sys
            args = sys.argv[1:]
            if args == ['-n', 'kern.bootargs']:
                print(os.environ['S0IX_TEST_BOOTARGS'])
            elif args == ['-n', 'kern.bigsurf_power.s0ix_cpu']:
                print('cpu=ready cpu_phase=idle')
            elif args == ['-n', 'kern.bigsurf_power.s0ix']:
                print('pmc=mapped pepd=queried')
            else:
                sys.exit(64)
        ''').lstrip()

    @staticmethod
    def ioreg_double():
        xe = plistlib.dumps([{
            'BigSurfXePMJoin': 'joined',
            'BigSurfXePMJoinRC': 0,
            'IOPowerManagement': {'CurrentPowerState': 1},
        }]).decode()
        display = plistlib.dumps([{
            'IOObjectClass': 'BigSurfIntelFramebuffer',
            'IOPowerManagement': {'CapabilityFlags': 0},
        }]).decode()
        return textwrap.dedent(f'''\
            #!/usr/bin/python3
            import sys
            args = sys.argv[1:]
            if '-n' in args and 'IOPMrootDomain' in args:
                print('"IOPMDeepIdleSupported" = Yes')
            elif '-c' in args and 'BigSurfS0ixPlatform' in args:
                print('"BigSurfS0ixPlatform" = {{"state" = "registered"}}')
            elif '-c' in args and 'PlatformButtons' in args:
                print('"PowerKeyWakeArmed" = Yes')
            elif '-c' in args and 'BigSurfXe' in args:
                print({xe!r})
            elif '-c' in args and ('BigSurfIntelFramebuffer' in args or 'BigSurfHeadFramebuffer' in args):
                print({display!r})
            else:
                sys.exit(64)
        ''').lstrip()

    def assert_standing(self):
        self.assertEqual(self.read_state(), STANDING)

    def test_combined_run_restores_after_success(self):
        result = self.run_helper('run')
        self.assertEqual(result.returncode, 0, result.stderr)
        self.assert_standing()
        self.assertEqual(len(self.restore_commands()), 1)
        self.assertIn('sleepnow', self.log.read_text().splitlines())

    def test_combined_run_restores_after_sleep_request_failure(self):
        result = self.run_helper('run', S0IX_TEST_SLEEP_RC=7)
        self.assertEqual(result.returncode, 7, result.stderr)
        self.assert_standing()
        self.assertEqual(len(self.restore_commands()), 1)

    def test_split_sleep_restores_after_preflight_abort(self):
        armed = dict(STANDING, SleepDisabled='0')
        self.write_state(armed)
        result = self.run_helper('sleep', S0IX_TEST_BOOTARGS='keepsyms=1')
        self.assertEqual(result.returncode, 2, result.stderr)
        self.assertIn('running kernel lacks bigsurf-s0ix=1', result.stderr)
        self.assert_standing()
        self.assertEqual(len(self.restore_commands()), 1)

    def test_arm_readback_failure_restores_full_policy(self):
        result = self.run_helper('arm', S0IX_TEST_IGNORE_ARM=1)
        self.assertEqual(result.returncode, 2, result.stderr)
        self.assertIn('arm readback did not show sleep enabled', result.stderr)
        self.assert_standing()
        self.assertEqual(len(self.restore_commands()), 1)

    def test_arm_rejects_nonexact_enabled_readback_before_sleep(self):
        for readback in ('missing', 'malformed', 'wrong', 'duplicate'):
            with self.subTest(readback=readback):
                self.write_state(STANDING)
                self.log.unlink(missing_ok=True)
                result = self.run_helper('run', S0IX_TEST_ENABLED_READBACK=readback)
                self.assertEqual(result.returncode, 2, result.stderr)
                self.assertIn('arm readback did not show sleep enabled', result.stderr)
                self.assert_standing()
                lines = self.log.read_text().splitlines()
                self.assertNotIn('sleepnow', lines)
                self.assertEqual(len(self.restore_commands()), 1)

    def test_exact_zero_readback_allows_one_sleep_request(self):
        result = self.run_helper('run', S0IX_TEST_ENABLED_READBACK='exact')
        self.assertEqual(result.returncode, 0, result.stderr)
        self.assertEqual(self.log.read_text().splitlines().count('sleepnow'), 1)
        self.assert_standing()

    def test_disarm_is_idempotent_and_verifies_readback(self):
        first = self.run_helper('disarm')
        second = self.run_helper('disarm')
        self.assertEqual(first.returncode, 0, first.stderr)
        self.assertEqual(second.returncode, 0, second.stderr)
        self.assert_standing()
        self.assertEqual(len(self.restore_commands()), 2)

        armed = dict(STANDING, SleepDisabled='0')
        self.write_state(armed)
        failed = self.run_helper('disarm', S0IX_TEST_IGNORE_RESTORE=1)
        self.assertEqual(failed.returncode, 2, failed.stderr)
        self.assertIn('SleepDisabled 1 was not read back', failed.stderr)


if __name__ == '__main__':
    unittest.main()
