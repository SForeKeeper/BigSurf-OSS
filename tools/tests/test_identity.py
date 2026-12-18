#!/usr/bin/env python3
"""Platform ID2 (#900): tools/identity.py mint, kit and seed-state, the identity guards of tools/surface.py install,
restore and esp seed, and the ID1/ID3 comparison (#899, #901). Offline: macserial, ocvalidate, pmset, ioreg,
plutil, launchctl and chown are doubles, the ESPs are directories. Every identity value here is fake."""
import contextlib
import importlib.util
import io
import json
import os
from pathlib import Path
import plistlib
import shutil
import subprocess
import sys
import tempfile
import unittest
from unittest import mock

HERE = Path(__file__).resolve().parent
ROOT = HERE.parents[1]

OLD = {'SystemProductName': 'iMac20,1', 'SystemSerialNumber': 'TESTSERIAL01', 'MLB': 'TESTMLB0000000001',
       'SystemUUID': '00000000-0000-4000-8000-000000000001', 'ROM': b'\x02\x00\x00\x00\x00\x01'}
NEW = {'SystemProductName': 'MacBookPro16,2', 'SystemSerialNumber': 'TESTSERIAL02', 'MLB': 'TESTMLB0000000002',
       'SystemUUID': '00000000-0000-4000-8000-000000000002', 'ROM': OLD['ROM']}
FAKE_VALUES = ('TESTSERIAL', 'TESTMLB', '00000000-0000-4000-8000-00000000000', 'TESTBADSER')

MACSERIAL = r'''#!/bin/sh
# stand-in for macserial: two candidates, the first one decodes as invalid
case "$1" in
--model)
	if [ -n "${STUB_FAIL:-}" ]; then echo "TESTSERIAL09 | TESTMLB0000000009"; echo "TESTSERIAL09" >&2; exit 1; fi
	echo "TESTBADSER01 | TESTMLB0000000003"
	echo "TESTSERIAL02 | TESTMLB0000000002" ;;
--info)
	printf '%14s: %s\n' Country "C02 - China" Year "Z - 2019"
	if [ "$2" = TESTBADSER01 ]; then echo "WARN: Invalid week symbol 'Z'!"; printf '%14s: %s\n' Model "ZZZZ - Unknown" Valid Unlikely
	else printf '%14s: %s\n' Model "TEST - ${STUB_MODEL:-MacBookPro16,2}" SystemModel "MacBook Pro" Valid Possibly; fi ;;
--verify)
	echo "Valid MLB length: modern"
	if [ -n "${STUB_BAD_MLB:-}" ]; then echo "WARN: Invalid MLB checksum!"; else echo "Valid MLB checksum."; fi ;;
esac
'''


def load(name, path):
    spec = importlib.util.spec_from_file_location(name, path)
    module = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(module)
    return module


identity = load('identity_under_test', ROOT / 'tools/identity.py')
fallbacks = load('fallbacks_harness', HERE / 'test_surface_fallbacks.py')

# The hardware UUIDs (IOPlatformUUID) a Surface booted with OLD / NEW reports: x86_64 XNU's name-based SHA-1 UUID
# over /efi/platform system-id (refs/xnu/iokit/Kernel/IOPlatformExpert.cpp:2255-2279).
HW_OLD, HW_NEW = identity.hardware_uuid(OLD['SystemUUID']), identity.hardware_uuid(NEW['SystemUUID'])
FAKE_VALUES += (HW_OLD, HW_NEW)


def generic_config(ident, tag='oc', kexts=('A.kext',)):
    c = fallbacks.config(list(kexts), tag)
    c['PlatformInfo'] = {'Automatic': True, 'UpdateSMBIOSMode': 'Custom',
                         'Generic': dict(ident, SpoofVendor=True, SystemMemoryStatus='Auto')}
    return c


def run_quiet(argv):
    out, err = io.StringIO(), io.StringIO()
    with contextlib.redirect_stdout(out), contextlib.redirect_stderr(err):
        rc = identity.main(argv)
    return rc, out.getvalue() + err.getvalue()


class Scratch(unittest.TestCase):
    def setUp(self):
        self.tmp = Path(tempfile.mkdtemp(prefix='identity-'))
        self.addCleanup(shutil.rmtree, self.tmp, True)
        self.private = self.tmp / 'private'
        self.private.mkdir()
        self.smbios = self.private / 'smbios.plist'
        self.smbios.write_bytes(plistlib.dumps(OLD))
        patches = {'IDENTITY_DIR': self.private / 'identity', 'KITS': self.private / 'kits', 'SMBIOS': self.smbios,
                   'MACSERIAL': self.tool('macserial', MACSERIAL), 'ACCESS': self.private / 'surface-access.json'}
        for k, v in patches.items():
            p = mock.patch.object(identity, k, v)
            p.start()
            self.addCleanup(p.stop)

    def tool(self, name, text):
        path = self.tmp / 'bin' / name
        path.parent.mkdir(exist_ok=True)
        path.write_text(text)
        path.chmod(0o755)
        return path

    def assertNoValues(self, text, extra=()):
        for value in FAKE_VALUES + tuple(extra):
            self.assertNotIn(value, text)


class MintTests(Scratch):
    def out(self, name='MacBookPro16,2.plist'):
        return str(self.private / 'identity' / name)

    def test_mint_keeps_the_first_valid_candidate_with_the_old_rom_and_prints_no_value(self):
        rc, text = run_quiet(['mint', '--model', 'MacBookPro16,2', '--out', self.out()])
        self.assertEqual(rc, 0, text)
        made = plistlib.loads(Path(self.out()).read_bytes())
        self.assertEqual((made['SystemProductName'], made['SystemSerialNumber'], made['MLB'], made['ROM']),
                         ('MacBookPro16,2', 'TESTSERIAL02', 'TESTMLB0000000002', OLD['ROM']))
        self.assertNotEqual(made['SystemUUID'], OLD['SystemUUID'])
        self.assertRegex(made['SystemUUID'], identity.UUID_RE)
        self.assertEqual(os.stat(self.out()).st_mode & 0o777, 0o600)
        self.assertIn(identity.fingerprint(made), text)
        self.assertNoValues(text, [made['SystemUUID'], OLD['ROM'].hex()])

    def test_mint_never_overwrites(self):
        Path(self.out()).parent.mkdir(parents=True)
        Path(self.out()).write_bytes(b'kept')
        rc, text = run_quiet(['mint', '--model', 'MacBookPro16,2', '--out', self.out()])
        self.assertEqual(rc, 2)
        self.assertIn('never overwrites', text)
        self.assertEqual(Path(self.out()).read_bytes(), b'kept')

    def test_mint_writes_only_under_private_identity(self):
        for out in (str(self.tmp / 'identity.plist'), str(self.private / 'smbios2.plist'),
                    str(self.private / 'identity' / 'x.txt')):
            rc, text = run_quiet(['mint', '--model', 'MacBookPro16,2', '--out', out])
            self.assertEqual(rc, 2, out)
            self.assertFalse(Path(out).exists())

    def test_mint_refuses_an_unknown_model(self):
        rc, text = run_quiet(['mint', '--model', 'MacBookAir9,1', '--out', self.out()])
        self.assertEqual(rc, 2)
        self.assertFalse(Path(self.out()).exists())

    def test_mint_refuses_when_no_candidate_validates(self):
        for env in ({'STUB_MODEL': 'MacBookPro16,1'}, {'STUB_BAD_MLB': '1'}):
            with mock.patch.dict(os.environ, env):
                rc, text = run_quiet(['mint', '--model', 'MacBookPro16,2', '--out', self.out()])
            self.assertEqual(rc, 2, env)
            self.assertIn('passed --info and --verify', text)
            self.assertNoValues(text)
            self.assertFalse(Path(self.out()).exists())

    def test_a_failing_macserial_has_its_output_withheld(self):
        with mock.patch.dict(os.environ, {'STUB_FAIL': '1'}):
            rc, text = run_quiet(['mint', '--model', 'MacBookPro16,2', '--out', self.out()])
        self.assertEqual(rc, 2)
        self.assertIn('withheld', text)
        self.assertNoValues(text)
        self.assertFalse(Path(self.out()).exists())

    def test_fingerprint_command_prints_only_model_and_fingerprint(self):
        rc, text = run_quiet(['fingerprint', str(self.smbios)])
        self.assertEqual(rc, 0)
        self.assertIn(f'iMac20,1 {identity.fingerprint(OLD)}', text)
        self.assertNoValues(text)


class KitTests(Scratch):
    def setUp(self):
        super().setUp()
        self.base = self.tmp / 'pulled'
        (self.base / 'EFI/OC').mkdir(parents=True)
        self.base_config = generic_config(OLD)
        (self.base / 'EFI/OC/config.plist').write_bytes(plistlib.dumps(self.base_config))
        self.new = self.private / 'identity/MacBookPro16,2.plist'
        self.new.parent.mkdir()
        self.new.write_bytes(plistlib.dumps(NEW))
        self.ocvalidate = self.tool('ocvalidate', '#!/bin/sh\necho "Completed validating $1. Found 0 issues."\n')

    def kit(self, name='identity-mbp162'):
        return run_quiet(['kit', '--base', str(self.base), '--identity', str(self.new), '--name', name,
                          '--ocvalidate', str(self.ocvalidate)])

    def test_kit_config_differs_from_the_base_only_in_the_four_identity_keys(self):
        rc, text = self.kit()
        self.assertEqual(rc, 0, text)
        kit = self.private / 'kits/identity-mbp162'
        made = plistlib.loads((kit / 'config.plist').read_bytes())
        self.assertEqual(sorted(identity.config_diff(self.base_config, made)),
                         sorted(('PlatformInfo', 'Generic', k) for k in identity.KIT_KEYS))
        self.assertEqual({k: made['PlatformInfo']['Generic'][k] for k in identity.IDENTITY_KEYS}, NEW)
        meta = json.loads((kit / 'kit.json').read_text())
        self.assertEqual(meta['risk'], 'attended')
        self.assertEqual(meta['identity_change']['to'], {'model': 'MacBookPro16,2', 'fingerprint': identity.fingerprint(NEW)})
        self.assertEqual(meta['identity_change']['board_id'], 'Mac-5F9802EFE386AA28')
        self.assertEqual(os.stat(kit / 'config.plist').st_mode & 0o777, 0o600)
        self.assertIn('--identity-change', text)
        self.assertNoValues(text + (kit / 'kit.json').read_text())

    def test_a_relative_base_under_the_repository(self):
        cwd = os.getcwd()
        self.addCleanup(os.chdir, cwd)
        os.chdir(self.tmp)
        with mock.patch.object(identity, 'ROOT', self.tmp.resolve()):
            rc, text = run_quiet(['kit', '--base', 'pulled', '--identity', str(self.new), '--name', 'rel',
                                  '--ocvalidate', str(self.ocvalidate)])
        self.assertEqual(rc, 0, text)
        self.assertIn('everything else as pulled/EFI/OC/config.plist',
                      json.loads((self.private / 'kits/rel/kit.json').read_text())['description'])

    def test_a_rom_that_differs_from_the_base_is_refused(self):
        self.new.write_bytes(plistlib.dumps(dict(NEW, ROM=b'\x02\x00\x00\x00\x00\x09')))
        rc, text = self.kit()
        self.assertEqual(rc, 2)
        self.assertIn('keeps ROM', text)
        self.assertFalse((self.private / 'kits/identity-mbp162').exists())

    def test_the_identity_the_base_already_carries_is_refused(self):
        self.new.write_bytes(plistlib.dumps(OLD))
        rc, text = self.kit()
        self.assertEqual(rc, 2)
        self.assertIn('already carries', text)

    def test_an_ocvalidate_failure_leaves_no_kit(self):
        self.ocvalidate = self.tool('ocvalidate', '#!/bin/sh\necho "PlatformInfo->Generic: bad"; exit 1\n')
        rc, text = self.kit()
        self.assertEqual(rc, 2)
        self.assertIn('ocvalidate rejected', text)
        self.assertEqual(list((self.private / 'kits').iterdir()), [])

    def test_an_existing_kit_name_is_refused(self):
        self.assertEqual(self.kit()[0], 0)
        rc, text = self.kit()
        self.assertEqual(rc, 2)
        self.assertIn('exists', text)


class SurfaceGuardTests(fallbacks.FallbackTests):
    """install and restore against the fake ESP of test_surface_fallbacks, whose EFI/OC carries OLD."""
    def setUp(self):
        super().setUp()
        self.configs['kit0'] = plistlib.dumps(generic_config(OLD, 'kit0'))
        (self.esp / 'EFI/OC/config.plist').write_bytes(self.configs['kit0'])
        self.armed = {}
        guard = self

        class Hibernate:
            def read_state(self):
                return {'armed_at': 'then'} if guard.armed.get('state') else None

            def text(self, command):
                if command == 'pmset -g custom':
                    return f"AC Power:\n hibernatemode {guard.armed.get('mode', '0')}\n sleep 0\n"
                if command == 'pmset -g':
                    return 'System-wide power settings:\n SleepDisabled 1\n'
                if command.startswith('nvram ') and command.endswith(':boot-image'):
                    return 'boot-image\t%01' if guard.armed.get('image') else None
                return None
        p = mock.patch.object(self.s, 'SurfaceHibernate', Hibernate)
        p.start()
        self.addCleanup(p.stop)

    def identity_kit(self, name, ident, hibernation=False):
        kit = self.kit(name, ['A.kext'], new=['HibernationFixup.kext'] if hibernation else ())
        made = generic_config(ident, name, ('A.kext', 'HibernationFixup.kext') if hibernation else ('A.kext',))
        if hibernation:   # what tools/prepare-hibernate-kit.py adds
            made['Misc']['Boot'] = {'HibernateMode': 'NVRAM', 'HibernateSkipsPicker': False}
        self.configs[name] = plistlib.dumps(made)
        (kit / 'config.plist').write_bytes(self.configs[name])
        return kit

    def esp_identity(self):
        return identity.identity_of((self.esp / 'EFI/OC/config.plist').read_bytes())

    def attempt(self, kit, **kw):
        out = io.StringIO()
        with contextlib.redirect_stdout(out):
            try:
                self.s.install(kit, **kw)
            except SystemExit as error:
                return str(error), out.getvalue()
        return None, out.getvalue()

    def test_another_identity_is_refused_without_the_flag_and_nothing_is_written(self):
        before = fallbacks.digest_tree(self.esp)
        error, _ = self.attempt(self.identity_kit('mbp', NEW))
        self.assertIn('another machine identity', error)
        self.assertIn(identity.fingerprint(NEW), error)
        self.assertNoValues(error)
        self.assertEqual(fallbacks.digest_tree(self.esp), before)
        self.assertFalse(self.s.DEPLOYS.exists())

    def test_the_flag_installs_the_switch_and_logs_it(self):
        error, out = self.attempt(self.identity_kit('mbp', NEW), identity_change=True)
        self.assertIsNone(error)
        self.assertEqual(self.esp_identity(), ('MacBookPro16,2', identity.fingerprint(NEW)))
        self.assertIn(f'identity change: iMac20,1 {identity.fingerprint(OLD)} -> MacBookPro16,2', out)
        self.assertNoValues(out)
        # the previous EFI/OC, with the old identity, is fallback 1
        slot = plistlib.loads((self.slot(1) / 'config.plist').read_bytes())
        self.assertEqual(identity.identity_of(slot)[1], identity.fingerprint(OLD))

    def test_the_switch_is_refused_while_hibernation_is_armed_or_an_image_is_pending(self):
        for armed, word in (({'state': 1}, 'armed'), ({'mode': '25'}, 'hibernatemode 25'), ({'image': 1}, 'pending')):
            self.armed = armed
            before = fallbacks.digest_tree(self.esp)
            error, _ = self.attempt(self.identity_kit(f'mbp-{len(word)}', NEW), identity_change=True)
            self.assertIn(word, error)
            self.assertEqual(fallbacks.digest_tree(self.esp), before)

    def test_the_switch_stays_refused_while_armed_with_a_hibernation_kit_and_while_armed(self):
        self.armed = {'state': 1, 'mode': '25'}
        before = fallbacks.digest_tree(self.esp)
        error, _ = self.attempt(self.identity_kit('mbp-hib', NEW, hibernation=True), identity_change=True,
                                while_armed=True)
        self.assertIn('identity change', error)
        self.assertIn('an identity switch waits for disarm', error)
        self.assertEqual(fallbacks.digest_tree(self.esp), before)

    def test_the_same_identity_needs_no_flag(self):
        error, out = self.attempt(self.identity_kit('same', OLD))
        self.assertIsNone(error)
        self.assertNotIn('identity change', out)

    # #681 H1.1a: a same-identity install is gated on hibernation too.
    def test_a_pending_image_refuses_install_restore_and_seed_with_every_flag(self):
        self.armed = {'image': 1}
        before = fallbacks.digest_tree(self.esp)
        for n, kw in enumerate(({}, {'while_armed': True})):
            error, _ = self.attempt(self.identity_kit(f'pend-{n}', OLD, hibernation=True), **kw)
            self.assertIn('boot-image is set (a hibernation image is pending)', error)
            self.assertIn('surface.py hibernate disarm', error)
        self.s.BASELINE = self.identity_kit('baseline', OLD)
        for argv in (['surface.py', 'restore'], ['surface.py', 'restore', '--while-armed']):
            with mock.patch.object(sys, 'argv', argv), contextlib.redirect_stdout(io.StringIO()):
                with self.assertRaises(SystemExit) as raised:
                    self.s.main()
            self.assertIn('pending', str(raised.exception))
        self.assertEqual(fallbacks.digest_tree(self.esp), before)

    def test_armed_refuses_without_the_flag_and_a_plain_kit_with_it(self):
        for armed in ({'state': 1}, {'mode': '25'}):
            self.armed = armed
            before = fallbacks.digest_tree(self.esp)
            error, _ = self.attempt(self.identity_kit(f'hib-{len(armed)}-{list(armed)[0]}', OLD, hibernation=True))
            self.assertIn('only a hibernation-run kit installs while armed, with --while-armed', error)
            self.assertIn('surface.py hibernate disarm first', error)
            error, _ = self.attempt(self.identity_kit(f'plain-{list(armed)[0]}', OLD), while_armed=True)
            self.assertIn('not a hibernation-run kit', error)
            self.assertEqual(fallbacks.digest_tree(self.esp), before)
            self.assertFalse(self.s.DEPLOYS.exists())

    def test_armed_passes_a_hibernation_kit_with_the_flag(self):
        self.armed = {'state': 1, 'mode': '25'}
        error, _ = self.attempt(self.identity_kit('hib', OLD, hibernation=True), while_armed=True)
        self.assertIsNone(error)
        esp = plistlib.loads((self.esp / 'EFI/OC/config.plist').read_bytes())
        self.assertEqual(esp['Misc']['Boot']['HibernateMode'], 'NVRAM')

    def test_disarmed_passes_without_the_flag(self):
        error, _ = self.attempt(self.identity_kit('plain', OLD))
        self.assertIsNone(error)
        error, _ = self.attempt(self.identity_kit('hib', OLD, hibernation=True))
        self.assertIsNone(error)

    def test_restore_of_a_baseline_with_the_old_identity_is_refused_after_the_switch(self):
        self.attempt(self.identity_kit('mbp', NEW), identity_change=True)
        baseline = self.identity_kit('baseline', OLD)
        self.s.BASELINE = baseline
        for argv, refused in ((['surface.py', 'restore'], True), (['surface.py', 'restore', '--identity-change'], False)):
            with mock.patch.object(sys, 'argv', argv), contextlib.redirect_stdout(io.StringIO()):
                try:
                    self.s.main()
                    error = None
                except SystemExit as e:
                    error = str(e)
            if refused:
                self.assertIn('another machine identity', error)
            else:
                self.assertIsNone(error)
        self.assertEqual(self.esp_identity()[1], identity.fingerprint(OLD))

    def test_fallbacks_list_names_each_slot_model_and_marks_another_identity(self):
        self.install(self.identity_kit('k1', OLD))
        self.attempt(self.identity_kit('mbp', NEW), identity_change=True)
        out = io.StringIO()
        with contextlib.redirect_stdout(out):
            self.s.fallbacks()
        lines = out.getvalue().splitlines()
        self.assertIn('model MacBookPro16,2', next(l for l in lines if l.startswith('EFI/OC:')))
        slot1 = next(l for l in lines if l.startswith('fallback 1:'))
        self.assertTrue(slot1.endswith('model iMac20,1, another identity than EFI/OC'), slot1)
        self.assertNoValues(out.getvalue())

    def assertNoValues(self, text):
        for value in FAKE_VALUES:
            self.assertNotIn(value, text)


# Only the guard tests run here; the inherited fallback tests run in test_surface_fallbacks.
for _name in [n for n in dir(fallbacks.FallbackTests) if n.startswith('test_')]:
    if _name not in SurfaceGuardTests.__dict__:
        setattr(SurfaceGuardTests, _name, None)


class SeedGuardTests(unittest.TestCase):
    """esp seed over an internal ESP already seeded with another identity (test_surface_fallbacks SeedCopyTests)."""
    def setUp(self):
        self.h = fallbacks.SeedCopyTests('test_rerun_is_idempotent')
        self.h.setUp()
        self.addCleanup(self.h.doCleanups)
        self.set_external(OLD)
        self.assertIsNone(self.h.seed())

    def set_external(self, ident):
        path = self.h.dirs[self.h.EXT] / 'EFI/OC/config.plist'
        path.write_bytes(self.h.s.with_picker_entries(plistlib.dumps(generic_config(ident))))

    def internal(self):
        return identity.identity_of((self.h.dirs[self.h.GUID] / 'EFI/OC/config.plist').read_bytes())[1]

    def test_seeding_another_identity_needs_the_flag(self):
        self.set_external(NEW)
        error = self.h.seed()
        self.assertIn('another machine identity', error)
        self.assertEqual(self.internal(), identity.fingerprint(OLD))

        class Quiet:
            def read_state(self):
                return None

            def text(self, command):
                return 'AC Power:\n hibernatemode 0\n' if command == 'pmset -g custom' else (
                    'System-wide power settings:\n' if command == 'pmset -g' else None)
        with mock.patch.object(self.h.s, 'SurfaceHibernate', Quiet):
            self.assertIsNone(self.h.seed(identity_change=True))
        self.assertEqual(self.internal(), identity.fingerprint(NEW))

    def test_seed_is_refused_while_an_image_is_pending_or_armed_without_the_flag(self):
        self.set_external(OLD)
        for reading, flags, word in (({'boot-image': 'boot-image\t%01'}, {'while_armed': True}, 'pending'),
                                     ({'pmset -g custom': 'AC Power:\n hibernatemode 25\n'}, {}, 'with --while-armed'),
                                     ({'pmset -g custom': 'AC Power:\n hibernatemode 25\n'}, {'while_armed': True},
                                      'not a hibernation-run kit')):
            class Reading:
                def read_state(self):
                    return None

                def text(self, command):
                    base = {'pmset -g custom': 'AC Power:\n hibernatemode 0\n', 'pmset -g': 'System-wide power settings:\n'}
                    if command.endswith(':boot-image'):
                        return reading.get('boot-image')
                    return reading.get(command, base.get(command))
            with mock.patch.object(self.h.s, 'SurfaceHibernate', Reading):
                error = self.h.seed(**flags)
            self.assertIn(word, error)
            self.assertIn('nothing was written', error)


class SeedScriptTests(Scratch):
    """The seed-state root script and its LaunchDaemon script under /bin/sh against doubles."""
    OWNER = 'owner'

    def setUp(self):
        super().setUp()
        self.root = self.tmp / 'root'
        self.bin = identity.write_doubles(self.tmp / 'doubles')
        self.prefs = self.root / 'Library/Preferences'
        self.byhost = self.root / f'Users/{self.OWNER}/Library/Preferences/ByHost'
        self.byhost.mkdir(parents=True)
        self.prefs.mkdir(parents=True)
        self.pm_old = self.prefs / f'com.apple.PowerManagement.{HW_OLD}.plist'
        self.pm_old.write_bytes(plistlib.dumps({'Custom Profile': {'AC Power': {'Sleep Disabled': 1}}}))
        for domain in ('com.apple.windowserver.displays', 'com.apple.ColorSync.Devices', 'com.apple.Spotlight'):
            (self.byhost / f'{domain}.{HW_OLD}.plist').write_bytes(plistlib.dumps({'domain': domain}))
        settings, readback = identity.manifest_pmset(ROOT / 'config/provision-manifest.template.json')
        self.settings, self.readback = settings, readback
        self.script = self.tmp / 'seed.sh'
        self.script.write_text(identity.seed_script(HW_OLD, HW_NEW, self.OWNER, settings, readback))

    def run_sh(self, path, booted):
        env = dict(os.environ, BSID_TEST_ROOT=str(self.root), BSID_TEST_BIN=str(self.bin), BSID_DOUBLE_UUID=booted)
        return subprocess.run(['/bin/sh', str(path)], env=env, capture_output=True, text=True, timeout=60)

    def daemon(self):
        return self.root / 'Library/Application Support/BigSurf/identity-pmset.sh'

    def plist(self):
        return self.root / f'Library/LaunchDaemons/{identity.PMSET_LABEL}.plist'

    def test_the_seed_copies_the_uuid_keyed_files_and_installs_the_daemon(self):
        r = self.run_sh(self.script, HW_OLD)
        self.assertEqual(r.returncode, 0, r.stdout + r.stderr)
        self.assertIn('seed-state: ok', r.stdout)
        new_uuid = HW_NEW
        self.assertEqual((self.prefs / f'com.apple.PowerManagement.{new_uuid}.plist').read_bytes(),
                         self.pm_old.read_bytes())
        for domain in ('com.apple.windowserver.displays', 'com.apple.ColorSync.Devices'):
            self.assertTrue((self.byhost / f'{domain}.{new_uuid}.plist').exists(), domain)
        self.assertFalse((self.byhost / f'com.apple.Spotlight.{new_uuid}.plist').exists())
        self.assertEqual(plistlib.loads(self.plist().read_bytes())['ProgramArguments'],
                         ['/bin/sh', '/Library/Application Support/BigSurf/identity-pmset.sh'])
        calls = (self.root / '.calls').read_text()
        self.assertIn(f'launchctl enable system/{identity.PMSET_LABEL}', calls)
        self.assertNotIn('pmset -a', calls)          # nothing changes on the running identity
        self.assertNoValues(r.stdout + r.stderr)
        again = self.run_sh(self.script, HW_OLD)
        self.assertEqual(again.returncode, 0)
        self.assertIn('pmset plist: already copied', again.stdout)

    def test_the_seed_refuses_the_raw_system_uuid(self):
        # macOS never reports SystemUUID itself as IOPlatformUUID; a script keyed by it would refuse on the device
        r = self.run_sh(self.script, OLD['SystemUUID'])
        self.assertEqual(r.returncode, 1)
        self.assertIn('not the one this script was made from', r.stdout)
        self.assertFalse(self.plist().exists())

    def test_the_daemon_does_nothing_on_the_raw_new_system_uuid(self):
        self.assertEqual(self.run_sh(self.script, HW_OLD).returncode, 0)
        self.run_sh(self.daemon(), NEW['SystemUUID'])
        self.assertIn('nothing done', (self.root / 'Library/Logs/BigSurf/identity-pmset.log').read_text())
        self.assertTrue(self.plist().exists())

    def test_the_seed_refuses_another_booted_uuid_and_armed_hibernation(self):
        r = self.run_sh(self.script, HW_NEW)
        self.assertEqual(r.returncode, 1)
        self.assertIn('not the one this script was made from', r.stdout)
        (self.root / 'Users/Shared').mkdir(parents=True)
        (self.root / 'Users/Shared/bigsurf-hibernate-pmset.json').write_text('{}')
        r = self.run_sh(self.script, HW_OLD)
        self.assertEqual(r.returncode, 1)
        self.assertIn('hibernation is armed', r.stdout)
        self.assertFalse(self.plist().exists())
        self.assertFalse((self.prefs / f'com.apple.PowerManagement.{HW_NEW}.plist').exists())

    def test_an_existing_new_uuid_file_is_kept(self):
        target = self.byhost / f'com.apple.windowserver.displays.{HW_NEW}.plist'
        target.write_bytes(plistlib.dumps({'mine': 1}))
        r = self.run_sh(self.script, HW_OLD)
        self.assertEqual(r.returncode, 0)
        self.assertIn('the new UUID\'s file exists; kept', r.stdout)
        self.assertEqual(plistlib.loads(target.read_bytes()), {'mine': 1})

    def test_the_daemon_applies_the_manifest_block_on_the_new_uuid_only_and_removes_itself(self):
        self.assertEqual(self.run_sh(self.script, HW_OLD).returncode, 0)
        log = self.root / 'Library/Logs/BigSurf/identity-pmset.log'
        r = self.run_sh(self.daemon(), HW_OLD)          # a fallback boot on the old identity
        self.assertEqual(r.returncode, 0)
        self.assertIn('nothing done', log.read_text())
        self.assertTrue(self.plist().exists())
        r = self.run_sh(self.daemon(), HW_NEW)
        self.assertEqual(r.returncode, 0)
        text = log.read_text()
        self.assertIn('pmset -a ' + ' '.join(f'{k} {v}' for k, v in self.settings.items()), text)
        self.assertIn('readback as manifest', text)
        self.assertFalse(self.plist().exists())
        self.assertNoValues(text)

    def test_the_daemon_keeps_its_plist_when_the_readback_differs(self):
        self.assertEqual(self.run_sh(self.script, HW_OLD).returncode, 0)
        # a pmset that ignores -a: the readback cannot match
        (self.bin / 'pmset').write_text('#!/bin/sh\n[ "$1" = -g ] && echo " SleepDisabled 0"\nexit 0\n')
        self.run_sh(self.daemon(), HW_NEW)
        log = (self.root / 'Library/Logs/BigSurf/identity-pmset.log').read_text()
        self.assertIn('readback differs: SleepDisabled; applying the block again', log)
        self.assertEqual(log.count('pmset -a '), 2)          # applied once more, then given up
        self.assertIn('readback differs: SleepDisabled\n', log)
        self.assertTrue(self.plist().exists())

    def wrap_pmset(self, hide_reads=0, ignore_first_apply=False):
        # The real double behind a wrapper: the first HIDE_READS `pmset -g` calls (the daemon's wait for pmset is the
        # first) omit standby and powernap, as powerd did early in the first boot of the new model (#901), and
        # IGNORE_FIRST_APPLY drops the first `pmset -a`. sleep records its calls instead of waiting.
        (self.bin / 'pmset').rename(self.bin / 'pmset.real')
        (self.bin / 'pmset').write_text(f'''#!/bin/sh
D=$(dirname "$0")
if [ "$1" = -a ] && [ -n "{'1' if ignore_first_apply else ''}" ] && [ ! -f "$BSID_TEST_ROOT/.ignored" ]; then
	touch "$BSID_TEST_ROOT/.ignored"; exit 0
fi
if [ "$1" = -g ] && [ -z "${{2:-}}" ]; then
	c=$(cat "$BSID_TEST_ROOT/.reads" 2>/dev/null || echo 0); c=$((c + 1)); echo $c > "$BSID_TEST_ROOT/.reads"
	if [ $c -le {hide_reads} ]; then "$D/pmset.real" -g | grep -v -E '^ (standby|powernap) '; exit 0; fi
fi
exec "$D/pmset.real" "$@"
''')
        (self.bin / 'sleep').write_text('#!/bin/sh\necho "sleep $*" >> "$BSID_TEST_ROOT/.calls"\n')
        for name in ('pmset', 'sleep'):
            os.chmod(self.bin / name, 0o755)

    def daemon_run(self):
        self.assertEqual(self.run_sh(self.script, HW_OLD).returncode, 0)
        self.assertEqual(self.run_sh(self.daemon(), HW_NEW).returncode, 0)
        calls = (self.root / '.calls').read_text()
        return (self.root / 'Library/Logs/BigSurf/identity-pmset.log').read_text(), calls.count('sleep 10\n')

    def test_the_daemon_reads_again_while_powerd_does_not_list_a_key_yet(self):
        self.wrap_pmset(hide_reads=4)        # readbacks 1-3 lack standby and powernap, the 4th lists them
        log, waits = self.daemon_run()
        self.assertIn('pmset -g lists no standby powernap yet', log)
        self.assertIn('readback as manifest after 30 s', log)
        self.assertNotIn('readback differs', log)
        self.assertEqual(waits, 3)
        self.assertFalse(self.plist().exists())

    def test_a_key_still_missing_after_two_minutes_keeps_the_plist(self):
        self.wrap_pmset(hide_reads=1000)
        log, waits = self.daemon_run()
        self.assertEqual(waits, 12)
        self.assertIn('readback missing: standby powernap (still not listed after 120 s', log)
        self.assertNotIn('readback as manifest', log)
        self.assertTrue(self.plist().exists())

    def test_a_key_listed_with_another_value_gets_the_block_once_more(self):
        (self.root / '.pmset').write_text(''.join(f'{k} 9\n' for k in self.readback))
        self.wrap_pmset(ignore_first_apply=True)
        log, waits = self.daemon_run()
        self.assertIn('applying the block again', log)
        self.assertIn('readback as manifest', log)
        self.assertEqual(waits, 0)
        self.assertFalse(self.plist().exists())

    def test_seed_state_command_writes_mode_0600_under_private_identity_with_a_host_run(self):
        new = self.private / 'identity/MacBookPro16,2.plist'
        new.parent.mkdir()
        new.write_bytes(plistlib.dumps(NEW))
        out = self.private / 'identity/seed-mbp162.sh'
        receipt, real = [], subprocess.run

        def fake(argv, *a, **kw):
            if 'helper-receipt' in argv:
                receipt.append(argv)
                return subprocess.CompletedProcess(argv, 0)
            return real(argv, *a, **kw)
        with mock.patch.object(identity.subprocess, 'run', fake):
            rc, text = run_quiet(['seed-state', '--identity', str(new), '--out', str(out), '--user', self.OWNER,
                                  '--manifest', str(ROOT / 'config/provision-manifest.template.json'), '--receipt'])
        self.assertEqual(rc, 0, text)
        self.assertEqual(os.stat(out).st_mode & 0o777, 0o600)
        self.assertIn('readback as manifest', text)
        self.assertEqual(receipt[0][-3:], [str(out), '--host-run-log', str(out.with_suffix('.host-run.log'))])
        self.assertNoValues(text + out.with_suffix('.host-run.log').read_text())
        script = out.read_text()
        self.assertIn(f'OLD={HW_OLD}', script.replace("'", '').replace('"', ''))
        self.assertIn(f'NEW={HW_NEW}', script.replace("'", '').replace('"', ''))
        self.assertNotIn(OLD['SystemUUID'], script)
        self.assertNotIn(NEW['SystemUUID'], script)
        rc, text = run_quiet(['seed-state', '--identity', str(new), '--out', str(self.tmp / 'x.sh'), '--user', 'o'])
        self.assertEqual(rc, 2)

    def test_the_pmset_block_is_the_manifest_component(self):
        manifest = json.loads((ROOT / 'config/provision-manifest.template.json').read_text())
        component = next(c for c in manifest['components'] if c['kind'] == 'pmset')
        self.assertEqual((self.settings, self.readback), (component['settings'], component['readback']))


def facts_fp(run_dir):
    return identity.load_facts(run_dir)['platform_fingerprint']


class HardwareUuidTests(unittest.TestCase):
    NAMESPACE = bytes([0x2A, 0x06, 0x19, 0x90, 0xD3, 0x8D, 0x44, 0x40, 0xA1, 0x39, 0xC4, 0x97, 0x70, 0x37, 0x65, 0xAC])

    def test_known_answer_by_hand(self):
        # sha1(namespace || 00000000000040008000000000000001) = 65d1b878 a526 d4ac 9655 22922a5e14a0 ...;
        # byte 6 0xd4 -> 0x54 (version 5), byte 8 0x96 stays 0x96 (variant 10)
        self.assertEqual(identity.hardware_uuid('00000000-0000-4000-8000-000000000001'),
                         '65D1B878-A526-54AC-9655-22922A5E14A0')

    def test_matches_the_xnu_algorithm(self):
        import hashlib
        for value in (OLD['SystemUUID'], NEW['SystemUUID'], 'FEDCBA98-7654-4321-8FED-CBA987654321'):
            raw = bytes.fromhex(value.replace('-', ''))          # system-id: big endian, textual order
            d = bytearray(hashlib.sha1(self.NAMESPACE + raw).digest()[:16])
            d[6] = (d[6] & 0x0F) | 0x50
            d[8] = (d[8] & 0x3F) | 0x80
            h = d.hex().upper()
            want = f'{h[:8]}-{h[8:12]}-{h[12:16]}-{h[16:20]}-{h[20:]}'
            self.assertEqual(identity.hardware_uuid(value), want)
            self.assertEqual(identity.hardware_uuid(value.lower()), want)
            self.assertNotEqual(want, value)
            self.assertRegex(want, identity.UUID_RE)


class BaselineCompareTests(Scratch):
    BOARD_OLD, BOARD_NEW = 'Mac-CFF7D910A743CAAF', 'Mac-5F9802EFE386AA28'

    def device(self, ident, board, resource, agpm, kexts=('com.apple.driver.AGPM', 'org.bigsurf.Display'),
               sleep='0', reports=(), lowpower=None):
        platform = plistlib.dumps([{'model': ident['SystemProductName'].encode() + b'\0', 'board-id': board.encode() + b'\0',
                                    'system-type': b'\x08', 'IOPlatformSerialNumber': ident['SystemSerialNumber'],
                                    'IOPlatformUUID': identity.hardware_uuid(ident['SystemUUID']), 'serial-number': b'\0' + ident['SystemSerialNumber'].encode()}])
        fb = plistlib.dumps([{'IOObjectClass': 'BigSurfIntelFramebuffer', 'BigSurfFlipCount': 3, 'BigSurfVRR': 1,
                              'IORegistryEntryChildren': [{'IOObjectClass': 'AGPM'}] if agpm else []}])
        lp = '' if lowpower is None else f' lowpowermode\t\t{lowpower}\n'
        outputs = {
            'sysctl': ident['SystemProductName'] + '\n',
            'IOPlatformExpertDevice': platform,
            'X86PlatformPlugin': plistlib.dumps([{'IOPPFDiagDict': {'ResourceName': resource}}]),
            'BigSurfIntelFramebuffer': fb,
            'AppleGraphicsDevicePolicy': plistlib.dumps([{'ConfigMap': {self.BOARD_OLD: 'Config3'}}]),
            ('pmset', 'custom'): 'AC Power:\n hibernatemode 0\n sleep 0\n' + lp + 'Battery Power:\n sleep 0\n' + lp,
            ('pmset', 'batt'): " -InternalBattery-0 (id=1)\t80%; charging\n",
            ('pmset', 'therm'): 'No thermal warning level has been recorded\n',
            ('pmset', '-g'): f'System-wide power settings:\n SleepDisabled\t\t1\nCurrently in use:\n sleep\t\t{sleep}\n' + lp,
            'current_state': '{\n    "powersource.battery" = 0;\n}\n',
            'kmutil': ''.join(f'  1  0  0xffffff  0x1  0x1  {k} (1.0) 11111111-2222-3333-4444-555555555555 <1>\n'
                              for k in kexts),
            'system_profiler': json.dumps({'SPDisplaysDataType': [{'spdisplays_ndrvs': [
                {'_name': 'Built-in', '_spdisplays_resolution': '2880 x 1920 @ 120.00Hz'}]}]}),
            'networksetup': 'Hardware Port: Wi-Fi\nDevice: en0\nEthernet Address: 02:00:00:00:00:01\n',
            'ComputerName': 'Owner Surface\n', 'LocalHostName': 'owner-surface\n',
            'fdesetup': 'FileVault is Off.\n',
            'hibernate': 'armed: no\nSleepDisabled 1\n',
            'fallbacks': f"EFI/OC: OpenCore.efi x, model {ident['SystemProductName']}\n",
            'bigsurf.py': f"ok {identity.hardware_uuid(ident['SystemUUID'])} serial {ident['SystemSerialNumber']} /Users/owner/x\n",
            'ps': '/usr/sbin/cfprefsd\n/usr/libexec/biometrickitd\n',
            'find': '/System/Library/PrivateFrameworks/AppleGVA.framework/Resources/Info.plist\n',
            'ls': ''.join(f'{r}\n' for r in reports),
        }

        def run_command(argv):
            joined = ' '.join(argv)
            for key, value in outputs.items():
                if (isinstance(key, tuple) and all(k in joined for k in key)) or (isinstance(key, str) and key in joined):
                    if key == 'ls' and 'Library/Logs' not in joined:
                        continue
                    return 0, value if isinstance(value, bytes) else value.encode()
            return 1, b''

        def read_file(path):
            if path.endswith(f"com.apple.PowerManagement.{identity.hardware_uuid(ident['SystemUUID'])}.plist"):
                return b'plist'
            if path == identity.PLATFORM_SUPPORT:
                return plistlib.dumps({'SupportedBoardIds': [self.BOARD_OLD, self.BOARD_NEW]})
            if path.endswith('AppleGVA.framework/Resources/Info.plist'):
                return self.BOARD_OLD.encode()
            return None
        return run_command, read_file

    def collect(self, name, *args, **kw):
        run_command, read_file = self.device(*args, **kw)
        target, facts = identity.baseline(self.tmp / name, run_command, read_file, salt='s')
        return target, facts

    def test_baseline_holds_the_readings_and_no_identity_value(self):
        target, facts = self.collect('m7', OLD, self.BOARD_OLD, f'{self.BOARD_OLD}.plist', True)
        text = target.read_text()
        self.assertNoValues(text, ['02:00:00:00:00:01', '/Users/owner', 'Owner Surface', 'owner-surface'])
        self.assertEqual((facts['hw_model'], facts['board_id'], facts['system_type'], facts['agdp_config']),
                         ('iMac20,1', self.BOARD_OLD, 8, 'Config3'))
        self.assertTrue(facts['agpm_on_framebuffer'])
        self.assertTrue(facts['pm_plist_booted_uuid'])
        self.assertTrue(facts['platform_support']['MacBookPro16,2'])
        self.assertEqual(facts['applegva'], {'iMac20,1': ['Resources/Info.plist']})
        self.assertEqual(facts['processes'], {'TouchBarServer': False, 'biometrickitd': True})
        self.assertEqual(facts['powersource_battery'], 0)
        self.assertEqual(facts['platform_fingerprint'],
                         identity.platform_fingerprint(OLD['SystemSerialNumber'], HW_OLD))
        self.assertEqual(facts['platform_fingerprint'], identity.identity_platform_fingerprint(OLD))
        self.assertIn('<hardware-uuid>', json.loads(text)['readings']['bigsurf-status']['text'])
        with self.assertRaises(identity.Refusal):
            self.collect('m7', OLD, self.BOARD_OLD, f'{self.BOARD_OLD}.plist', True)

    def test_compare_lists_the_expected_switch_and_nothing_else(self):
        self.collect('m7', OLD, self.BOARD_OLD, f'{self.BOARD_OLD}.plist', True)
        # what the #901 boot showed: AGPM still attached, Low Power Mode listed, the board's Apple kexts and a
        # cryptex's kext loaded
        board_kexts = identity.MODEL_CHANGES['MacBookPro16,2']['kexts']
        self.collect('m9', NEW, self.BOARD_NEW, f'{self.BOARD_NEW}.plist', True, lowpower='0',
                     kexts=('com.apple.driver.AGPM', 'org.bigsurf.Display', 'com.apple.driver.DiskImages.CryptoEncoding')
                     + board_kexts)
        new = self.private / 'identity/new.plist'
        new.parent.mkdir()
        new.write_bytes(plistlib.dumps(NEW))
        rc, text = run_quiet(['compare', str(self.tmp / 'm7'), str(self.tmp / 'm9'), '--identity', str(new)])
        self.assertEqual(rc, 0, text)
        self.assertIn(f'expected: {6 + 3 + len(board_kexts)}', text)
        self.assertIn('UNEXPECTED: 0', text)
        self.assertIn('agdp_config: Config3 -> Default', text)
        self.assertIn('agpm_on_framebuffer: True -> True', text)
        self.assertIn('pmset_custom Battery Power/lowpowermode: None -> 0 (MacBookPro16,2 lists it)', text)
        self.assertIn('kext newly loaded: com.apple.driver.AppleFIVRDriver (MacBookPro16,2 board kext)', text)
        self.assertIn('kext newly loaded: com.apple.driver.DiskImages.CryptoEncoding (loads with a mounted', text)
        self.assertNoValues(text)
        rc, text = run_quiet(['fingerprint', str(new)])
        self.assertIn(f'platform {facts_fp(self.tmp / "m9")}', text)

    def test_compare_refuses_a_boot_that_reports_the_raw_system_uuid(self):
        self.collect('m7', OLD, self.BOARD_OLD, f'{self.BOARD_OLD}.plist', True)
        self.collect('m9', NEW, self.BOARD_NEW, f'{self.BOARD_NEW}.plist', False)
        m9 = identity.load_facts(self.tmp / 'm9')
        m9['platform_fingerprint'] = identity.platform_fingerprint(NEW['SystemSerialNumber'], NEW['SystemUUID'])
        unexpected = identity.compare(identity.load_facts(self.tmp / 'm7'), m9,
                                      identity_fp=identity.identity_platform_fingerprint(NEW))[1]
        self.assertTrue(any('want the identity file' in l for l in unexpected))

    def test_compare_flags_pmset_a_new_kext_a_new_report_and_a_missing_change(self):
        m7 = self.collect('m7', OLD, self.BOARD_OLD, f'{self.BOARD_OLD}.plist', True)[1]
        m9 = self.collect('m9', NEW, self.BOARD_NEW, f'{self.BOARD_OLD}.plist', False, sleep='10',
                          kexts=('com.apple.driver.AGPM', 'org.bigsurf.Display', 'com.apple.driver.AppleMuxControl2'),
                          reports=('Kernel-2026-11-21.panic',))[1]
        expected, unexpected, other = identity.compare(m7, m9)
        self.assertIn('pmset Currently in use/sleep: 0 -> 10', unexpected)
        self.assertIn('kext newly loaded: com.apple.driver.AppleMuxControl2', unexpected)
        self.assertIn('new diagnostic report: /Library/Logs/DiagnosticReports/Kernel-2026-11-21.panic', unexpected)
        self.assertTrue(any(l.startswith('x86_resource') and 'want Mac-5F9802EFE386AA28.plist' in l for l in unexpected))
        self.assertIn('fallback_models: [\'iMac20,1\'] -> [\'MacBookPro16,2\']', other)
        self.assertTrue(any(l.startswith('agpm_on_framebuffer: True -> False (want True)') for l in unexpected))
        wrong = identity.platform_fingerprint('TESTSERIAL09', NEW['SystemUUID'])
        self.assertTrue(any('want the identity file' in l for l in identity.compare(m7, m9, identity_fp=wrong)[1]))

    def test_model_changes_cover_only_their_model_and_only_new_keys(self):
        m7 = self.collect('m7', OLD, self.BOARD_OLD, f'{self.BOARD_OLD}.plist', True, lowpower='0')[1]
        m9 = self.collect('m9', NEW, self.BOARD_NEW, f'{self.BOARD_NEW}.plist', True, lowpower='1',
                          kexts=('com.apple.driver.AGPM', 'org.bigsurf.Display', 'com.apple.driver.AppleFIVRDriver'))[1]
        # a key the old model already listed that changes value is not the model's doing
        unexpected = identity.compare(m7, m9)[1]
        self.assertIn('pmset Currently in use/lowpowermode: 0 -> 1', unexpected)
        self.assertNotIn('kext newly loaded: com.apple.driver.AppleFIVRDriver', unexpected)
        # the same readings judged as a switch to another model: its board kext and laptop key are unexpected
        m7.update(pmset={}, pmset_custom={})
        expected, unexpected, other = identity.compare(m7, m9, model='MacBookPro16,1')
        self.assertIn('kext newly loaded: com.apple.driver.AppleFIVRDriver', unexpected)
        self.assertIn('pmset Currently in use/lowpowermode: None -> 1', unexpected)
        self.assertFalse(any(l.startswith('agpm_on_framebuffer') for l in expected + unexpected + other))


if __name__ == '__main__':
    unittest.main()
