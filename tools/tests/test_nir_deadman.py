"""#105 N6.5 dead-man revert: tools/nir-deadman/bigsurf-nir-deadman.sh run by /bin/sh against a fake root, with
PATH-injected doubles for nvram, reboot and launchctl. Run with python3 -I."""
import os, plistlib, shutil, subprocess, tempfile, unittest
from pathlib import Path

ROOT = Path(__file__).resolve().parents[2]
SCRIPT = ROOT / 'tools/nir-deadman/bigsurf-nir-deadman.sh'
PLIST = ROOT / 'tools/nir-deadman/org.bigsurf.nir-deadman.plist'
STORED = ('keepsyms=1 -lilubetaall bigsurfxe=1 bigsurf-heads=2 bigsurf-ext-max-khz=1000000 bigsurf-edid=1 '
          'bigsurf-xe-huc=1')
TOKEN = 'bigsurf_shader_compiler=nir-fallback'
HELPER = ROOT / 'tools/nir-deadman/compiler-boot-args.sh'
# Everyday boot-args line shape: carries the nir-fallback token mid-line.
EVERYDAY = f'keepsyms=1 bigsurfxe=1 {TOKEN} bigsurf-edr-sdp=1'
STRICT = 'keepsyms=1 bigsurfxe=1 bigsurf_shader_compiler=nir bigsurf-edr-sdp=1'

NVRAM = r'''#!/bin/sh
# nvram double: "nvram boot-args" prints the value, "nvram boot-args=V" stores it unless DROP exists.
S="$FAKE/nvram.boot-args"; echo "nvram $*" >> "$FAKE/calls"
case "$1" in
  boot-args) [ -f "$S" ] || { echo "nvram: Error getting variable - 'boot-args': (iokit/common) data was not found" >&2; exit 1; }
             printf 'boot-args\t'; cat "$S"; echo ;;
  boot-args=*) [ -f "$FAKE/DROP" ] && exit 0; printf '%s' "${1#boot-args=}" > "$S" ;;
  *) exit 2 ;;
esac
'''
REBOOT = '#!/bin/sh\necho "reboot $*" >> "$FAKE/calls"\n'
LAUNCHCTL = '#!/bin/sh\necho "launchctl $*" >> "$FAKE/calls"\n'


class DeadmanTests(unittest.TestCase):
    def setUp(self):
        self.tmp = Path(tempfile.mkdtemp())
        self.root = self.tmp / 'root'
        self.bin = self.tmp / 'bin'
        self.bin.mkdir()
        for name, text in (('nvram', NVRAM), ('reboot', REBOOT), ('launchctl', LAUNCHCTL)):
            (self.bin / name).write_text(text)
            (self.bin / name).chmod(0o755)
        for d in ('Library/LaunchDaemons', 'usr/local/libexec', 'var/run', 'var/db/bigsurf-nir'):
            (self.root / d).mkdir(parents=True)
        self.plist = self.root / 'Library/LaunchDaemons/org.bigsurf.nir-deadman.plist'
        self.script = self.root / 'usr/local/libexec/bigsurf-nir-deadman.sh'
        shutil.copy(PLIST, self.plist)
        shutil.copy(SCRIPT, self.script)

    def tearDown(self):
        shutil.rmtree(self.tmp)

    def run_deadman(self, current, stored=None, ok=False, rehearsal=False, drop=False):
        if current is not None:
            (self.tmp / 'nvram.boot-args').write_text(current)
        if stored is not None:
            (self.root / 'var/db/bigsurf-nir/boot-args.prev').write_text(stored)
        if ok:
            (self.root / 'var/run/bigsurf-nir-ok').touch()
        if drop:
            (self.tmp / 'DROP').touch()
        env = {'FAKE': str(self.tmp), 'BIGSURF_DEADMAN_ROOT': str(self.root), 'BIGSURF_DEADMAN_TEST_PATH': str(self.bin),
               'BIGSURF_DEADMAN_DELAY': '0', 'BIGSURF_DEADMAN_REHEARSAL': '1' if rehearsal else '0', 'PATH': '/usr/bin:/bin'}
        p = subprocess.run(['/bin/sh', str(self.script)], env=env, capture_output=True, text=True, timeout=30)
        calls = (self.tmp / 'calls').read_text().splitlines() if (self.tmp / 'calls').exists() else []
        nv = self.tmp / 'nvram.boot-args'
        return p, calls, nv.read_text() if nv.exists() else None

    def assertRemoved(self):
        self.assertFalse(self.plist.exists())
        self.assertFalse(self.script.exists())

    def writes(self, calls):
        return [c for c in calls if c.startswith('nvram boot-args=')]

    def test_ok_file_present(self):
        p, calls, nv = self.run_deadman(f'{STORED} {TOKEN}', STORED + '\n', ok=True)
        self.assertEqual(p.returncode, 0, p.stdout + p.stderr)
        self.assertEqual(nv, f'{STORED} {TOKEN}')
        self.assertEqual(self.writes(calls), [])
        self.assertNotIn('reboot ', calls)
        self.assertIn('launchctl remove org.bigsurf.nir-deadman', calls)
        self.assertRemoved()

    def test_ok_file_absent_restores_stored_and_reboots(self):
        p, calls, nv = self.run_deadman(f'{STORED} {TOKEN}', STORED + '\n')
        self.assertEqual(p.returncode, 0, p.stdout + p.stderr)
        self.assertEqual(nv, STORED)
        self.assertEqual(self.writes(calls), [f'nvram boot-args={STORED}'])
        self.assertEqual(calls[-1], 'reboot ')
        self.assertEqual(calls.count('reboot '), 1)
        self.assertRemoved()

    def test_token_already_gone(self):
        p, calls, nv = self.run_deadman(STORED, STORED + '\n')
        self.assertEqual(p.returncode, 0, p.stdout + p.stderr)
        self.assertEqual(nv, STORED)
        self.assertEqual(self.writes(calls), [])
        self.assertNotIn('reboot ', calls)
        self.assertRemoved()
        # spirv is not a nir route: no revert either
        self.tearDown(); self.setUp()
        p, calls, nv = self.run_deadman(f'{STORED} bigsurf_shader_compiler=spirv', STORED + '\n')
        self.assertEqual(self.writes(calls), [])
        self.assertNotIn('reboot ', calls)

    def test_stored_missing_removes_only_the_token(self):
        p, calls, nv = self.run_deadman(f'keepsyms=1 {TOKEN} bigsurf-heads=2 bigsurf-xe-huc=1')
        self.assertEqual(p.returncode, 0, p.stdout + p.stderr)
        self.assertEqual(nv, 'keepsyms=1 bigsurf-heads=2 bigsurf-xe-huc=1')
        self.assertEqual(calls[-1], 'reboot ')
        self.assertRemoved()

    def test_stored_with_strict_token_or_empty_is_not_used(self):
        for stored in (f'{STORED} bigsurf_shader_compiler=nir\n', '', '\n'):
            self.tearDown(); self.setUp()
            p, calls, nv = self.run_deadman(f'{STORED} bigsurf_shader_compiler=nir', stored)
            self.assertEqual(nv, STORED, stored)
            self.assertEqual(calls[-1], 'reboot ')

    def test_strict_run_restores_the_everyday_line_with_nir_fallback(self):
        # run-20261115T094934Z-strict: PREV is the everyday line itself; the revert must bring it back with its token.
        p, calls, nv = self.run_deadman(STRICT, EVERYDAY + '\n')
        self.assertEqual(p.returncode, 0, p.stdout + p.stderr)
        self.assertEqual(nv, EVERYDAY)
        self.assertEqual(self.writes(calls), [f'nvram boot-args={EVERYDAY}'])
        self.assertEqual(calls[-1], 'reboot ')
        self.assertRemoved()

    def test_strict_run_with_ok_file_keeps_nir_and_disarms(self):
        p, calls, nv = self.run_deadman(STRICT, EVERYDAY + '\n', ok=True)
        self.assertEqual(p.returncode, 0, p.stdout + p.stderr)
        self.assertEqual(nv, STRICT)
        self.assertEqual(self.writes(calls), [])
        self.assertNotIn('reboot ', calls)
        self.assertIn('launchctl remove org.bigsurf.nir-deadman', calls)
        self.assertRemoved()

    def test_after_a_revert_the_next_boot_runs_nothing(self):
        # The revert removes the plist and the script before it reboots: nothing is left to load at the next boot.
        p, calls, nv = self.run_deadman(STRICT, EVERYDAY + '\n')
        self.assertEqual(calls[-1], 'reboot ')
        self.assertRemoved()
        self.assertEqual(list((self.root / 'Library/LaunchDaemons').iterdir()), [])
        self.assertEqual(list((self.root / 'usr/local/libexec').iterdir()), [])

    def test_boot_args_already_restored_by_hand(self):
        # The everyday line holds nir-fallback, a nir token: equal to the stored line means nothing to revert.
        p, calls, nv = self.run_deadman(EVERYDAY, EVERYDAY + '\n')
        self.assertEqual(p.returncode, 0, p.stdout + p.stderr)
        self.assertEqual(self.writes(calls), [])
        self.assertNotIn('reboot ', calls)
        self.assertIn('already equal the stored ones', p.stdout)
        self.assertRemoved()

    def test_stored_without_newline(self):
        p, calls, nv = self.run_deadman(f'{STORED} {TOKEN}', STORED)
        self.assertEqual(nv, STORED)

    def test_boot_args_longer_than_expected(self):
        # The current boot-args hold more than stored + token (something else was added) and are near the
        # kern.bootargs size: the stored line is written back exactly, nothing is truncated or merged.
        long_stored = STORED + ''.join(f' bigsurf-x{i}=0x{i:08x}' for i in range(150))
        self.assertGreater(len(long_stored), 3000)
        current = f'{long_stored} {TOKEN} -v debug=0x100 extra=1'
        p, calls, nv = self.run_deadman(current, long_stored + '\n')
        self.assertEqual(p.returncode, 0, p.stdout + p.stderr)
        self.assertEqual(nv, long_stored)
        self.assertEqual(calls[-1], 'reboot ')
        # and without a stored line: only the token goes
        self.tearDown(); self.setUp()
        p, calls, nv = self.run_deadman(current)
        self.assertEqual(nv, f'{long_stored} -v debug=0x100 extra=1')

    def test_write_not_read_back_no_reboot(self):
        p, calls, nv = self.run_deadman(f'{STORED} {TOKEN}', STORED + '\n', drop=True)
        self.assertEqual(p.returncode, 1)
        self.assertIn('REVERT FAILED', p.stdout)
        self.assertNotIn('reboot ', calls)
        self.assertEqual(len(self.writes(calls)), 2)
        self.assertRemoved()

    def test_unreadable_boot_args(self):
        p, calls, nv = self.run_deadman(None, STORED + '\n')
        self.assertEqual(p.returncode, 1)
        self.assertEqual(self.writes(calls), [])
        self.assertNotIn('reboot ', calls)
        self.assertRemoved()

    def test_rehearsal_marks_and_never_writes(self):
        p, calls, nv = self.run_deadman(STORED, STORED + '\n', rehearsal=True)
        self.assertEqual(p.returncode, 0, p.stdout + p.stderr)
        self.assertEqual(nv, STORED)
        self.assertEqual(self.writes(calls), [])
        self.assertNotIn('reboot ', calls)
        self.assertEqual((self.root / 'var/db/bigsurf-nir/rehearsal').read_text(), STORED + '\n')
        self.assertRemoved()

    def test_compiler_boot_args_replaces_or_appends_the_token(self):
        def nirb(line, route='nir'):
            return subprocess.run(['/bin/sh', str(HELPER), route, line], capture_output=True, text=True,
                                  check=True).stdout
        self.assertEqual(nirb(EVERYDAY), STRICT + '\n')
        self.assertEqual(nirb(STORED), f'{STORED} bigsurf_shader_compiler=nir\n')
        self.assertEqual(nirb(f'{STRICT} {TOKEN}'), STRICT + '\n')        # a repeated token keeps its first place
        self.assertEqual(nirb('-v *'), '-v * bigsurf_shader_compiler=nir\n')  # no glob expansion
        self.assertEqual(nirb(STRICT, 'nir-fallback'), EVERYDAY + '\n')
        everyday = (ROOT / 'private/lane-c/ba-everyday.txt')
        if everyday.exists():
            line = everyday.read_text().rstrip('\n')
            want = line.replace(TOKEN, 'bigsurf_shader_compiler=nir') if TOKEN in line.split() else \
                f'{line} bigsurf_shader_compiler=nir'
            self.assertEqual(nirb(line), want + '\n')

    def test_plist(self):
        d = plistlib.loads(PLIST.read_bytes())
        self.assertEqual(d['Label'], 'org.bigsurf.nir-deadman')
        self.assertEqual(d['ProgramArguments'], ['/bin/sh', '/usr/local/libexec/bigsurf-nir-deadman.sh'])
        self.assertTrue(d['RunAtLoad'] and d['LaunchOnlyOnce'])
        self.assertNotIn('KeepAlive', d)
        self.assertEqual(d['EnvironmentVariables'], {'BIGSURF_DEADMAN_DELAY': '300', 'BIGSURF_DEADMAN_REHEARSAL': '0'})


if __name__ == '__main__':
    unittest.main()
