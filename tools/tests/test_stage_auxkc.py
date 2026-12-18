"""Tests for tools/stage-auxkc.py (#44 AuxKC install/rollback) on a synthetic candidate and a fake Surface runner:
no Surface, no kmutil, nothing from refs/."""

import contextlib
import hashlib
import importlib.util
import io
import json
from pathlib import Path
import plistlib
import re
import shlex
import struct
import tempfile
import unittest
from unittest import mock

HERE = Path(__file__).resolve().parent
ROOT = HERE.parents[1]


def load(name, path):
    spec = importlib.util.spec_from_file_location(name, ROOT / path)
    module = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(module)
    return module


aux = load('stage_auxkc', 'tools/stage-auxkc.py')
XE = aux.lib('stage-xe.py')


def sha(data):
    return hashlib.sha256(data).hexdigest()


KIT_UUID = bytes.fromhex('0123456789abcdef0123456789abcdef')
OLD_UUID = '89ABCDEF-0123-4567-89AB-CDEF01234567'
NEW_UUID = '01234567-89AB-CDEF-0123-456789ABCDEF'


def macho():
    return (struct.pack('<8I', 0xFEEDFACF, 0x01000007, 3, 11, 1, 24, 0, 0) + struct.pack('<2I', 0x1b, 24)
            + KIT_UUID + b'\0' * 256 + b'BigSurfIntelFramebuffer')


def validation(root, variant='adopt'):
    """A tools/test-display.py-shaped output with the framebuffer candidate."""
    v = root / 'validation'
    contents = v / 'candidate/BigSurfDisplay.kext/Contents'
    (contents / 'MacOS').mkdir(parents=True)
    (contents / 'Info.plist').write_bytes((ROOT / 'drivers/Display/Info.plist').read_bytes())
    (contents / 'MacOS/BigSurfDisplay').write_bytes(macho())
    build = {'candidate_only': True, 'hardware_qualified': False, 'installation_performed': False,
             'bundle': 'framebuffer', 'variant': variant, 'binary_sha256': sha(macho())}
    (v / 'candidate/build.json').write_text(json.dumps(build))
    report = {'offline_verdict': 'PASS', 'counts': {'PASS': 1, 'FAIL': 0}, 'source_hashes': {'a': '1'},
              'source_hashes_after': {'a': '1'}, 'candidate_binary_sha256': sha(macho()),
              'candidate_build_json_sha256': sha((v / 'candidate/build.json').read_bytes()), 'head': 'abc'}
    (v / 'report.json').write_text(json.dumps(report))
    return v


INSPECT_BEFORE = ('No variant specified, falling back to release\n'
                  'com.highpoint-tech.kext.HighPointRR\t(5.3.1)\t1A2B\n')
INSPECT_OURS = INSPECT_BEFORE + f'org.bigsurf.Display\t(0.1.0)\t<{NEW_UUID}>\n'


class FakeSurface:
    """Answers the stage-auxkc.py commands from a small model of the Surface; unknown commands fail the test."""

    def __init__(self, test, kit_files, csr='%7f%00%00%00', approve=True, lease='C', boot='keepsyms=1 bigsurf-ram=3',
                 ps='/usr/sbin/sshd -i\n', xe=b'', staged=False, installed=False, aux_ids=INSPECT_BEFORE,
                 rebuild=None, rebuild_exit=0):
        self.test, self.kit_files = test, kit_files
        self.host, self.sudo_password = 'owner@surface.example', 'pw'
        self.csr, self.approve, self.lease, self.boot, self.ps, self.xe = csr, approve, lease, boot, ps, xe
        self.staged, self.installed, self.aux, self.new = staged, installed, aux_ids, None
        self.rebuild, self.rebuild_exit = rebuild, rebuild_exit
        self.calls, self.mutations = [], []
        self.other_staged = {'OtherVendor.kext', 'BigSurfDisplay.kext'}
        self.staged_removal_fails = False
        self.staged_check_fails = False
        self.staged_reappears = False
        self.staged_checks = 0
        self.load_reply = (0, b'')   # kmutil load's exit and output when it rebuilds the collection
        boot_cmd = XE['BOOT_ARGS_COMMAND']
        self.static = {aux.GUARDS['lease']: lambda: json.dumps({'holder': self.lease}),
                       boot_cmd: lambda: f'{self.boot}\n\x01\nboot-args\t{self.boot}\n',
                       aux.GUARDS['processes']: lambda: self.ps,
                       aux.GUARDS['xe-service']: lambda: self.xe,
                       aux.GUARDS['staged']: lambda: (f'drwxr-xr-x  3 root  wheel  96 {aux.STAGED}\n' if self.staged
                                                      else aux.ABSENT + '\n'),
                       aux.RECORD['csr']: lambda: f'csr-active-config\t{self.csr}\n'
                                                  'System Integrity Protection status: disabled.\n',
                       aux.RECORD['extensions']: lambda: 'HighPointRR.kext\n' + ('BigSurfDisplay.kext\n'
                                                                                 if self.installed else ''),
                       aux.RECORD['bundle']: self.bundle,
                       aux.RECORD['codesign']: lambda: ('Executable=/Library/Extensions/BigSurfDisplay.kext\n'
                                                        'CDHash=' + 'ab' * 20 + '\n') if self.installed else aux.ABSENT,
                       aux.RECORD['aux-kc']: lambda: sha(self.aux.encode()) + '  ' + aux.AUX_KC + '\n',
                       aux.RECORD['aux-loaded']: lambda: 'No variant specified, falling back to release\n',
                       aux.RECORD['aux-unloaded']: lambda: 'No variant specified, falling back to release\n',
                       aux.RECORD['aux-inspect']: lambda: self.aux,
                       'kmutil showloaded --list-only': lambda: '',
                       aux.POLICY: lambda: ("policy||org.bigsurf.Display|0||8\n" if self.staged else ''),
                       aux.UNINSTALL['inspect-new'][0]: lambda: self.new if self.new is not None else 'Error: no file'}

    def bundle(self):
        if not self.installed:
            return aux.ABSENT + '\n'
        files = dict(self.kit_files, **{'Contents/MacOS/BigSurfDisplay': 'cd' * 32,
                                        'Contents/_CodeSignature/CodeResources': 'ef' * 32})
        return ''.join(f'{v}  ./{k}\n' for k, v in sorted(files.items())) + 'owner root:wheel 755\n'

    def run(self, command, data=None, timeout=300, secret=False):
        self.calls.append((command, secret))
        if command.startswith("sudo -S -p ''"):
            self.test.assertTrue(secret)
            self.test.assertTrue(data.startswith(b'pw\n'))
        else:
            self.test.assertFalse(secret)
        if command in self.static:
            out = self.static[command]()
            code = 1 if command == aux.UNINSTALL['inspect-new'][0] and self.new is None else 0
            return XE['Result'](code, out if isinstance(out, bytes) else out.encode(), b'')
        if aux.ACTIVE_PROFILE != 'display' and command == aux.sudo_sh(
                f'test ! -e {aux.q(aux.STAGED)} && test ! -L {aux.q(aux.STAGED)}'):
            self.staged_checks += 1
            if self.staged_reappears and self.staged_checks == 2:
                self.staged = True
            return XE['Result'](1 if self.staged or self.staged_check_fails else 0, b'')
        self.mutations.append(command)
        if 'kmutil' in command and command.startswith('kmutil') is False and 'sudo' not in command:
            self.test.fail(f'kmutil outside sudo: {command}')
        if command.startswith('umask 022'):
            self.test.assertTrue(data)
            return XE['Result'](0)
        if command.startswith(f'if [ -d {aux.STAGING}/'):
            return XE['Result'](0, ''.join(f'{v}  ./{k}\n' for k, v in sorted(self.kit_files.items())).encode())
        if 'codesign --force --sign -' in command:
            self.installed = True
            return XE['Result'](0)
        if 'kmutil load -p' in command or 'kmutil load --no-authorization --bundle-path' in command:
            if self.approve:
                self.aux = self.aux if getattr(self, 'approve_keeps_aux', False) else INSPECT_OURS
                return XE['Result'](*self.load_reply)
            self.staged = True
            return XE['Result'](27, b'Error Domain=KMErrorDomain Code=27 "Extension with identifiers '
                                    b'org.bigsurf.Display not approved to load. Please approve using System '
                                    b'Settings."')
        if command == aux.UNINSTALL['remove'][0]:
            self.installed = False
            if aux.ACTIVE_PROFILE != 'display' and aux.STAGED in command and not self.staged_removal_fails:
                self.staged = False
            return XE['Result'](0)
        if 'kmutil create -n aux' in command or 'auxkc-backup' in command and 'cp -p' in command:
            self.new = self.rebuild if self.rebuild is not None else INSPECT_BEFORE
            return XE['Result'](self.rebuild_exit, b'built')
        if command == aux.UNINSTALL['replace'][0]:
            self.aux, self.new = self.new, None
            return XE['Result'](0)
        if command == aux.UNINSTALL['discard'][0]:
            self.new = None
            return XE['Result'](0)
        self.test.fail(f'unexpected remote command {command!r}')


def check_authorization_option(test, profile, kit, files, root):
    # Exercise the CLI planner and actual install operation with a fake Surface for both fixed profiles.
    for enabled in (False, True):
        option = ['--no-authorization'] if enabled else []
        with test.subTest(profile=profile, enabled=enabled), contextlib.redirect_stdout(io.StringIO()) as out:
            test.assertEqual(aux.main(['--profile', profile, 'install', str(kit), *option, '--dry-run']), 0)
        plan = json.loads(out.getvalue())
        test.assertIs(plan['no_authorization'], enabled)
        load = next(row for row in plan['steps'] if row['label'] == 'load')
        test.assertTrue(load['sudo'])
        expected = (f'kmutil load --no-authorization --bundle-path {aux.TARGET}' if enabled
                    else f'kmutil load -p {aux.TARGET}')
        test.assertIn(expected, load['command'])
        if not enabled:
            test.assertNotIn('--no-authorization', load['command'])
        fake = FakeSurface(test, files, approve=False)
        with contextlib.redirect_stdout(io.StringIO()):
            code = aux.operate('install', kit, root / f'live-{profile}-{enabled}', fake,
                               stamp='20261106T120000', no_authorization=enabled)
        record = json.loads((root / f'live-{profile}-{enabled}' / 'record.json').read_text())
        test.assertEqual((code, record['state']), (4, 'pending-approval'))
        test.assertIs(record['no_authorization'], enabled)
        loads = [command for command, _ in fake.calls if 'kmutil load' in command]
        test.assertEqual(len(loads), 1)
        test.assertEqual(loads[0], load['command'])
        with mock.patch.object(aux, 'lib', return_value={'make_transport': lambda *a: object()}), \
             mock.patch.object(aux, 'operate', return_value=0) as call:
            test.assertEqual(aux.main(['--profile', profile, 'install', str(kit), *option,
                                      '--output', str(root / 'cli-evidence')]), 0)
            test.assertIs(call.call_args.kwargs['no_authorization'], enabled)
    for action in ('status', 'uninstall'):
        with test.subTest(profile=profile, action=action), contextlib.redirect_stderr(io.StringIO()), \
             test.assertRaises(SystemExit) as error:
            aux.main(['--profile', profile, action, str(kit), '--no-authorization', '--dry-run'])
        test.assertEqual(error.exception.code, 2)


class AuxKcTests(unittest.TestCase):
    def setUp(self):
        self.tmp = tempfile.TemporaryDirectory()
        self.root = Path(self.tmp.name)
        self.validation = validation(self.root)
        self.kit = self.root / 'kit'
        self.manifest = aux.prepare(self.validation, self.kit, name='display-44-adopt-900')

    def tearDown(self):
        self.tmp.cleanup()

    def surface(self, **kw):
        return FakeSurface(self, self.manifest['files'], **kw)

    def operate(self, action, fake, name='run', **kw):
        with contextlib.redirect_stdout(io.StringIO()):
            code = aux.operate(action, self.kit, self.root / name, fake, stamp='20261106T120000', **kw)
        return code, json.loads((self.root / name / 'record.json').read_text())

    def test_install_authorization_option(self):
        check_authorization_option(self, 'display', self.kit, self.manifest['files'], self.root)

    def test_prepare(self):
        m = self.manifest
        self.assertEqual((m['bundle_id'], m['bundle'], m['binary_sha256']), ('org.bigsurf.Display',
                                                                             'BigSurfDisplay.kext', sha(macho())))
        self.assertEqual(m['personality']['IOProbeScore'], 21000)
        self.assertEqual(m['personality']['IOMatchCategory'], 'IOFramebuffer')
        self.assertTrue(all(c['pass'] for c in m['checks']))
        self.assertEqual(sorted(m['files']), ['Contents/Info.plist', 'Contents/MacOS/BigSurfDisplay'])
        aux.verify_kit(self.kit)
        (self.kit / 'BigSurfDisplay.kext/Contents/Info.plist').write_bytes(b'edited')
        with self.assertRaisesRegex(aux.AuxError, 'differs'):
            aux.verify_kit(self.kit)
        with self.assertRaisesRegex(aux.AuxError, 'must not exist'):
            aux.prepare(self.validation, self.kit)
        other = validation(self.root / 'early', variant='early')   # not the adopt build
        with self.assertRaisesRegex(aux.AuxError, 'DK-BUILD'):
            aux.prepare(other, self.root / 'kit2')
        self.assertFalse((self.root / 'kit2').exists())

    def test_dry_run_prints_the_exact_sequence(self):
        with contextlib.redirect_stdout(io.StringIO()) as out:
            self.assertEqual(aux.main(['install', str(self.kit), '--dry-run']), 0)
        steps = json.loads(out.getvalue())['steps']
        commands = [s['command'] for s in steps]
        phases = [s['phase'] for s in steps]
        self.assertEqual(phases.index('before'), 4)   # lease, processes, xe state, StagedExtensions; none is kmutil
        self.assertFalse([c for c in commands[:4] if 'kmutil' in c])
        place = [s for s in steps if s['label'] == 'place'][0]
        self.assertTrue(place['sudo'])
        for part in ('chown -R root:wheel', 'chmod -R 755', 'codesign --force --sign -', 'ditto',
                     f'cp -p {aux.AUX_KC} ', f'{aux.BACKUPS}/<stamp>'):
            self.assertIn(part, place['command'])
        self.assertIn(f'kmutil load -p {aux.TARGET}', [s for s in steps if s['label'] == 'load'][0]['command'])
        self.assertEqual(phases[-1], 'after')
        with contextlib.redirect_stdout(io.StringIO()) as out:
            self.assertEqual(aux.main(['uninstall', str(self.kit), '--dry-run']), 0)
        steps = json.loads(out.getvalue())['steps']
        rebuild = [s for s in steps if s['label'] == 'rebuild'][0]['command']
        self.assertIn(f'kmutil create -n aux --volume-root / $K -B {aux.BOOT_KC} -S {aux.SYSTEM_KC} --repository '
                      f'/Library/Extensions -A {aux.NEW_KC} -z', rebuild)
        self.assertEqual([s['label'] for s in steps if s['phase'] == 'guard'], ['lease', 'processes', 'xe-service'])
        with contextlib.redirect_stdout(io.StringIO()) as out:
            aux.main(['uninstall', str(self.kit), '--dry-run', '--from-backup'])
        self.assertIn('auxkc-backup', [s for s in json.loads(out.getvalue())['steps'] if s['label'] == 'rebuild'][0]
                      ['command'])
        with contextlib.redirect_stderr(io.StringIO()) as err:
            self.assertEqual(aux.main(['install', str(self.kit)]), 2)
        self.assertIn('--output', err.getvalue())

    def test_install_with_0x27f(self):
        fake = self.surface(csr='%7f%02%00%00')
        code, record = self.operate('install', fake)
        self.assertEqual((code, record['state']), (0, 'aux-rebuilt'), record['why'])
        self.assertEqual((record['before']['csr'], record['after']['csr']), (0x27f, 0x27f))
        self.assertTrue(record['csr_allows_unapproved'])
        self.assertTrue(record['after']['in_aux_kc'])
        self.assertFalse(record['before']['in_aux_kc'])
        self.assertEqual(record['after']['cdhash'], 'ab' * 20)
        self.assertEqual(record['installed_owner'], 'root:wheel 755')
        self.assertTrue(record['installed_info_plist_matches'])
        kmutil = [c for c, _ in fake.calls if 'kmutil' in c]
        first = [i for i, (c, _) in enumerate(fake.calls) if 'kmutil' in c][0]
        self.assertGreater(first, 3)   # after every guard
        self.assertEqual(len([c for c in kmutil if 'load -p' in c]), 1)
        out = self.root / 'run'
        for path in ('commands.jsonl', 'record.json', 'summary.txt', 'before.json', 'after.json'):
            self.assertTrue((out / path).is_file(), path)
        log = (out / 'commands.jsonl').read_text()
        self.assertNotIn('"pw', log)
        self.assertIn('<sudo password>', log)

    def test_update_of_a_collected_bundle_waits_for_approval(self):
        # #103: the AuxKC still lists the previous org.bigsurf.Display while kmutil asks to approve the new one.
        fake = self.surface(approve=False, installed=True, aux_ids=INSPECT_OURS)
        code, record = self.operate('install', fake)
        self.assertEqual((code, record['state']), (4, 'pending-approval'), record['why'])
        self.assertTrue(record['before']['in_aux_kc'] and record['after']['in_aux_kc'])
        self.assertEqual(record['before']['aux_kc_sha256'], record['after']['aux_kc_sha256'])

    def test_collection_already_holds_the_kit_build(self):
        # the display install rebuilt the AuxKC for both kits; the later install finds the hash unchanged.
        fake = self.surface(installed=True, aux_ids=INSPECT_OURS)
        code, record = self.operate('install', fake)
        self.assertEqual((code, record['state']), (0, 'aux-rebuilt'), record['why'])
        self.assertEqual(record['before']['aux_kc_sha256'], record['after']['aux_kc_sha256'])
        self.assertEqual(record['kit_uuid'], NEW_UUID.replace('-', '').lower())

    def test_collection_holds_an_older_build(self):
        old = INSPECT_BEFORE + f'org.bigsurf.Display\t(0.1.0)\t<{OLD_UUID}>\n'
        fake = self.surface(installed=True, aux_ids=old)
        fake.approve_keeps_aux = True
        code, record = self.operate('install', fake)
        self.assertEqual((code, record['state']), (1, 'failed'), record['why'])
        self.assertEqual(record['after']['aux_inspect_uuid'], OLD_UUID.replace('-', '').lower())

    def test_pending_approval_at_0x7f_stops_once(self):
        fake = self.surface(approve=False)
        code, record = self.operate('install', fake)
        self.assertEqual((code, record['state']), (4, 'pending-approval'))
        self.assertIn('Privacy & Security', record['why'])
        self.assertFalse(record['csr_allows_unapproved'])
        self.assertEqual(len([c for c, _ in fake.calls if 'kmutil load' in c]), 1)   # never repeated
        self.assertTrue(record['after']['staged'])
        # a second install refuses before any kmutil (the request is open), status reports it again
        calls = len(fake.calls)
        code, record = self.operate('install', fake, 'again')
        self.assertEqual((code, record['state']), (3, 'refused'))
        self.assertIn('AUX-NOT-PENDING', record['why'])
        self.assertFalse([c for c, _ in fake.calls[calls:] if 'kmutil' in c])
        code, record = self.operate('status', fake, 'status')
        self.assertEqual((code, record['state']), (4, 'pending-approval'))
        fake.aux, fake.staged = INSPECT_OURS, False   # the owner approved and restarted
        code, record = self.operate('status', fake, 'status2')
        self.assertEqual((code, record['state']), (0, 'recorded'))
        self.assertTrue(record['before']['in_aux_kc'])

    def test_guards_refuse_before_kmutil(self):
        cases = {'lease': (dict(lease='D'), 'AUX-LEASE'),
                 'dtrace': (dict(ps='/usr/sbin/dtrace -q -o /Users/Shared/i36/run/dtrace.txt\n'), 'AUX-NO-MEASUREMENT'),
                 'session': (dict(ps='/bin/sh /Users/Shared/i36/session.sh fbwrite\n'), 'AUX-NO-MEASUREMENT'),
                 'fbwrite': (dict(ps='/Users/Shared/i36/fbwrite w -c BigSurfFramebuffer\n'), 'AUX-NO-MEASUREMENT'),
                 'reader': (dict(ps='/usr/sbin/system_profiler SPDisplaysDataType\n'), 'AUX-NO-CONFIG-READER'),
                 # BigSurfXe busy on the GPU: executing a stage, parked between two by a staged test, quarantined
                 # by its watchdog with the stage's worker possibly still inside, or in a power transition
                 'xe-running': (dict(xe=plistlib.dumps([{'BigSurfXeState': 'running:1'}])), 'AUX-NO-XE-STAGE'),
                 'xe-gated': (dict(xe=plistlib.dumps([{'BigSurfXeState': 'gated:2'}])), 'AUX-NO-XE-STAGE'),
                 'xe-quarantined': (dict(xe=plistlib.dumps([{'BigSurfXeState': 'quarantined:2:7'}])), 'AUX-NO-XE-STAGE'),
                 'xe-suspending': (dict(xe=plistlib.dumps([{'BigSurfXeState': 'suspending'}])), 'AUX-NO-XE-STAGE'),
                 'xe-resuming': (dict(xe=plistlib.dumps([{'BigSurfXeState': 'resuming'}])), 'AUX-NO-XE-STAGE'),
                 # ioreg answered something that is no BigSurfXe plist: a stage cannot be excluded
                 'xe-unreadable': (dict(xe=b'garbage'), 'AUX-NO-XE-STAGE')}
        for name, (kw, check) in cases.items():
            with self.subTest(case=name):
                fake = self.surface(**kw)
                code, record = self.operate('install', fake, name)
                self.assertEqual((code, record['state']), (3, 'refused'))
                self.assertEqual([c['check'] for c in record['guards'] if not c['pass']], [check])
                self.assertFalse([c for c, _ in fake.calls if 'kmutil' in c or 'sudo' in c])
        # every other state passes, a failed BigSurfXe included (the boot a fix is installed in)
        for state in (None, 'armed-idle', 'released', 'released-held', 'open', 'suspended', 'failed:3:-5',
                      'guarded:1:2'):
            xe = plistlib.dumps([{'BigSurfXeState': state}]) if state else b''
            self.assertTrue(aux.xe_settled(aux.xe_state(xe)), state)
        # a rollback runs in the everyday boot, with the kext it removes loaded and BigSurfXe open
        fake = self.surface(boot='keepsyms=1 bigsurf-display=2', xe=plistlib.dumps([{'BigSurfXeState': 'open'}]),
                            installed=True, aux_ids=INSPECT_OURS)
        code, record = self.operate('uninstall', fake, 'rollback')
        self.assertEqual((code, record['state']), (0, 'removed'), record['why'])
        # and is refused, before the bundle is removed, while BigSurfXe is busy
        fake = self.surface(xe=plistlib.dumps([{'BigSurfXeState': 'gated:2'}]), installed=True, aux_ids=INSPECT_OURS)
        code, record = self.operate('uninstall', fake, 'rollback-gated')
        self.assertEqual((code, record['state']), (3, 'refused'))
        self.assertEqual([c['check'] for c in record['guards'] if not c['pass']], ['AUX-NO-XE-STAGE'])
        self.assertEqual(fake.mutations, [])

    def test_install_and_status_run_in_the_everyday_boot(self):
        """operate('install') and operate('status') on a Surface in its everyday boot: bigsurf-display=2 in the running
        boot-args, BigSurfXe `open`, the previous org.bigsurf.Display loaded. The kernel keeps a loaded kext, so
        kmutil load writes the collection with the kit's build and answers exit 28, "requires a reboot" (captured on
        the Surface, macOS 25G241: kmutil load --no-authorization --bundle-path of a loaded identifier). The install
        ends aux-rebuilt with AUX-NO-XE-STAGE passing on `open`, and status records in the same boot."""
        fake = self.surface(csr='%7f%02%00%00', installed=True,
                            boot='keepsyms=1 bigsurf-ram=3 bigsurfxe=1 bigsurf-display=2 bigsurf-accel-boot=1',
                            xe=plistlib.dumps([{'BigSurfXeState': 'open'}]),
                            aux_ids=INSPECT_BEFORE + f'org.bigsurf.Display\t(0.1.0)\t<{OLD_UUID}>\n')
        fake.load_reply = (28, b'Loading extension(s): org.bigsurf.Display requires a reboot\n')
        code, record = self.operate('install', fake, no_authorization=True)
        self.assertEqual((code, record['state'], record['load_exit']), (0, 'aux-rebuilt', 28), record['why'])
        self.assertEqual({c['check']: (c['pass'], c['value']) for c in record['guards']}['AUX-NO-XE-STAGE'],
                         (True, 'open'))
        self.assertTrue(all(c['pass'] for c in record['guards']))
        self.assertEqual(record['after']['aux_inspect_uuid'], NEW_UUID.replace('-', '').lower())
        self.assertIn('bigsurf-display=2', record['before']['boot_args'])
        code, record = self.operate('status', fake, 'status')
        self.assertEqual((code, record['state']), (0, 'recorded'))

    def test_uninstall(self):
        fake = self.surface(installed=True, aux_ids=INSPECT_OURS)
        code, record = self.operate('uninstall', fake)
        self.assertEqual((code, record['state']), (0, 'removed'), record['why'])
        self.assertFalse(record['after']['in_aux_kc'])
        self.assertIsNone(record['after']['bundle_files'])
        self.assertIn('com.highpoint-tech.kext.HighPointRR', record['new_ids'])
        order = [c for c in fake.mutations]
        self.assertEqual([('rm -rf' in c, 'kmutil create' in c, 'mv -f' in c) for c in order],
                         [(True, False, False), (False, True, False), (False, False, True)])
        # the rebuild still lists ours, or lost another bundle, or failed: the AuxKC is not replaced
        for name, kw, text in (('still', dict(rebuild=INSPECT_OURS), 'still lists'),
                               ('lost', dict(rebuild='No variant specified\n'), 'lost com.highpoint'),
                               ('exit', dict(rebuild_exit=1), 'rebuild exit 1')):
            with self.subTest(case=name):
                fake = self.surface(installed=True, aux_ids=INSPECT_OURS, **kw)
                code, record = self.operate('uninstall', fake, name)
                self.assertEqual((code, record['state']), (1, 'failed'))
                self.assertIn(text, record['why'])
                self.assertFalse([c for c in fake.mutations if c == aux.UNINSTALL['replace'][0]])
                self.assertIn(aux.UNINSTALL['discard'][0], fake.mutations)
                self.assertEqual(fake.aux, INSPECT_OURS)
        fake = self.surface(installed=True, aux_ids=INSPECT_OURS)
        code, record = self.operate('uninstall', fake, 'backup', from_backup=True)
        self.assertEqual((code, record['state']), (0, 'removed'))
        self.assertTrue(any('auxkc-backup' in c and 'cp -p' in c for c in fake.mutations))

    def test_parsers(self):
        self.assertEqual(aux.csr_value('csr-active-config\t%7f%00%00%00'), 0x7f)
        self.assertEqual(aux.csr_value('csr-active-config\t%7f%02%00%00'), 0x27f)
        self.assertEqual(aux.csr_value('csr-active-config\tw%08%00%00'), 0x877)
        self.assertIsNone(aux.csr_value('nvram: Error getting variable'))
        self.assertEqual(aux.bundle_ids(INSPECT_OURS), ['com.highpoint-tech.kext.HighPointRR', 'org.bigsurf.Display'])
        self.assertEqual(aux.bundle_ids('  210 0 0xffffff7f 0x9000 0x9000 org.bigsurf.Display (0.1.0) U <38 9>'),
                         ['org.bigsurf.Display'])
        self.assertEqual(aux.third_party(['com.apple.iokit.IOGraphicsFamily', 'org.bigsurf.Display', 'a.b.c']),
                         ['a.b.c'])
        m, r = aux.processes_live('ps -axww -o args=\n/usr/bin/kmutil load\n/usr/sbin/ktrace dump\n'
                                  '/bin/zsh -c ps -axww -o args= # bigsurf-auxkc-ps\n')
        self.assertEqual((m, r), (['/usr/sbin/ktrace dump'], ['/usr/bin/kmutil load']))
        self.assertEqual(aux.xe_state(b'garbage'), '<unreadable>')
        self.assertFalse(aux.xe_settled(aux.XE_UNREADABLE))
        self.assertEqual(aux.cdhash('CDHash=0123abcd\n'), '0123abcd')
        self.assertTrue(re.search(aux.APPROVAL_RE, 'not approved to load'))


class AccelProfileTests(unittest.TestCase):
    def setUp(self):
        aux.select_profile('accel')
        self.addCleanup(aux.select_profile, 'display')
        self.tmp = tempfile.TemporaryDirectory()
        self.addCleanup(self.tmp.cleanup)
        self.root = Path(self.tmp.name)
        self.build = self.root / 'build'
        contents = self.build / 'BigSurfAccel.kext/Contents'
        (contents / 'MacOS').mkdir(parents=True)
        (contents / 'Info.plist').write_bytes(plistlib.dumps({'CFBundleIdentifier': 'org.bigsurf.Accel',
                                                             'CFBundleExecutable': 'BigSurfAccel'}))
        (contents / 'MacOS/BigSurfAccel').write_bytes(b'candidate')
        shared = ROOT / 'kexts/BigSurfXe/glue/core'
        source = ROOT / 'kexts/BigSurfAccel/Info.plist'
        self.record = {'pass': True, 'bundle_id': 'org.bigsurf.Accel',
                       'verdicts': [{'check': c, 'pass': True} for c in
                                    ('inputs', 'plist', 'headless', 'compile', 'link', 'arch', 'audit', 'kmutil')],
                       'sources': {'Info.plist': sha(source.read_bytes())},
                       'shared_sources': {n: sha((shared / n).read_bytes()) for n in
                                          ('DrmClientCore.cpp', 'DrmClientCore.hpp', 'Core.hpp')},
                       'binary_sha256': sha(b'candidate')}
        self.save_record()
        self.kit = self.root / 'kit'

    def save_record(self):
        (self.build / 'build.json').write_text(json.dumps(self.record))

    def test_install_authorization_option(self):
        manifest = aux.prepare_accel(self.build, self.kit)
        check_authorization_option(self, 'accel', self.kit, manifest['files'], self.root)

    def test_prepare_and_tamper_refusals(self):
        manifest = aux.prepare_accel(self.build, self.kit, name='accel-35')
        self.assertEqual((manifest['profile'], manifest['bundle_id'], manifest['bundle']),
                         ('accel', 'org.bigsurf.Accel', 'BigSurfAccel.kext'))
        self.assertEqual(aux.verify_kit(self.kit)[1]['binary_sha256'], sha(b'candidate'))
        aux.select_profile('display')
        with self.assertRaises(aux.AuxError): aux.verify_kit(self.kit)
        aux.select_profile('accel')
        (self.kit / 'BigSurfAccel.kext/Contents/MacOS/BigSurfAccel').write_bytes(b'tampered')
        with self.assertRaises(aux.AuxError): aux.verify_kit(self.kit)

    def test_prepare_rejects_bad_evidence(self):
        for kind in ('missing', 'failed', 'source', 'shared', 'binary'):
            with self.subTest(kind=kind):
                original = json.loads(json.dumps(self.record))
                if kind == 'missing': self.record['verdicts'].pop()
                if kind == 'failed': self.record['verdicts'][0]['pass'] = False
                if kind == 'source': self.record['sources']['Info.plist'] = '0' * 64
                if kind == 'shared': self.record['shared_sources']['DrmClientCore.cpp'] = '0' * 64
                if kind == 'binary': self.record['binary_sha256'] = '0' * 64
                self.save_record()
                with self.assertRaises(aux.AuxError): aux.prepare_accel(self.build, self.root / kind)
                self.assertFalse((self.root / kind).exists())
                self.record = original
        self.save_record()

    def test_install_status_and_rollback_preserve_other_staging(self):
        manifest = aux.prepare_accel(self.build, self.kit)
        accel_ids = INSPECT_BEFORE + 'org.bigsurf.Accel\t(0.1.0)\t3C4D\n'
        fake = FakeSurface(self, manifest['files'], csr='%7f%02%00%00')
        original_run = fake.run
        def run(command, data=None, timeout=300, secret=False):
            if 'kmutil load -p' in command:
                fake.calls.append((command, secret)); fake.mutations.append(command)
                fake.aux = accel_ids
                return XE['Result'](0, b'')
            return original_run(command, data=data, timeout=timeout, secret=secret)
        fake.run = run
        fake.bundle = lambda: (''.join(f'{v}  ./{k}\n' for k, v in sorted(
            dict(manifest['files'], **{'Contents/_CodeSignature/CodeResources': 'ef' * 32}).items())) +
            'owner root:wheel 755\n') if fake.installed else aux.ABSENT + '\n'
        fake.static[aux.RECORD['bundle']] = fake.bundle
        fake.static[aux.RECORD['extensions']] = lambda: ('BigSurfAccel.kext\n' if fake.installed else '')
        for action in ('install', 'status', 'uninstall'):
            with contextlib.redirect_stdout(io.StringIO()):
                code = aux.operate(action, self.kit, self.root / action, fake, stamp='20261106T120000')
            record = json.loads((self.root / action / 'record.json').read_text())
            self.assertEqual(code, 0, record)
            self.assertEqual(record['state'], {'install': 'aux-rebuilt', 'status': 'recorded', 'uninstall': 'removed'}[action])
        self.assertIn('com.highpoint-tech.kext.HighPointRR', fake.aux)
        self.assertFalse(any('clear-staging' in c for c in fake.mutations))
        self.assertTrue(any('BigSurfAccel.kext' in c and 'rm -rf' in c for c in fake.mutations))

    def test_prepare_printed_install_command_handles_spaces(self):
        destination = self.root / 'kit with spaces'
        with contextlib.redirect_stdout(io.StringIO()) as out:
            self.assertEqual(aux.main(['--profile', 'accel', 'prepare', '--build', str(self.build),
                                       '--output', str(destination), '--name', 'accel35']), 0)
        command = shlex.split(json.loads(out.getvalue())['install'])
        self.assertEqual(command[:5], ['python3', '-I', 'tools/stage-auxkc.py', '--profile', 'accel'])
        self.assertEqual(command[5:9], ['--lease-holder', 'D', 'install', str(destination)])
        self.assertEqual(aux.verify_kit(destination)[1]['bundle_id'], 'org.bigsurf.Accel')

    def test_lease_defaults_and_override(self):
        with contextlib.redirect_stdout(io.StringIO()) as out:
            self.assertEqual(aux.main(['--profile', 'accel', 'prepare', '--build', str(self.build),
                                       '--output', str(self.kit)]), 0)
        hint = shlex.split(json.loads(out.getvalue())['install'])
        if '--lease-holder' in hint:
            self.assertEqual(hint[hint.index('--lease-holder') + 1], 'D')
        display_validation = validation(self.root / 'display')
        aux.select_profile('display')
        display_kit = self.root / 'display-kit'
        aux.prepare(display_validation, display_kit)
        for profile, kit, extra, expected in (('accel', self.kit, [], 'D'),
                                               ('accel', self.kit, ['--lease-holder', 'X'], 'X'),
                                               ('display', display_kit, [], 'C')):
            with self.subTest(profile=profile, extra=extra), \
                 mock.patch.object(aux, 'lib', return_value={'make_transport': lambda *a: object()}), \
                 mock.patch.object(aux, 'operate', return_value=0) as operate:
                self.assertEqual(aux.main(['--profile', profile, *extra, 'status', str(kit),
                                           '--output', str(self.root / 'evidence')]), 0)
                self.assertEqual(operate.call_args.args[4], expected)

    def test_pending_staged_removal_and_verification(self):
        manifest = aux.prepare_accel(self.build, self.kit)
        for scenario in ('removed', 'persists', 'uncheckable', 'reappears'):
            with self.subTest(scenario=scenario):
                fake = FakeSurface(self, manifest['files'], staged=True, installed=True,
                                   aux_ids=INSPECT_BEFORE + 'org.bigsurf.Accel\t(0.1.0)\t3C4D\n')
                fake.staged_removal_fails = scenario == 'persists'
                fake.staged_check_fails = scenario == 'uncheckable'
                fake.staged_reappears = scenario == 'reappears'
                fake.static[aux.RECORD['bundle']] = lambda: aux.ABSENT if not fake.installed else (
                    ''.join(f'{v}  ./{k}\n' for k, v in sorted(manifest['files'].items())) + 'owner root:wheel 755\n')
                other_before = set(fake.other_staged)
                with contextlib.redirect_stdout(io.StringIO()):
                    code = aux.operate('uninstall', self.kit, self.root / scenario, fake, stamp='20261106T120000')
                record = json.loads((self.root / scenario / 'record.json').read_text())
                self.assertEqual(code, 0 if scenario == 'removed' else 1, record)
                self.assertEqual(record['state'], 'removed' if scenario == 'removed' else 'failed')
                self.assertEqual(fake.other_staged, other_before)
                self.assertEqual(fake.staged_checks, 2 if scenario in ('removed', 'reappears') else 1)
                rebuilt = any('kmutil create -n aux' in c for c in fake.mutations)
                self.assertEqual(rebuilt, scenario in ('removed', 'reappears'))
                if scenario == 'removed': self.assertFalse(fake.staged)
                if scenario in ('persists', 'reappears'): self.assertTrue(fake.staged)

    def test_profile_commands_and_display_restoration(self):
        aux.prepare_accel(self.build, self.kit)
        for action in ('install', 'status', 'uninstall'):
            with self.subTest(action=action), contextlib.redirect_stdout(io.StringIO()) as out:
                self.assertEqual(aux.main(['--profile', 'accel', action, str(self.kit), '--dry-run']), 0)
            steps = json.loads(out.getvalue())['steps']
            commands = [s['command'] for s in steps]
            self.assertTrue(any('BigSurfAccel' in c or 'org.bigsurf.Accel' in c for c in commands))
            self.assertFalse(any('BigSurfDisplay.kext' in c or 'org.bigsurf.Display' in c for c in commands))
            if action == 'uninstall':
                self.assertFalse(any('clear-staging' in c for c in commands))
                self.assertTrue(any('BigSurfAccel.kext' in c and 'rm -rf' in c for c in commands))
                labels = [s['label'] for s in steps]
                self.assertLess(labels.index('remove'), labels.index('verify-staged-removed'))
                self.assertLess(labels.index('verify-staged-removed'), labels.index('rebuild'))
                self.assertGreater(labels.index('verify-staged-final'), labels.index('replace (only when the new KC lacks ours and keeps the rest; else discard)'))
                for label in ('verify-staged-removed', 'verify-staged-final'):
                    row = next(s for s in steps if s['label'] == label)
                    self.assertTrue(row['sudo'])
                    self.assertIn(aux.STAGED, row['command'])
        aux.select_profile('display')
        self.assertEqual(aux.TARGET, '/Library/Extensions/BigSurfDisplay.kext')
        self.assertIn('clear-staging', aux.UNINSTALL['remove'][0])
        self.assertIn('org.bigsurf.Display', aux.POLICY)


class AudioProfileTests(unittest.TestCase):
    """Audio A4 (#857): the audio profile takes only a tools/build-audio.py --variant auxkc build whose build.json
    matches the bundle and the source tree, and installs in the everyday boot (bigsurf-display=2, BigSurfXe open)
    like the other profiles."""
    LIBS = {'com.apple.iokit.IOPCIFamily': '2.9', 'com.apple.iokit.IOAudioFamily': '1.0.0'}

    def setUp(self):
        aux.select_profile('audio')
        self.addCleanup(aux.select_profile, 'display')
        self.tmp = tempfile.TemporaryDirectory()
        self.addCleanup(self.tmp.cleanup)
        self.root = Path(self.tmp.name)
        self.build = self.root / 'build'
        contents = self.build / 'BigSurfAudio.kext/Contents'
        (contents / 'MacOS').mkdir(parents=True)
        self.info = {'CFBundleIdentifier': 'org.bigsurf.Audio', 'CFBundleExecutable': 'BigSurfAudio',
                     'OSBundleLibraries': dict(self.LIBS)}
        (contents / 'Info.plist').write_bytes(plistlib.dumps(self.info))
        (contents / 'MacOS/BigSurfAudio').write_bytes(b'candidate')
        source = 'drivers/Audio/Info.plist'
        self.record = {'variant': 'auxkc', 'libraries': dict(self.LIBS),
                       'sources': {source: sha((ROOT / source).read_bytes())}, 'binary_sha256': sha(b'candidate')}
        self.save_record()
        self.kit = self.root / 'kit'

    def save_record(self):
        (self.build / 'build.json').write_text(json.dumps(self.record))

    def test_prepare_takes_the_auxkc_build(self):
        manifest = aux.prepare_audio(self.build, self.kit)
        self.assertEqual((manifest['profile'], manifest['bundle_id'], manifest['bundle']),
                         ('audio', 'org.bigsurf.Audio', 'BigSurfAudio.kext'))
        self.assertEqual(aux.verify_kit(self.kit)[1]['binary_sha256'], sha(b'candidate'))
        check_authorization_option(self, 'audio', self.kit, manifest['files'], self.root)

    def test_prepare_refuses_the_esp_variant_and_stale_records(self):
        for kind in ('esp', 'no-ioaudio', 'source', 'binary', 'libraries'):
            with self.subTest(kind=kind):
                original = json.loads(json.dumps(self.record))
                if kind == 'esp': self.record['variant'] = 'esp'
                if kind == 'no-ioaudio': self.record['libraries'].pop('com.apple.iokit.IOAudioFamily')
                if kind == 'source': self.record['sources']['drivers/Audio/Info.plist'] = '0' * 64
                if kind == 'binary': self.record['binary_sha256'] = '0' * 64
                if kind == 'libraries': self.record['libraries']['com.apple.iokit.IOGraphicsFamily'] = '1.0'
                self.save_record()
                with self.assertRaises(aux.AuxError): aux.prepare_audio(self.build, self.root / kind)
                self.assertFalse((self.root / kind).exists())
                self.record = original
        self.save_record()

    def audio_surface(self, manifest, **kwargs):
        ours = INSPECT_BEFORE + 'org.bigsurf.Audio\t(1.0.0)\t3C4D\n'
        fake = FakeSurface(self, manifest['files'], csr='%7f%02%00%00',
                           boot='keepsyms=1 bigsurf-display=2 bigsurfaudio=4', **kwargs)
        original_run = fake.run
        def run(command, data=None, timeout=300, secret=False):
            if 'kmutil load' in command:
                fake.calls.append((command, secret)); fake.mutations.append(command)
                fake.aux = ours
                return XE['Result'](0, b'')
            return original_run(command, data=data, timeout=timeout, secret=secret)
        fake.run = run
        fake.static[aux.RECORD['bundle']] = lambda: (''.join(f'{v}  ./{k}\n' for k, v in sorted(
            dict(manifest['files'], **{'Contents/_CodeSignature/CodeResources': 'ef' * 32}).items())) +
            'owner root:wheel 755\n') if fake.installed else aux.ABSENT + '\n'
        fake.static[aux.RECORD['extensions']] = lambda: ('BigSurfAudio.kext\n' if fake.installed else '')
        return fake

    def test_install_in_a_display_armed_boot_status_and_uninstall(self):
        manifest = aux.prepare_audio(self.build, self.kit)
        fake = self.audio_surface(manifest)
        for action in ('install', 'status', 'uninstall'):
            with contextlib.redirect_stdout(io.StringIO()):
                code = aux.operate(action, self.kit, self.root / action, fake, stamp='20261120T120000')
            record = json.loads((self.root / action / 'record.json').read_text())
            self.assertEqual(code, 0, record)
            self.assertEqual(record['state'], {'install': 'aux-rebuilt', 'status': 'recorded', 'uninstall': 'removed'}[action])
        self.assertTrue(any('BigSurfAudio.kext' in c and 'rm -rf' in c for c in fake.mutations))

    def test_audio_install_with_xe_open_retains_migration_and_pending_checks(self):
        manifest = aux.prepare_audio(self.build, self.kit)
        xe = plistlib.dumps([{'BigSurfXeState': 'open'}])
        for label, loaded_in_aux, staged, expected in (
                ('normal', True, False, 0),
                ('old-esp-copy', False, False, 3),
                ('already-staged', True, True, 3)):
            with self.subTest(case=label):
                fake = self.audio_surface(manifest, xe=xe, installed=loaded_in_aux, staged=staged)
                fake.static['kmutil showloaded --list-only'] = lambda: 'org.bigsurf.Audio (1.0.0)\n'
                if loaded_in_aux:
                    fake.static[aux.RECORD['aux-loaded']] = lambda: 'org.bigsurf.Audio (1.0.0)\n'
                with contextlib.redirect_stdout(io.StringIO()):
                    code = aux.operate('install', self.kit, self.root / label, fake,
                                       stamp='20261120T120000', no_authorization=True)
                self.assertEqual(code, expected)
                self.assertEqual(any('kmutil load' in cmd for cmd in fake.mutations), expected == 0)
                if expected:
                    self.assertEqual(fake.mutations, [])
        fake = self.audio_surface(manifest, xe=xe, ps='/usr/sbin/dtrace -q\n')
        with contextlib.redirect_stdout(io.StringIO()):
            self.assertEqual(aux.operate('install', self.kit, self.root / 'measurement', fake), 3)
        self.assertFalse(any('kmutil' in cmd for cmd, _ in fake.calls))


if __name__ == '__main__':
    unittest.main()
