"""tools/provision.py against a fake Surface: dependency order, resume after a failed step, a read-back that does not
match after applying, and {user}/{home} substitution. No ssh, nothing from refs/."""

import hashlib
import importlib.util
import contextlib
import copy
import io
import os
import shutil
import plistlib
import subprocess
import json
from pathlib import Path
import re
import shlex
import tarfile
import tempfile
import unittest
from unittest import mock

ROOT = Path(__file__).resolve().parents[2]
spec = importlib.util.spec_from_file_location('provision', ROOT / 'tools/provision.py')
P = importlib.util.module_from_spec(spec)
spec.loader.exec_module(P)


def sha(data):
    return hashlib.sha256(data).hexdigest()


class FakeSurface:
    """Answers the commands provision.py sends: files by path and hash, launchd jobs, boot-args, the lease and the
    boot session. install(1) and the local tools change that state the way the real ones do."""

    def __init__(self, user='newowner', uid='501'):
        self.target = f'{user}@surface-macos-lan'
        self.user, self.uid = user, uid
        self.files, self.jobs, self.uploads = {}, set(), {}
        self.boot_args, self.boot, self.lease = '', 'BOOT-1', None
        self.fail_install = set()     # dest paths whose install(1) fails once (disk full, permission)
        self.corrupt = set()          # dest paths install(1) writes with other bytes (a stale or wrong kit)
        self.commands = []
        self.console = '501'          # owner of /dev/console: 0 while nobody is logged in
        self.gui_jobs = set()
        self.aced_down = False        # aced exits at start (a broken build): launchd has the job, nobody answers
        self.bad_seal = set()         # app bundles whose codesign --verify --deep fails in place
        self.bundle_ids = {}          # app path -> CFBundleIdentifier of a bundle already there
        self.cdhashes = {}            # app path -> CDHash codesign -dvvv reports in place
        self.blobs, self.data, self.owners, self.dirs = {}, {}, {}, set()   # staged bytes, file bytes, owner:group
        self.showloaded = ''          # kmutil showloaded --list-only output (no BigSurf kext by default)
        self.aux_kc = ''              # kmutil inspect output of the AuxKC (the bundle ids it holds)
        self.schedd_down = False      # bigsurf-schedd exits at start: launchd has the job, it never runs or listens
        self.sched_guard = 'clean:0'  # nvram bigsurf-sched-guard (None: no record, a fresh NVRAM)
        self.sched_kext_guard = 'guard=may-arm at-boot=clean:0 now=routed:0'   # kern.bigsurf_sched.guard (None: no kext)
        self.pmset = {'SleepDisabled': '1', 'hibernatemode': '0', 'sleep': '0'}   # pmset -g, as provisioned
        self.swu = {}                 # com.apple.SoftwareUpdate keys (a fresh install: AutomaticallyInstall unset)
        self.swu_schedule = 'on'

    def remote(self, command, sudo=False, data=None, timeout=0):
        self.commands.append(command)
        if command.startswith('id -un'):
            return 0, f'{self.user}\n{self.uid}\n/Users/{self.user}\n26.7.1\n%7f%02%00%00\n{self.boot}\n'
        if command == 'true':
            return 0, ''
        if command.startswith('cat ' + P.LEASE):
            return 0, json.dumps({'holder': self.lease}) if self.lease else ''
        if command.startswith('shasum -a 256 -- '):
            paths = shlex.split(command[len('shasum -a 256 -- '):command.index(' 2>/dev/null')])
            return 0, ''.join(f'{self.files[p]}  {p}\n' for p in paths if p in self.files)
        if command.startswith('umask 022; rm -rf '):
            stage = shlex.split(command)[4]
            with tarfile.open(fileobj=io.BytesIO(data)) as t:
                for m in t.getmembers():
                    if m.isfile():
                        self.blobs[f'{stage}/{m.name}'] = self.data[f'{stage}/{m.name}'] = t.extractfile(m).read()
                        self.files[f'{stage}/{m.name}'] = sha(self.blobs[f'{stage}/{m.name}'])
            return 0, ''
        if "| grep -q 'state = running' && test -S " in command:   # sched read-back: running, socket, CLI status
            running = P.SCHED_LABEL in self.jobs and not self.schedd_down and f'{P.SCHED_DIR}/bigsurf-sched' in self.files
            return (0, f'bigsurf-schedd stage 3\nrules: {P.SCHED_DIR}/rules.json (0 app rules)\nmode: performance (auto; '
                       'auto performance)\npower engine: wrote performance (accepted; boot mode performance)\n'
                       'kext: mode=on policy=daemon acting=no\n') if running else (1, '')
        if command.startswith('launchctl print system/'):
            return (0 if shlex.split(command)[2].split('/', 1)[1] in self.jobs else 113), ''
        if command.startswith(('set -e; install -d', 'set -e; test -d', 'set -e; launchctl bootout gui/',
                                'set -e; rm -rf /opt/')):
            for app, have in self.bundle_ids.items():   # bundle_guard: another bundle at the path stops it
                m = re.search(r'if \[ -e ' + re.escape(shlex.quote(app)) + r' \].*?"\$_bid" != (\S+) \]; then', command)
                if m and shlex.split(m.group(1))[0] != have:
                    return 3, f'refusing to replace {app}'
            for part in command.split('; '):
                rc = self.part(shlex.split(part))
                if rc:
                    return rc, f'install: {part.split()[-1]}: Permission denied' if part.startswith('install -o') else f'failed: {part}'
            return 0, ''
        if command.startswith('cat '):
            path = shlex.split(command)[1]
            return 0, self.data[path].decode() if path in self.data else ''
        if command.startswith('stat -f %Su:%Sg:%N '):
            paths = shlex.split(command[len('stat -f %Su:%Sg:%N '):command.index(' 2>/dev/null')])
            return 0, ''.join(f'{self.owners.get(p, "root:wheel")}:{p}\n' for p in paths if self.exists(p))
        if re.match(r'^launchctl print gui/\d+ ', command):   # the user's GUI domain exists while logged in
            return (0 if self.console == self.uid else 113), ''
        if command.startswith('launchctl print gui/'):
            return (0 if shlex.split(command)[2].split('/')[-1] in self.gui_jobs else 113), ''
        if command.startswith('u=$(stat -f %u /dev/console'):   # the console user's job is loaded, if there is one
            label = command.split('/$u/')[1].split('"')[0]
            return (0 if self.console == '0' or label in self.gui_jobs else 1), ''
        if command.endswith(' status >/dev/null 2>&1'):   # aced status: the daemon answers once launchd has it
            binary = shlex.split(command)[0]
            return (0 if P.ACE_DAEMON in self.jobs and binary in self.files and not self.aced_down else 1), ''
        if command.startswith('codesign --verify --strict --deep '):
            app = shlex.split(command)[4]
            return (0 if app not in self.bad_seal and any(k.startswith(app + '/') for k in self.files) else 1), ''
        if command.startswith('codesign -dvvv '):
            return 0, f'Identifier=x\nCDHash={self.cdhashes.get(shlex.split(command)[2], "0" * 40)}\n'
        if command.startswith('kmutil showloaded'):
            return 0, self.showloaded
        if command.startswith('kmutil inspect '):
            return 0, self.aux_kc
        if command == f'nvram {P.SCHED_GUARD_VAR} 2>/dev/null':
            return (0, f'{P.SCHED_GUARD_VAR}\t{self.sched_guard}\n') if self.sched_guard is not None else (1, '')
        if command == f'sysctl -n {P.SCHED_GUARD_SYSCTL} 2>/dev/null':
            return (0, self.sched_kext_guard + '\n') if self.sched_kext_guard is not None else (1, '')
        if command == P.sched_guard_arm_script(f'{P.SCHED_DIR}/bigsurf-sched'):   # what the shell line does
            if self.sched_guard is not None:
                return 4, f'{P.SCHED_GUARD_VAR} has a record: left alone\n'
            self.sched_guard = 'clean:0'
            return 0, ''
        if command.startswith('nvram boot-args'):
            return 0, f'boot-args\t{self.boot_args}\n'
        if command.startswith('sysctl -n kern.bootsessionuuid'):
            return 0, self.boot + '\n'
        if command == 'pmset -g':
            return 0, 'System-wide power settings:\n' + ''.join(f' {k}\t\t{v}\n' for k, v in self.pmset.items())
        if command.startswith('pmset -a '):
            words = command.split()[2:]
            self.pmset.update((('SleepDisabled' if k == 'disablesleep' else k), v) for k, v in zip(words[::2], words[1::2]))
            return 0, ''
        words = shlex.split(command)
        if words and Path(words[0]).name == 'bigsurf-bluetooth-install':
            bridge = words[1]
            helper = str(Path(bridge).with_name('bigsurf-flex-connect'))
            if bridge not in self.files or helper not in self.files:
                return 2, 'bridge and sibling helper are required\n'
            stage = str(Path(words[0]).parent.parent)
            installed = {
                f'{P.BT_BIN}/bigsurf-btusb': bridge,
                f'{P.BT_BIN}/bigsurf-flex-connect': helper,
                f'{P.BT_BIN}/bigsurf-btusb-launch': f'{stage}/install/bigsurf-btusb-launch',
                '/Library/LaunchDaemons/org.bigsurf.bluetooth.plist':
                    f'{stage}/install/org.bigsurf.bluetooth.plist',
            }
            for dest, src in installed.items():
                self.files[dest] = self.files[src]
                if src in self.data:
                    self.data[dest] = self.data[src]
            self.jobs.add('org.bigsurf.bluetooth')
            return 0, ''
        if command == f'defaults read {P.SWU_PREF} {P.SWU_KEY} 2>/dev/null':
            return (0, self.swu[P.SWU_KEY] + '\n') if P.SWU_KEY in self.swu else (1, '')
        if command == f'defaults write {P.SWU_PREF} {P.SWU_KEY} -bool false':
            self.swu[P.SWU_KEY] = '0'
            return 0, ''
        if command == '/usr/sbin/softwareupdate --schedule off':
            self.swu_schedule = 'off'
            return 0, 'Automatic check is off\n'
        raise AssertionError(f'unexpected remote command: {command}')

    def exists(self, path):
        return path in self.files or path in self.dirs or any(k.startswith(path + '/') for k in self.files)

    def move(self, src, dest):
        for table in (self.files, self.data, self.owners):
            for k in [k for k in table if k == src or k.startswith(src + '/')]:
                table[dest + k[len(src):]] = table.pop(k)
        self.dirs = {dest + d[len(src):] if d == src or d.startswith(src + '/') else d for d in self.dirs}

    def part(self, words):
        """One simple command of an install script, as sh(1) and the tools would run it here."""
        if words[:1] == ['['] and words[-1] != ']' and '||' in words:   # [ test ] || command
            end = words.index(']')
            test, rest = words[1:end], words[end + 2:]
            neg = test[:1] == ['!']
            test = test[1:] if neg else test
            ok = {'-e': self.exists, '-f': lambda x: x in self.files, '-d': lambda x: x in self.dirs}[test[0]](test[1])
            return 0 if ok != neg else self.part(rest)
        if words[:1] == ['!'] and '||' in words:   # ! launchctl print gui/U || launchctl bootstrap gui/U plist
            rest = words[words.index('||') + 1:]
            return self.part(rest) if self.console == self.uid else 0
        if words[:1] == ['rm'] and words[1] in ('-rf', '-f'):
            for table in (self.files, self.data, self.owners):
                for path in [k for k in table if k == words[2] or k.startswith(words[2] + '/')]:
                    del table[path]
            self.dirs = {d for d in self.dirs if not (d == words[2] or d.startswith(words[2] + '/'))}
        if words[:2] == ['install', '-d']:
            self.dirs.add(words[-1])
            if '-o' in words:
                self.owners[words[-1]] = words[words.index('-o') + 1] + ':staff'
        elif words[:2] == ['install', '-o']:
            src, dest = words[-2], words[-1]
            if dest in self.fail_install:
                self.fail_install.discard(dest)
                return 1
            self.files[dest] = sha(b'other') if dest in self.corrupt else self.files[src]
            if src in self.data:
                self.data[dest] = self.data[src]
            self.owners[dest] = words[2] + ':' + (words[words.index('-g') + 1] if '-g' in words else 'staff')
        if words[:2] == ['tar', '-xof']:   # extract a staged tree, links resolved for shasum
            with tarfile.open(fileobj=io.BytesIO(self.blobs[words[2]])) as t:
                members = {m.name[2:] if m.name.startswith('./') else m.name: m for m in t.getmembers()}
                for name, m in members.items():
                    while m.issym():
                        m = members[str(Path(name).parent / m.linkname)]
                    if m.isfile():
                        body = t.extractfile(m).read()
                        self.files[f'{words[4]}/{name}'], self.data[f'{words[4]}/{name}'] = sha(body), body
                    elif name not in ('', '.'):
                        self.dirs.add(f'{words[4]}/{name}')
        if words[:2] == ['chown', '-R']:
            for k in [k for k in list(self.files) + list(self.dirs) if k == words[3] or k.startswith(words[3] + '/')]:
                self.owners[k] = words[2]
        elif words[:1] == ['chown']:
            self.owners[words[2]] = words[1] + ':staff'
        if words[:1] == ['test'] and words[1].startswith('$(cat '):
            got = self.data.get(words[1][len('$(cat '):-1], b'').decode().strip()
            return 0 if got == words[3] else 1
        if words[:1] == ['test'] and words[1].startswith('$(shasum -a 256 '):
            return 0 if self.files.get(shlex.split(words[1][2:])[3]) == words[3] else 1
        if words[:1] == ['mv']:
            self.move(words[1], words[2])
        if words[:2] == ['launchctl', 'bootout'] and words[2].startswith('gui/'):
            self.gui_jobs.discard(words[2].split('/')[-1])
        if 'bootstrap' in words and words[words.index('bootstrap') + 1].startswith('gui/'):
            if self.console != '0':
                self.gui_jobs.add(Path(words[words.index('bootstrap') + 2]).stem)
        if words[:3] == ['launchctl', 'bootstrap', 'system']:
            self.jobs.add(Path(words[3]).stem)
        return 0

    def local(self, argv, timeout=0):
        argv = [str(a) for a in argv]
        self.commands.append(' '.join(argv[3:]))
        tool, rest = Path(argv[2]).name, argv[3:]
        if tool == 'surface.py' and rest[:2] == ['lease', 'take']:
            self.lease = rest[2]
        elif tool == 'surface.py' and rest[:2] == ['lease', 'release']:
            self.lease = None
        elif tool == 'surface.py' and rest[:2] == ['boot-args', '--exact']:
            assert rest[3:] == ([] if 'bigsurf-display=2' in rest[2].split() else ['--run', '--inert-ok']), rest
            self.boot_args = rest[2]
        elif tool == 'surface.py' and rest == ['reboot']:
            self.boot = 'BOOT-' + str(int(self.boot.split('-')[1]) + 1)
        elif tool == 'surface.py' and rest == ['wait']:
            pass
        else:
            raise AssertionError(f'unexpected local command: {argv}')
        return 0, ''


def file_component(cid, root, name, data, after=('probe',), dest=None):
    src = root / name
    src.write_bytes(data)
    return {'id': cid, 'kind': 'files', 'after': list(after),
            'files': [{'src': name, 'dest': dest or f'/usr/local/libexec/{name}', 'mode': '755', 'sha256': sha(data)}]}


class Base(unittest.TestCase):
    def setUp(self):
        self.tmp = tempfile.TemporaryDirectory()
        self.root = Path(self.tmp.name)
        self.state = self.root / 'state'
        self.out = []

    def tearDown(self):
        self.tmp.cleanup()

    def manifest(self, components):
        path = self.root / 'manifest.json'
        path.write_text(json.dumps({'schema': 1, 'name': 't', 'components': components}))
        return P.load_manifest(path)

    def provision(self, manifest, fake):
        return P.Provision(manifest, fake, self.state, {'user': fake.user}, tool_root=self.root, say=self.out.append)

    def standard(self):
        return [
            {'id': 'probe', 'kind': 'probe', 'after': [], 'csr': '%7f%02%00%00'},
            {'id': 'lease', 'kind': 'lease', 'after': ['probe'], 'holder': 'provision'},
            file_component('a', self.root, 'bin-a', b'A'),
            file_component('b', self.root, 'bin-b', b'B'),
            {'id': 'args', 'kind': 'boot-args', 'after': ['a', 'b'], 'value': 'keepsyms=1'},
            {'id': 'reboot', 'kind': 'reboot', 'after': ['args'], 'if_changed': ['args']},
            file_component('c', self.root, 'bin-c', b'C', after=('reboot',)),
            {'id': 'release', 'kind': 'release', 'after': ['c'], 'holder': 'provision'},
        ]


class OrderTests(Base):
    def test_dependencies_come_first_whatever_the_listed_order(self):
        comps = self.standard()
        shuffled = [comps[6], comps[7], comps[3], comps[5], comps[0], comps[4], comps[2], comps[1]]
        ids = [c['id'] for c in self.manifest(shuffled)['ordered']]
        for c in comps:
            for dep in c['after']:
                self.assertLess(ids.index(dep), ids.index(c['id']), (dep, c['id']))
        self.assertEqual(ids[-1], 'release')
        self.assertLess(ids.index('lease'), ids.index('a'))

    def test_cycle_and_unknown_dependency_are_refused(self):
        comps = self.standard()
        comps[0]['after'] = ['release']
        with self.assertRaisesRegex(P.ProvisionError, 'cycle'):
            self.manifest(comps)
        comps = self.standard()
        comps[5]['if_changed'] = ['nothing']
        with self.assertRaisesRegex(P.ProvisionError, 'unknown component nothing'):
            self.manifest(comps)

    def test_reboot_waits_for_its_steps_and_is_skipped_when_nothing_changed(self):
        fake = FakeSurface()
        self.provision(self.manifest(self.standard()), fake).run()
        self.assertEqual(fake.boot, 'BOOT-2')
        reboot_at = fake.commands.index('reboot')
        self.assertLess(max(i for i, c in enumerate(fake.commands) if c.endswith('/usr/local/libexec/bin-b')), reboot_at)
        self.assertGreater(min(i for i, c in enumerate(fake.commands) if c.endswith('/usr/local/libexec/bin-c')), reboot_at)
        self.assertIsNone(fake.lease)
        # A second provisioning of the same system: everything reads back, nothing is applied, no reboot.
        self.state = self.root / 'state2'
        fake.commands.clear()
        self.provision(self.manifest(self.standard()), fake).run()
        self.assertEqual(fake.boot, 'BOOT-2')
        self.assertFalse([c for c in fake.commands if c.startswith('set -e; install') or c == 'reboot'])


class ResumeTests(Base):
    def test_rerun_resumes_at_the_failed_step(self):
        fake = FakeSurface()
        fake.fail_install.add('/usr/local/libexec/bin-b')
        with self.assertRaisesRegex(P.ProvisionError, 'Permission denied'):
            self.provision(self.manifest(self.standard()), fake).run()
        steps = json.loads((self.state / 'state.json').read_text())['steps']
        self.assertEqual(steps['a']['status'], 'applied')
        self.assertEqual(steps['b']['status'], 'failed')
        self.assertNotIn('c', steps)
        fake.commands.clear()
        self.provision(self.manifest(self.standard()), fake).run()
        self.assertFalse([c for c in fake.commands if '/usr/local/libexec/bin-a' in c])
        self.assertIn('/usr/local/libexec/bin-c', fake.files)
        steps = json.loads((self.state / 'state.json').read_text())['steps']
        self.assertEqual({s['status'] for s in steps.values()}, {'applied'})

    def test_interrupted_reboot_is_not_repeated(self):
        """The run died after the reboot was requested (the ssh link went down with the old boot): the rerun sees a
        new boot session and does not reboot again."""
        fake = FakeSurface()
        prov = self.provision(self.manifest(self.standard()), fake)
        real_local = fake.local

        def dying(argv, timeout=0):
            rc, out = real_local(argv, timeout)
            if Path(str(argv[2])).name == 'surface.py' and list(map(str, argv[3:])) == ['reboot']:
                raise P.ProvisionError('ssh: connection closed')
            return rc, out
        fake.local = dying
        with self.assertRaises(P.ProvisionError):
            prov.run()
        fake.local = real_local
        self.provision(self.manifest(self.standard()), fake).run()
        self.assertEqual(fake.boot, 'BOOT-2')

    def test_changed_manifest_entry_is_redone(self):
        fake = FakeSurface()
        self.provision(self.manifest(self.standard()), fake).run()
        comps = self.standard()
        comps[3] = file_component('b', self.root, 'bin-b', b'B2')
        fake.commands.clear()
        self.provision(self.manifest(comps), fake).run()
        self.assertEqual(fake.files['/usr/local/libexec/bin-b'], sha(b'B2'))
        self.assertFalse([c for c in fake.commands if '/usr/local/libexec/bin-a' in c])


class MismatchTests(Base):
    def test_readback_mismatch_is_reported_and_stops_the_run(self):
        fake = FakeSurface()
        fake.corrupt.add('/usr/local/libexec/bin-a')
        with self.assertRaises(P.Mismatch):
            self.provision(self.manifest(self.standard()), fake).run()
        steps = json.loads((self.state / 'state.json').read_text())['steps']
        self.assertEqual(steps['a']['status'], 'mismatch')
        self.assertIn('/usr/local/libexec/bin-a', steps['a']['detail'])
        self.assertNotIn('b', steps)
        self.assertNotIn('/usr/local/libexec/bin-b', fake.files)
        self.assertTrue(any('READ-BACK MISMATCH' in line for line in self.out))

    def test_changed_local_source_is_refused_before_touching_the_host(self):
        fake = FakeSurface()
        comps = self.standard()
        (self.root / 'bin-a').write_bytes(b'edited after pinning')
        with self.assertRaisesRegex(P.ProvisionError, 'bin-a differs from the manifest'):
            self.provision(self.manifest(comps), fake).run()
        self.assertFalse([c for c in fake.commands if c.startswith('umask 022')])


class UserTests(Base):
    def test_home_placeholder_is_filled_from_the_target(self):
        fake = FakeSurface(user='newowner', uid='502')
        comps = [{'id': 'probe', 'kind': 'probe', 'after': []},
                 file_component('pref', self.root, 'pref.plist', b'P', dest='{home}/Library/Preferences/x.plist')]
        self.provision(self.manifest(comps), fake).run()
        self.assertIn('/Users/newowner/Library/Preferences/x.plist', fake.files)
        self.assertFalse([c for c in fake.commands if '{home}' in c])

    def test_literal_home_in_the_manifest_is_refused(self):
        comps = [{'id': 'probe', 'kind': 'probe', 'after': []},
                 file_component('pref', self.root, 'pref.plist', b'P', dest='/Users/oldname/Library/x.plist')]
        with self.assertRaisesRegex(P.ProvisionError, r'names /Users/oldname; write \{home\}'):
            self.manifest(comps)
        comps[1]['files'][0]['dest'] = '/Users/Shared/bigsurf/x'
        self.manifest(comps)

    def test_target_account_must_match_the_access_file(self):
        fake = FakeSurface(user='oldowner')
        prov = P.Provision(self.manifest([{'id': 'probe', 'kind': 'probe', 'after': []}]), fake, self.state,
                           {'user': 'newowner'}, tool_root=self.root, say=self.out.append)
        with self.assertRaisesRegex(P.ProvisionError, "logs in as 'oldowner'"):
            prov.run()

    def test_shipped_manifest_loads_and_names_no_home(self):
        manifest = P.load_manifest(P.MANIFEST) if P.MANIFEST.exists() else None
        if manifest is None:
            self.skipTest('private manifest not present')
        self.assertFalse(re.search(r'/Users/(?!Shared)', json.dumps(manifest['components'])))
        kinds = [c['kind'] for c in manifest['ordered']]
        self.assertLess(kinds.index('reboot'), kinds.index('auxkc'))
        self.assertEqual(kinds.count('reboot'), 2)


def ace_build(root, name='ace-build-9'):
    """A build-ace.py output directory with its build.json (the files are stand-ins)."""
    files = {'ace/bin/aced': b'aced', 'launchd/org.bigsurf.ace.plist': b'agent',
             'launchd/org.bigsurf.aced.plist': b'daemon', 'ui/BigSurf Ace.app/Contents/Info.plist': b'info',
             'ui/BigSurf Ace.app/Contents/MacOS/BigSurfAce': b'app',
             'ui/BigSurf Ace.app/Contents/PlugIns/BigSurfAceWidgets.appex/Contents/Info.plist': b'winfo',
             'ui/BigSurf Ace.app/Contents/PlugIns/BigSurfAceWidgets.appex/Contents/MacOS/BigSurfAceWidgets': b'wapp'}
    for rel, data in files.items():
        p = root / name / 'package' / rel
        p.parent.mkdir(parents=True, exist_ok=True)
        p.write_bytes(data)
        p.chmod(0o755 if rel.endswith(('aced', 'BigSurfAce', 'BigSurfAceWidgets')) else 0o644)
    (root / name / 'build.json').write_text(json.dumps({'package_files': sorted(files), 'aced': {'cdhash': 'aa'},
                                                        'app': {'cdhash': 'bb'}}))
    return name


class AceTests(Base):
    def components(self):
        return [{'id': 'probe', 'kind': 'probe', 'after': []},
                P.ace_component(ace_build(self.root), root=self.root, after=('probe',))]

    def test_entry_maps_the_package_to_the_installed_layout(self):
        c = P.ace_component(ace_build(self.root), root=self.root)
        dests = {f['src'].split('/package/', 1)[1]: (f['dest'], f['mode']) for f in c['files']}
        self.assertEqual(dests['ace/bin/aced'], ('/Library/Application Support/BigSurf/Ace/bin/aced', '755'))
        self.assertEqual(dests['launchd/org.bigsurf.aced.plist'][0], '/Library/LaunchDaemons/org.bigsurf.aced.plist')
        self.assertEqual(dests['launchd/org.bigsurf.ace.plist'][0], '/Library/LaunchAgents/org.bigsurf.ace.plist')
        self.assertEqual(dests['ui/BigSurf Ace.app/Contents/PlugIns/BigSurfAceWidgets.appex/Contents/MacOS/BigSurfAceWidgets'],
                         ('/Applications/BigSurf Ace.app/Contents/PlugIns/BigSurfAceWidgets.appex/Contents/MacOS/BigSurfAceWidgets', '755'))
        self.assertEqual(c['app'], '/Applications/BigSurf Ace.app')
        lines = P.ace_script(c, lambda i: f'S{i}')
        self.assertNotIn("install -d -o root -g wheel -m 755 /Applications", lines)
        reg = next(line for line in lines if 'pluginkit -a' in line)
        self.assertIn("lsregister -f '/Applications/BigSurf Ace.app'", reg)
        self.assertIn("pluginkit -a '/Applications/BigSurf Ace.app/Contents/PlugIns/BigSurfAceWidgets.appex'", reg)
        build = json.loads((self.root / 'ace-build-9/build.json').read_text())
        build['package_files'].append('extra/thing')
        (self.root / 'ace-build-9/build.json').write_text(json.dumps(build))
        with self.assertRaisesRegex(P.ProvisionError, 'no install location'):
            P.ace_component('ace-build-9', root=self.root)

    def test_install_places_every_file_removes_legacy_app_bootstraps_aced_and_reads_back(self):
        fake = FakeSurface(uid='502')
        stale = '/Library/Application Support/BigSurf/Apps/BigSurf Ace.app/Contents/MacOS/BigSurfAce'
        fake.files[stale] = '0' * 64
        manifest = self.manifest(self.components())
        self.provision(manifest, fake).run()
        self.assertNotIn(stale, fake.files)
        steps = json.loads((self.state / 'state.json').read_text())['steps']
        self.assertEqual(steps['ace']['status'], 'applied')
        self.assertIn('aced status rc 0', steps['ace']['detail'])
        self.assertIn(P.ACE_DAEMON, fake.jobs)
        for f in manifest['components'][1]['files']:
            self.assertEqual(fake.files[f['dest']], f['sha256'])
        (self.state / 'state.json').unlink()
        self.provision(manifest, fake).run()
        self.assertEqual(json.loads((self.state / 'state.json').read_text())['steps']['ace']['status'], 'already')

    def test_daemon_that_does_not_answer_is_a_mismatch(self):
        fake = FakeSurface()
        fake.aced_down = True
        with self.assertRaisesRegex(P.Mismatch, 'aced status rc 1'):
            self.provision(self.manifest(self.components()), fake).run()

    def test_failed_install_stops_and_a_rerun_finishes(self):
        fake = FakeSurface()
        fake.fail_install.add('/Library/Application Support/BigSurf/Ace/bin/aced')
        manifest = self.manifest(self.components())
        with self.assertRaisesRegex(P.ProvisionError, 'install BigSurf Ace failed'):
            self.provision(manifest, fake).run()
        self.provision(manifest, fake).run()
        self.assertEqual(json.loads((self.state / 'state.json').read_text())['steps']['ace']['status'], 'applied')


def agent_sources(root):
    (root / 'build').mkdir(exist_ok=True)
    (root / 'build/bigsurf-touch-keyboard').write_bytes(b'agent binary')
    (root / 'build/bigsurf-touch-keyboard').chmod(0o755)
    plist = root / 'agent.plist'
    plist.write_bytes(plistlib.dumps({'Label': 'org.bigsurf.touch-keyboard', 'ProgramArguments':
                                      ['/Library/Application Support/BigSurf/bin/bigsurf-touch-keyboard']}))
    return 'build/bigsurf-touch-keyboard', 'agent.plist'


def run_wait(first_gone_after):
    """Run provision.gone() against a launchctl that still lists the job for the first N prints."""
    with tempfile.TemporaryDirectory() as d:
        count = Path(d) / 'n'
        count.write_text('0')
        fake = Path(d) / 'launchctl'
        fake.write_text(f'#!/bin/sh\nn=$(($(cat {count}) + 1)); echo $n > {count}\n[ $n -le {first_gone_after} ] && exit 0; exit 113\n')
        fake.chmod(0o755)
        sleep = Path(d) / 'sleep'
        sleep.write_text('#!/bin/sh\nexit 0\n')
        sleep.chmod(0o755)
        r = subprocess.run(['/bin/sh', '-c', P.gone('system', 'x')], env={'PATH': f'{d}:/usr/bin:/bin'})
        return r.returncode, int(count.read_text())


class AgentTests(Base):
    def components(self):
        binary, plist = agent_sources(self.root)
        return [{'id': 'probe', 'kind': 'probe', 'after': []},
                P.agent_component(binary, plist, root=self.root, after=('probe',))]

    def test_entry_installs_under_support_and_library_launchagents(self):
        c = self.components()[1]
        self.assertEqual([(f['dest'], f['mode']) for f in c['files']],
                         [('/Library/Application Support/BigSurf/bin/bigsurf-touch-keyboard', '755'),
                          ('/Library/LaunchAgents/org.bigsurf.touch-keyboard.plist', '644')])

    def test_install_loads_the_job_for_the_console_user_and_reads_it_back(self):
        fake = FakeSurface(uid='502')
        manifest = self.manifest(self.components())
        self.provision(manifest, fake).run()
        steps = json.loads((self.state / 'state.json').read_text())['steps']
        self.assertEqual(steps['touch-keyboard']['status'], 'applied')
        self.assertIn('org.bigsurf.touch-keyboard', fake.gui_jobs)
        for f in manifest['components'][1]['files']:
            self.assertEqual(fake.files[f['dest']], f['sha256'])
        (self.state / 'state.json').unlink()
        self.provision(manifest, fake).run()
        self.assertEqual(json.loads((self.state / 'state.json').read_text())['steps']['touch-keyboard']['status'],
                         'already')

    def test_plan_lists_the_agent_step(self):
        lines = []
        self.assertEqual(P.plan(self.manifest(self.components()), out=lines.append, root=self.root), 0)
        step = next(l for l in lines if 'touch-keyboard' in l)
        self.assertIn('org.bigsurf.touch-keyboard', step)
        self.assertNotIn('SOURCE PROBLEM', step)

    def test_no_console_user_leaves_the_job_to_the_next_login(self):
        fake = FakeSurface()
        fake.console = '0'
        self.provision(self.manifest(self.components()), fake).run()
        self.assertEqual(fake.gui_jobs, set())

    def test_job_not_loaded_for_the_console_user_is_a_mismatch(self):
        fake = FakeSurface()
        manifest = self.manifest(self.components())
        self.provision(manifest, fake).run()
        fake.gui_jobs.clear()
        (self.state / 'state.json').unlink()
        self.provision(manifest, fake).run()   # the read-back fails, apply loads it again
        self.assertIn('org.bigsurf.touch-keyboard', fake.gui_jobs)


class ToolTests(Base):
    APP = '/Library/Application Support/BigSurf/Apps/BigSurfTouchReceiver.app'

    def components(self):
        app = self.root / 'build/BigSurfTouchReceiver.app/Contents'
        (app / 'MacOS').mkdir(parents=True, exist_ok=True)
        (app / 'Info.plist').write_bytes(plistlib.dumps({'CFBundleExecutable': 'bigsurf-touch-receiver',
                                                         'CFBundleIdentifier': 'org.bigsurf.touch-receiver'}))
        (app / 'PkgInfo').write_bytes(b'APPL????')
        (app / 'MacOS/bigsurf-touch-receiver').write_bytes(b'receiver')
        (app / 'MacOS/bigsurf-touch-receiver').chmod(0o755)
        (app / '_CodeSignature').mkdir(exist_ok=True)
        (app / '_CodeSignature/CodeResources').write_bytes(b'seal')
        (self.root / 'build/bigsurf-contact-probe').write_bytes(b'bigsurf-contact-probe')
        return [{'id': 'probe', 'kind': 'probe', 'after': []},
                P.tool_component('build/BigSurfTouchReceiver.app', 'touch-receiver', root=self.root),
                P.tool_component('build/bigsurf-contact-probe', 'contact-probe', root=self.root)]

    def test_entry_installs_one_binary_under_support_bin_with_no_job(self):
        c = self.components()[2]
        self.assertEqual([(f['dest'], f['mode']) for f in c['files']],
                         [('/Library/Application Support/BigSurf/bin/bigsurf-contact-probe', '755')])
        script = '\n'.join(P.tool_script(c, lambda i: f'S{i}'))
        self.assertIn("codesign --verify --strict '/Library/Application Support/BigSurf/bin/bigsurf-contact-probe'",
                      script)
        self.assertNotIn('launchctl', script)

    def test_app_entry_pins_every_bundle_file_and_replaces_the_bare_tool(self):
        c = self.components()[1]
        self.assertEqual((c['app'], c['binary']), (self.APP, self.APP + '/Contents/MacOS/bigsurf-touch-receiver'))
        self.assertEqual(sorted((f['dest'][len(self.APP) + 1:], f['mode']) for f in c['files']),
                         [('Contents/Info.plist', '644'), ('Contents/MacOS/bigsurf-touch-receiver', '755'),
                          ('Contents/PkgInfo', '644'), ('Contents/_CodeSignature/CodeResources', '644')])
        script = P.tool_script(c, lambda i: f'S{i}')
        removed = script.index(f"rm -rf '{self.APP}'")
        self.assertLess(removed, min(i for i, line in enumerate(script) if line.startswith('install -o')))
        self.assertIn("rm -f '/Library/Application Support/BigSurf/bin/bigsurf-touch-receiver'", script)
        self.assertEqual(script[-1], f"codesign --verify --strict --deep '{self.APP}'")
        self.assertNotIn('launchctl', '\n'.join(script))

    def test_install_reads_back_and_a_rerun_finds_it_in_place(self):
        fake = FakeSurface()
        fake.files['/Library/Application Support/BigSurf/bin/bigsurf-touch-receiver'] = 'old bare tool'
        manifest = self.manifest(self.components())
        self.provision(manifest, fake).run()
        steps = json.loads((self.state / 'state.json').read_text())['steps']
        self.assertEqual((steps['touch-receiver']['status'], steps['contact-probe']['status']), ('applied', 'applied'))
        for c in manifest['components'][1:]:
            for f in c['files']:
                self.assertEqual(fake.files[f['dest']], f['sha256'])
        self.assertNotIn('/Library/Application Support/BigSurf/bin/bigsurf-touch-receiver', fake.files)
        self.assertEqual(fake.gui_jobs, set())
        (self.state / 'state.json').unlink()
        self.provision(manifest, fake).run()
        steps = json.loads((self.state / 'state.json').read_text())['steps']
        self.assertEqual((steps['touch-receiver']['status'], steps['contact-probe']['status']), ('already', 'already'))

    def test_wrong_bytes_after_install_stop_the_run(self):
        fake = FakeSurface()
        fake.corrupt.add(self.APP + '/Contents/MacOS/bigsurf-touch-receiver')
        with self.assertRaises(P.ProvisionError):
            self.provision(self.manifest(self.components()), fake).run()
        self.assertNotIn('/Library/Application Support/BigSurf/bin/bigsurf-contact-probe', fake.files)

    def test_a_broken_seal_in_place_stops_the_run(self):
        fake = FakeSurface()
        fake.bad_seal.add(self.APP)
        with self.assertRaises(P.ProvisionError):
            self.provision(self.manifest(self.components()), fake).run()

    def test_a_file_added_to_the_built_bundle_is_a_source_problem(self):
        manifest = self.manifest(self.components())
        (self.root / 'build/BigSurfTouchReceiver.app/Contents/Resources').mkdir()
        (self.root / 'build/BigSurfTouchReceiver.app/Contents/Resources/extra').write_bytes(b'x')
        lines = []
        P.plan(manifest, out=lines.append, root=self.root)
        self.assertIn('SOURCE PROBLEM', next(l for l in lines if 'touch-receiver' in l))

    def test_changed_build_is_a_source_problem_in_the_plan(self):
        manifest = self.manifest(self.components())
        (self.root / 'build/bigsurf-contact-probe').write_bytes(b'rebuilt')
        lines = []
        P.plan(manifest, out=lines.append, root=self.root)
        self.assertIn('SOURCE PROBLEM', next(l for l in lines if 'contact-probe' in l))
        self.assertNotIn('SOURCE PROBLEM', next(l for l in lines if 'touch-receiver' in l))


class AppsDirTests(Base):
    """A tool bundle in /Applications (the Chrome GPU launcher, #691): allowed directories only, never removing a
    bundle another installer put at that path, read back by hashes, seal and the build's CDHash."""
    APP = '/Applications/Chrome (BigSurf GPU).app'
    BID = 'org.bigsurf.chrome-gpu-launcher'
    CDHASH = 'c3d3f3c1ca0084e22cb3aafea2377246064836e2'

    def build(self, identifier=BID, cdhash=CDHASH, exe_sha=None):
        out = self.root / 'build/chrome-gpu-launcher/001'
        app = out / 'Chrome (BigSurf GPU).app/Contents'
        (app / 'MacOS').mkdir(parents=True, exist_ok=True)
        (app / 'Info.plist').write_bytes(plistlib.dumps({'CFBundleExecutable': 'ChromeGPULauncher',
                                                         'CFBundleIdentifier': self.BID}))
        (app / 'MacOS/ChromeGPULauncher').write_bytes(b'launcher')
        (app / 'MacOS/ChromeGPULauncher').chmod(0o755)
        (out / 'build.json').write_text(json.dumps({'identifier': identifier, 'cdhash': cdhash,
                                                    'executable_sha256': exe_sha or sha(b'launcher')}))
        return 'build/chrome-gpu-launcher/001/Chrome (BigSurf GPU).app'

    def components(self):
        return [{'id': 'probe', 'kind': 'probe', 'after': []},
                P.tool_component(self.build(), 'chrome-gpu-launcher', root=self.root, apps_dir='/Applications')]

    def test_entry_goes_to_applications_with_bundle_id_and_cdhash_and_removes_nothing_else(self):
        c = self.components()[1]
        self.assertEqual((c['app'], c['bundle_id'], c['cdhash'], c.get('replaces')), (self.APP, self.BID, self.CDHASH, None))
        script = P.tool_script(c, lambda i: f'S{i}')
        self.assertFalse([l for l in script if "-m 755 '/Applications'" in l], 'never chowns /Applications')
        self.assertLess(next(i for i, l in enumerate(script) if 'refusing to replace' in l),
                        script.index(f"rm -rf '{self.APP}'"))
        self.assertEqual([l for l in script if l.startswith('rm ')], [f"rm -rf '{self.APP}'"])

    def test_apps_dir_outside_the_allow_list_is_refused(self):
        with self.assertRaisesRegex(P.ProvisionError, 'not one of'):
            P.tool_component(self.build(), 'x', root=self.root, apps_dir='/Users/Shared')
        for change in ({'apps_dir': '/System/Applications'}, {'app': '/Applications/Google Chrome.app'},
                       {'bundle_id': ''}, {'replaces': ['/Applications/Google Chrome.app']}):
            comps = self.components()
            comps[1].update(change)
            with self.assertRaises(P.ProvisionError, msg=str(change)):
                self.manifest(comps)
        comps = self.components()
        comps[1]['files'][0]['dest'] = '/Applications/Google Chrome.app/Contents/Info.plist'
        with self.assertRaisesRegex(P.ProvisionError, 'outside'):
            self.manifest(comps)

    def test_build_json_that_is_not_this_bundle_is_refused(self):
        with self.assertRaisesRegex(P.ProvisionError, 'identifier'):
            P.tool_component(self.build(identifier='com.google.Chrome'), 'x', root=self.root, apps_dir='/Applications')
        with self.assertRaisesRegex(P.ProvisionError, 'executable_sha256'):
            P.tool_component(self.build(exe_sha='0' * 64), 'x', root=self.root, apps_dir='/Applications')

    def test_guard_in_the_shell_keeps_a_bundle_with_another_identifier(self):
        apps = self.root / 'Applications'
        c = {'app': str(apps / 'Chrome (BigSurf GPU).app'), 'bundle_id': self.BID}
        script = lambda: subprocess.run(['/bin/sh', '-c', '; '.join(['set -e', P.bundle_guard(c),
                                                                     f'rm -rf {shlex.quote(c["app"])}'])],
                                        capture_output=True, text=True)
        self.assertEqual(script().returncode, 0, 'nothing there: the install goes on')
        contents = Path(c['app']) / 'Contents'
        contents.mkdir(parents=True)
        for have, rc in (('com.google.Chrome', 3), (None, 3), (self.BID, 0)):
            contents.mkdir(parents=True, exist_ok=True)
            (contents / 'Info.plist').write_bytes(plistlib.dumps({'CFBundleIdentifier': have} if have else {}))
            r = script()
            self.assertEqual(r.returncode, rc, (have, r.stderr))
            self.assertEqual(Path(c['app']).exists(), rc != 0, have)
            if rc:
                self.assertIn('refusing to replace', r.stderr)

    def test_install_reads_back_cdhash_and_stops_on_another_bundle_at_the_path(self):
        fake = FakeSurface()
        fake.cdhashes[self.APP] = self.CDHASH
        manifest = self.manifest(self.components())
        self.provision(manifest, fake).run()
        self.assertEqual(json.loads((self.state / 'state.json').read_text())['steps']['chrome-gpu-launcher']['status'],
                         'applied')
        fake.cdhashes[self.APP] = 'f' * 40   # re-signed in place: the read-back names it
        (self.state / 'state.json').unlink()
        with self.assertRaises(P.Mismatch):
            self.provision(manifest, fake).run()
        other = FakeSurface()
        other.files[self.APP + '/Contents/Info.plist'] = 'someone else'
        other.bundle_ids[self.APP] = 'com.google.Chrome'
        (self.state / 'state.json').unlink()
        with self.assertRaises(P.ProvisionError):
            self.provision(manifest, other).run()
        self.assertEqual({k: v for k, v in other.files.items() if k.startswith('/Applications/')},
                         {self.APP + '/Contents/Info.plist': 'someone else'})


def macho(uuid_hex):
    """A thin x86_64 Mach-O with one LC_UUID load command."""
    import struct
    return (struct.pack('<IiiIIIII', 0xFEEDFACF, 0x01000007, 3, 0xB, 1, 24, 0, 0)
            + struct.pack('<II', 0x1B, 24) + bytes.fromhex(uuid_hex))


def esp_kit(root, kexts, expect):
    """An ESP kit (tools/surface.py layout): kit.json, config.plist Kernel.Add, Kexts/<bundle>."""
    kit = root / 'kit78/kit'
    adds = []
    for bundle, exe, bid, uuid_hex, enabled in kexts:
        contents = kit / 'Kexts' / bundle / 'Contents'
        (contents / 'MacOS').mkdir(parents=True, exist_ok=True)
        (contents / 'Info.plist').write_bytes(plistlib.dumps({'CFBundleIdentifier': bid}))
        (contents / 'MacOS' / exe).write_bytes(macho(uuid_hex))
        adds.append({'BundlePath': bundle, 'ExecutablePath': f'Contents/MacOS/{exe}', 'PlistPath': 'Contents/Info.plist',
                     'Enabled': enabled})
    (kit / 'config.plist').write_bytes(plistlib.dumps({'Kernel': {'Add': adds}}))
    (kit / 'kit.json').write_text(json.dumps({'name': 'kit78', 'expect': expect}))
    return 'kit78/kit'


def sched_build(root, name='sched-9', plist=None):
    """A build-sched.py output directory (the binaries are stand-ins; plist and rules as the build writes them)."""
    d = root / 'build' / name
    d.mkdir(parents=True)
    (d / 'bigsurf-schedd').write_bytes(b'daemon')
    (d / 'bigsurf-sched').write_bytes(b'cli')
    (d / 'build-id.txt').write_text('1bf462a088cc504a\n')
    (d / 'rules.default.json').write_text(json.dumps({'version': 1, 'modes': {}, 'thresholds': {
        'leave_min_us': 2000, 'saver_battery_percent': 20, 'debounce_ms': 5000}, 'apps': []}))
    (d / 'org.bigsurf.schedd.plist').write_bytes(plistlib.dumps(plist or {
        'Label': 'org.bigsurf.schedd', 'ProgramArguments': [f'{P.SCHED_DIR}/bigsurf-schedd'], 'RunAtLoad': True,
        'KeepAlive': True, 'StandardOutPath': '/Library/Logs/bigsurf-schedd.log'}))
    return f'build/{name}'


class SchedTests(Base):
    def components(self, **kw):
        return [{'id': 'probe', 'kind': 'probe', 'after': []},
                P.sched_component(sched_build(self.root), root=self.root, rules_dir='rules', **kw)]

    def test_entry_installs_the_daemon_layout_with_the_battery_saver_threshold_off(self):
        c = self.components()[1]
        self.assertEqual({f['dest']: f['mode'] for f in c['files']}, {
            f'{P.SCHED_DIR}/bigsurf-schedd': '755', f'{P.SCHED_DIR}/bigsurf-sched': '755',
            f'{P.SCHED_DIR}/rules.json': '644', '/Library/LaunchDaemons/org.bigsurf.schedd.plist': '644'})
        rules = json.loads((self.root / 'rules/sched-9-rules.json').read_text())
        self.assertEqual(rules['thresholds'], {'leave_min_us': 2000, 'saver_battery_percent': 0, 'debounce_ms': 5000})
        self.assertEqual((c['build_id'], c['saver_battery_percent']), ('1bf462a088cc504a', 0))
        self.assertEqual(P.sched_component('build/sched-9', root=self.root, rules_dir='r2',
                                           saver_battery_percent=20)['saver_battery_percent'], 20)
        with self.assertRaisesRegex(P.ProvisionError, '0..100'):
            P.sched_component('build/sched-9', root=self.root, rules_dir='r3', saver_battery_percent=101)

    def test_plist_that_starts_another_daemon_or_user_is_refused(self):
        base = {'Label': 'org.bigsurf.schedd', 'ProgramArguments': [f'{P.SCHED_DIR}/bigsurf-schedd'],
                'RunAtLoad': True, 'KeepAlive': True}
        for i, bad in enumerate(({'ProgramArguments': [f'{P.SCHED_DIR}/bigsurf-schedd', '--socket', '/tmp/s']},
                                 {'UserName': 'nobody'}, {'KeepAlive': False}, {'Label': 'org.bigsurf.other'})):
            build = sched_build(self.root, f'sched-bad{i}', plist={**base, **bad})
            with self.assertRaisesRegex(P.ProvisionError, 'not as the installed layout needs'):
                P.sched_component(build, root=self.root, rules_dir='rules')

    def test_entry_with_another_layout_is_refused_by_the_manifest_loader(self):
        comps = self.components()
        comps[1]['files'][2]['dest'] = '/tmp/rules.json'
        with self.assertRaisesRegex(P.ProvisionError, 'a sched entry installs exactly'):
            self.manifest(comps)

    def test_reinstall_stops_the_old_daemon_before_the_files_and_waits_for_the_new_socket(self):
        c = self.components()[1]
        lines = P.sched_script(c, lambda i: f'S{i}')
        text = '\n'.join(lines)
        at = [text.index(x) for x in ('launchctl bootout system/org.bigsurf.schedd',
                                      'launchctl print system/org.bigsurf.schedd', f'rm -f {P.SCHED_SOCKET}',
                                      f'S0 {shlex.quote(P.SCHED_DIR + "/bigsurf-schedd")}',
                                      'launchctl bootstrap system /Library/LaunchDaemons/org.bigsurf.schedd.plist',
                                      f'test -S {P.SCHED_SOCKET} && break')]
        self.assertEqual(at, sorted(at))
        self.assertEqual(sum(l.startswith('install -o root -g wheel') for l in lines), 4)

    def test_install_reads_back_hashes_running_job_socket_and_rules_and_a_rerun_finds_it(self):
        fake = FakeSurface()
        manifest = self.manifest(self.components())
        self.provision(manifest, fake).run()
        step = json.loads((self.state / 'state.json').read_text())['steps']['sched']
        self.assertEqual(step['status'], 'applied')
        self.assertIn('running, socket /var/run/bigsurf-schedd.sock', step['detail'])
        self.assertIn('mode: performance (auto; auto performance)', step['detail'])
        self.assertIn('kext acting=no', step['detail'])
        for f in manifest['components'][1]['files']:
            self.assertEqual(fake.files[f['dest']], f['sha256'])
        (self.state / 'state.json').unlink()
        self.provision(manifest, fake).run()
        self.assertEqual(json.loads((self.state / 'state.json').read_text())['steps']['sched']['status'], 'already')

    def test_daemon_that_never_runs_is_a_mismatch(self):
        fake = FakeSurface()
        fake.schedd_down = True
        with self.assertRaisesRegex(P.Mismatch, 'not running, no socket, status failed or rules not loaded'):
            self.provision(self.manifest(self.components()), fake).run()

    def test_read_back_passes_the_read_only_host_and_a_changed_build_differs(self):
        fake = FakeSurface()
        manifest = self.manifest(self.components())
        self.provision(manifest, fake).run()
        rc = P.Provision(manifest, fake, self.root / 'chk', {'user': fake.user}, tool_root=self.root,
                         say=self.out.append, check_only=True).run()
        self.assertEqual(rc, 0, self.out)
        (self.root / 'build/sched-9/bigsurf-schedd').write_bytes(b'rebuilt')
        rc = P.Provision(manifest, fake, self.root / 'chk', {'user': fake.user}, tool_root=self.root,
                         say=self.out.append, check_only=True).run()
        self.assertEqual(rc, 1)
        self.assertTrue(any('source: build/sched-9/bigsurf-schedd differs from the manifest' in l for l in self.out))


class SchedGuardTests(Base):
    """#894: the sched-guard step arms BigSurfSched's boot guard only when it has no record, and leaves a held,
    tripped, malformed or already-armed record as it is."""

    def components(self):
        if not hasattr(self, 'sched'):
            self.sched = P.sched_component(sched_build(self.root), root=self.root, rules_dir='rules')
        return [{'id': 'probe', 'kind': 'probe', 'after': []}, self.sched,
                {'id': 'sched-guard', 'kind': 'sched-guard', 'after': ['sched']},
                {'id': 'reboot-sched-guard', 'kind': 'reboot', 'after': ['sched-guard'], 'if_changed': ['sched-guard']}]

    def run_with(self, record, kext='guard=absent (bigsurf-sched guard reset writes clean:0)'):
        fake = FakeSurface()
        fake.sched_guard, fake.sched_kext_guard = record, kext
        self.provision(self.manifest(self.components()), fake).run()
        return fake, json.loads((self.state / 'state.json').read_text())['steps']

    def writes(self, fake):
        return [c for c in fake.commands if 'guard reset' in c or f'{P.SCHED_GUARD_VAR}=' in c]

    def test_no_record_is_armed_and_the_next_boot_applies_it(self):
        fake, steps = self.run_with(None)
        self.assertEqual(fake.sched_guard, 'clean:0')
        self.assertEqual(steps['sched-guard']['status'], 'applied')
        self.assertIn('armed; the route installs at the next boot', steps['sched-guard']['detail'])
        self.assertEqual(steps['reboot-sched-guard']['status'], 'applied')
        self.assertEqual(fake.boot, 'BOOT-2')

    def test_held_tripped_and_malformed_records_are_left_alone_and_reported(self):
        for record, kext, words in (
                ('clean:2', 'guard=held at-boot=clean:2 now=clean:2 shutdown-notification=registered', 'held, left alone'),
                ('clean:1', 'guard=stock-this-boot at-boot=routed:0 now=clean:1 shutdown-notification=registered',
                 'caught a routed boot that did not end cleanly'),
                ('routed:x', 'guard=absent (bigsurf-sched guard reset writes clean:0)', 'a record the kext does not write')):
            with self.subTest(record=record):
                shutil.rmtree(self.state, ignore_errors=True)
                fake, steps = self.run_with(record, kext)
                self.assertEqual(fake.sched_guard, record)
                self.assertEqual(self.writes(fake), [])
                self.assertEqual(steps['sched-guard']['status'], 'already')
                self.assertIn(words, steps['sched-guard']['detail'])
                self.assertEqual(steps['reboot-sched-guard']['status'], 'skipped')
                self.assertEqual(fake.boot, 'BOOT-1')

    def test_an_armed_guard_is_unchanged(self):
        fake, steps = self.run_with('routed:0', 'guard=may-arm at-boot=clean:0 now=routed:0 shutdown-notification=registered')
        self.assertEqual((fake.sched_guard, self.writes(fake)), ('routed:0', []))
        self.assertEqual((steps['sched-guard']['status'], steps['reboot-sched-guard']['status']), ('already', 'skipped'))
        self.assertIn('boot guard armed: this boot routes', steps['sched-guard']['detail'])

    def test_record_parse_follows_guard_hpp(self):
        R = P.sched_guard_record
        self.assertIsNone(R(1, ''))
        self.assertEqual(R(0, f'{P.SCHED_GUARD_VAR}\tclean:0\n'), (False, 0))
        self.assertEqual(R(0, f'{P.SCHED_GUARD_VAR}\trouted:255%00\n'), (True, 255))
        for bad in ('clean:256', 'clean:', 'routed:1234', 'clean:-1', 'held', ''):
            self.assertEqual(R(0, f'{P.SCHED_GUARD_VAR}\t{bad}\n'), 'malformed', bad)

    def shell(self, record, kext):
        """The arm line under /bin/sh with nvram, sysctl and the CLI as doubles; returns (rc, record, calls)."""
        d = Path(tempfile.mkdtemp(prefix='sched-guard-'))
        self.addCleanup(shutil.rmtree, d)
        (d / 'bin').mkdir()
        if record is not None:
            (d / 'var').write_text(record)
        if kext:
            (d / 'kext').write_text('')
        for name, body in (
                ('nvram', f'echo "nvram $*" >> {d}/calls\n'
                          f'case "$1" in {P.SCHED_GUARD_VAR}=*) printf %s "${{1#*=}}" > {d}/var;;\n'
                          f'*) test -f {d}/var || exit 1; printf "%s\\t%s\\n" "$1" "$(cat {d}/var)";; esac'),
                ('sysctl', f'test -f {d}/kext || exit 1; echo guard=absent'),
                ('bigsurf-sched', f'echo "cli $*" >> {d}/calls; printf clean:0 > {d}/var')):
            (d / 'bin' / name).write_text('#!/bin/sh\n' + body + '\n')
            (d / 'bin' / name).chmod(0o755)
        line = P.sched_guard_arm_script(str(d / 'bin/bigsurf-sched'))
        r = subprocess.run(['/bin/sh', '-c', line], env={'PATH': f'{d}/bin:/usr/bin:/bin'}, capture_output=True, text=True)
        calls = (d / 'calls').read_text().splitlines() if (d / 'calls').exists() else []
        return r.returncode, (d / 'var').read_text() if (d / 'var').exists() else None, calls

    def test_arm_line_writes_only_a_missing_record(self):
        rc, var, calls = self.shell(None, kext=True)   # kext loaded: its force-synced write
        self.assertEqual((rc, var, calls[-1]), (0, 'clean:0', 'cli guard reset'))
        rc, var, calls = self.shell(None, kext=False)  # no kext: nvram(8), read by the next boot
        self.assertEqual((rc, var, calls[-1]), (0, 'clean:0', f'nvram {P.SCHED_GUARD_VAR}=clean:0'))
        for record in ('clean:2', 'routed:1', 'junk'):
            rc, var, calls = self.shell(record, kext=True)
            self.assertEqual((rc, var, calls), (4, record, [f'nvram {P.SCHED_GUARD_VAR}']))

    def test_reading_names_the_guard_states_in_plain_words(self):
        W = P.sched_guard_reading
        self.assertEqual(W('guard=may-arm at-boot=clean:0 now=routed:0')[0], True)
        self.assertEqual(W('guard=untouched (boot-arg off) record=clean:0'),
                         (True, 'scheduler off for another reason (boot-arg off); the guard is not involved'))
        for text, words in (('guard=absent (bigsurf-sched guard reset writes clean:0)', 'has no record'),
                            ('guard=held at-boot=clean:2 now=clean:2', 'held'),
                            ('guard=stock-this-boot at-boot=routed:0 now=clean:1', 'the next boot routes again'),
                            (None, 'not loaded')):
            ok, said = W(text)
            self.assertFalse(ok)
            self.assertIn(words, said)


class EspUuidTests(Base):
    """final.esp_uuids: the kexts OpenCore injects from the installed ESP kit, read back in kmutil showloaded."""
    SCHED = 'FEC6CEAB850537D49DDE7C7AD1FCAEBC'
    POWER = '9839713744DC343898E5CBBAD9C3226D'
    OLD = '0123456789ABCDEF0123456789ABCDEF'

    def kit(self, sched=SCHED):
        return esp_kit(self.root, [('BigSurfSched-011.kext', 'BigSurfSched', 'org.bigsurf.BigSurfSched', sched, True),
                                   ('BigSurfPower-016.kext', 'BigSurfPower', 'org.bigsurf.BigSurfPower', self.POWER, True),
                                   ('BigSurfPower-008.kext', 'BigSurfPower', 'org.bigsurf.BigSurfPower', self.OLD, False)],
                       ['BigSurfSched UUID FEC6CEAB', 'BigSurfPower UUID 98397137', 'with bind=on: binds clear'])

    @staticmethod
    def line(bid, uuid):
        return f'   61    0 0xffffff80041f8000 0x42000    0x42000    {bid} (0.1.0) {uuid} <56 9 7 6 3 1>\n'

    def test_map_holds_every_enabled_kext_of_the_kit_and_agrees_with_kit_json(self):
        self.assertEqual(P.esp_uuids(self.kit(), self.root),
                         {'org.bigsurf.BigSurfPower': '98397137-44DC-3438-98E5-CBBAD9C3226D',
                          'org.bigsurf.BigSurfSched': 'FEC6CEAB-8505-37D4-9DDE-7C7AD1FCAEBC'})
        with self.assertRaisesRegex(P.ProvisionError, 'expects BigSurfSched UUID FEC6CEAB'):
            P.esp_uuids(self.kit(sched=self.OLD), self.root)

    def final(self, kit):
        return [{'id': 'probe', 'kind': 'probe', 'after': []},
                {'id': 'final', 'kind': 'final', 'after': ['probe'], 'esp_kit': kit,
                 'esp_uuids': P.esp_uuids(kit, self.root)}]

    def test_final_fails_naming_the_kext_loaded_with_another_uuid_or_absent(self):
        manifest = self.manifest(self.final(self.kit()))
        fake = FakeSurface()
        fake.showloaded = (self.line('org.bigsurf.BigSurfSched', 'FEC6CEAB-8505-37D4-9DDE-7C7AD1FCAEBC')
                           + self.line('org.bigsurf.BigSurfPower', '98397137-44DC-3438-98E5-CBBAD9C3226D'))
        self.provision(manifest, fake).run()
        fake.showloaded = (self.line('org.bigsurf.BigSurfSched', '01234567-89AB-CDEF-0123-456789ABCDEF')
                           + self.line('org.bigsurf.BigSurfPowerX', '98397137-44DC-3438-98E5-CBBAD9C3226D'))
        (self.state / 'state.json').unlink()
        with self.assertRaises(P.Mismatch) as e:
            self.provision(manifest, fake).run()
        self.assertIn('ESP kext org.bigsurf.BigSurfSched loaded as', str(e.exception))
        self.assertIn('ESP kext org.bigsurf.BigSurfPower loaded as absent', str(e.exception))

    def test_a_kit_rebuilt_since_the_map_was_filled_is_a_source_problem(self):
        comps = self.final(self.kit())
        self.kit(sched=self.OLD)   # the kit directory now injects another BigSurfSched (kit.json not updated)
        self.assertTrue(any('expects BigSurfSched' in p for p in P.local_checks(comps[1], self.root)))
        (self.root / comps[1]['esp_kit'] / 'kit.json').write_text(json.dumps({'expect': []}))
        self.assertEqual(P.local_checks(comps[1], self.root),
                         ['kit78/kit injects org.bigsurf.BigSurfSched 01234567-89AB-CDEF-0123-456789ABCDEF, '
                          'esp_uuids says FEC6CEAB-8505-37D4-9DDE-7C7AD1FCAEBC'])


class TypeCoverDeviceTests(Base):
    BID = 'org.bigsurf.TypeCoverHID'
    UUID = '9610134C-71EE-3AAC-BFC1-FE21428D4700'

    def setUp(self):
        super().setUp()

        class Surface(FakeSurface):
            def remote(host, command, sudo=False, data=None, timeout=0):
                if command.startswith('ioreg '):
                    host.commands.append(command)
                    cls = shlex.split(command)[4]
                    if cls == self.query_error:
                        return 1, ''
                    services = self.services[cls]
                    if isinstance(services, str):
                        return 0, services
                    # Actual ioreg -a no-match behavior: success with no output.
                    return 0, plistlib.dumps(services).decode() if services else ''
                return super().remote(command, sudo=sudo, data=data, timeout=timeout)

        self.fake = Surface()
        self.hub = {'TypeCoverKIPQueryStatus': 0, 'TypeCoverConnected': False,
                    'TypeCoverKIPLastState': 0, 'TypeCoverHIDPublished': False}
        self.services = {'SurfaceSerialHubDriver': [self.hub], 'SurfaceHIDNub': [],
                         'VoodooI2CMultitouchInterface': [], 'IOHIDInterface': []}
        self.query_error = None
        kit = esp_kit(self.root, [('TypeCoverHID.kext', 'TypeCoverHID', self.BID,
                                  self.UUID.replace('-', ''), True)], [])
        self.man = self.manifest([
            {'id': 'probe', 'kind': 'probe', 'after': []},
            {'id': 'final', 'kind': 'final', 'after': ['probe'],
             'esp_kit': kit, 'esp_uuids': P.esp_uuids(kit, self.root)}])

    def check(self):
        return P.Provision(self.man, self.fake, self.state, {'user': self.fake.user},
                           tool_root=self.root, say=self.out.append, check_only=True).run()

    def test_loaded_uuid_is_always_checked_without_device_queries(self):
        for uuid, result in [(self.UUID, 0), ('01234567-89AB-CDEF-0123-456789ABCDEF', 1)]:
            with self.subTest(uuid=uuid):
                self.fake.showloaded = EspUuidTests.line(self.BID, uuid)
                self.assertEqual(self.check(), result, self.out)
                self.assertFalse(any(cmd.startswith('ioreg ') for cmd in self.fake.commands))

    def test_confirmed_disconnected_absence_is_inactive_not_loaded(self):
        # Historical recovered failures do not override the successful current query.
        self.hub['TypeCoverLifecycleCounters'] = {'KIPQueryFailures': 2, 'HIDPublicationFailures': 1}
        self.assertEqual(self.check(), 0, self.out)
        self.assertTrue(any('inactive/device absent' in line for line in self.out))
        self.assertFalse(any('everything loaded and running' in line for line in self.out))
        self.assertFalse(self.state.exists())

    def test_connected_missing_or_publication_failure_is_a_mismatch(self):
        for update in [{'TypeCoverConnected': True, 'TypeCoverKIPLastState': 1},
                       {'TypeCoverHIDPublished': True}]:
            with self.subTest(update=update):
                old = self.hub.copy()
                self.hub.update(update)
                self.assertEqual(self.check(), 1, self.out)
                self.hub.clear()
                self.hub.update(old)

    def test_never_published_disconnected_hub_has_no_hid_published_property(self):
        del self.hub['TypeCoverHIDPublished']
        self.assertEqual(self.check(), 0, self.out)
        for update in [{'TypeCoverConnected': True, 'TypeCoverKIPLastState': 1},
                       {'TypeCoverKIPQueryStatus': 0xe00002bc},
                       {'TypeCoverHIDPublished': 'unknown'}]:
            with self.subTest(update=update):
                old = self.hub.copy()
                self.hub.update(update)
                self.assertEqual(self.check(), 1, self.out)
                self.hub.clear()
                self.hub.update(old)
        self.services['SurfaceHIDNub'] = [{}]
        self.assertEqual(self.check(), 1, self.out)
        self.services['SurfaceHIDNub'] = []
        self.fake.showloaded = EspUuidTests.line(self.BID, '01234567-89AB-CDEF-0123-456789ABCDEF')
        self.assertEqual(self.check(), 1, self.out)

    def test_unknown_missing_or_failed_current_query_does_not_excuse_absence(self):
        for key in ('TypeCoverKIPQueryStatus', 'TypeCoverConnected', 'TypeCoverKIPLastState'):
            with self.subTest(missing=key):
                value = self.hub.pop(key)
                self.assertEqual(self.check(), 1, self.out)
                self.hub[key] = value
        self.hub['TypeCoverKIPQueryStatus'] = 0xe00002bc
        self.assertEqual(self.check(), 1, self.out)
        self.hub['TypeCoverKIPQueryStatus'] = 0
        self.services['SurfaceSerialHubDriver'] = []
        self.assertEqual(self.check(), 1, self.out)
        self.services['SurfaceSerialHubDriver'] = [self.hub]
        self.query_error = 'SurfaceSerialHubDriver'
        self.assertEqual(self.check(), 1, self.out)

    def test_provider_absence_requires_a_successful_readable_query(self):
        self.services['SurfaceHIDNub'] = ' \n'
        self.assertEqual(self.check(), 0, self.out)
        self.query_error = 'SurfaceHIDNub'
        self.assertEqual(self.check(), 1, self.out)
        self.query_error = None
        self.services['SurfaceHIDNub'] = 'ioreg error: invalid data'
        self.assertEqual(self.check(), 1, self.out)
        self.assertTrue(any('TypeCover device state unreadable (SurfaceHIDNub)' in line for line in self.out))

    def test_any_matching_provider_requires_the_kext_even_when_sam_disconnected(self):
        for cls, provider in [
                ('SurfaceHIDNub', {}), ('VoodooI2CMultitouchInterface', {}),
                ('IOHIDInterface', {'Transport': 'Surface Serial Hub',
                                    'DeviceUsagePairs': [{'DeviceUsagePage': 13, 'DeviceUsage': 5}]}),
                ('IOHIDInterface', {'Transport': 'Surface Serial Hub',
                                    'PrimaryUsagePage': 13, 'PrimaryUsage': 5})]:
            with self.subTest(cls=cls, provider=provider):
                self.services[cls] = [provider]
                self.assertEqual(self.check(), 1, self.out)
                self.services[cls] = []

    def test_unrelated_hid_interface_does_not_require_typecover(self):
        self.services['IOHIDInterface'] = [{'Transport': 'USB', 'PrimaryUsagePage': 13, 'PrimaryUsage': 5}]
        self.assertEqual(self.check(), 0, self.out)


def tar_bytes(members):
    """A tar of (name, kind, payload): kind 'f' bytes, 'd' None, 'l' link target."""
    buf = io.BytesIO()
    with tarfile.open(fileobj=buf, mode='w') as t:
        for name, kind, payload in members:
            info = tarfile.TarInfo(name)
            if kind == 'f':
                info.size, info.mode = len(payload), 0o755
                t.addfile(info, io.BytesIO(payload))
            else:
                info.type = tarfile.DIRTYPE if kind == 'd' else tarfile.SYMTYPE
                info.linkname = payload or ''
                info.mode = 0o755
                t.addfile(info)
    return buf.getvalue()


HECATE_MEMBERS = [('./', 'd', None), ('./bin/', 'd', None), ('./etc/', 'd', None), ('./BUILD', 'f', b'hecate-16-002 hecate 946d72be\n'),
                  ('./etc/software.conf', 'f', b'encoder = software\n'), ('./bin/sunshine-0.0.0', 'f', b'host'),
                  ('./bin/sunshine', 'l', 'sunshine-0.0.0')]


def hecate_kit(root, members=HECATE_MEMBERS):
    kit = root / 'build/hecate-16-002/kit'
    kit.mkdir(parents=True, exist_ok=True)
    (kit / 'opt-bigsurf-hecate.tar').write_bytes(tar_bytes(members))
    (kit / 'org.bigsurf.hecate.plist').write_bytes(plistlib.dumps({
        'Label': 'org.bigsurf.hecate', 'ProgramArguments': ['/opt/bigsurf-hecate/bin/sunshine',
                                                            '@HOME@/.config/sunshine/bigsurf-hecate.conf'],
        'StandardOutPath': '/Users/Shared/bigsurf-hecate/stdout.log'}))
    return 'build/hecate-16-002/kit'


class OptTests(Base):
    """kind opt: an /opt tree from a tarball with a per-user LaunchAgent (Hecate #122) or from a build tree (VA)."""
    PREFIX = '/opt/bigsurf-hecate'
    HOME = '/Users/newowner'
    PLIST = HOME + '/Library/LaunchAgents/org.bigsurf.hecate.plist'
    CONF = HOME + '/.config/sunshine/bigsurf-hecate.conf'

    def components(self, enabled=True, **change):
        c = P.hecate_component(hecate_kit(self.root), root=self.root)
        c.update(enabled=enabled, after=['probe'], **change)
        return [{'id': 'probe', 'kind': 'probe', 'after': []}, c]

    def test_entry_pins_tarball_build_and_the_binary_behind_its_link(self):
        c = self.components()[1]
        self.assertEqual((c['build_file'], c['binary_sha256'], c['agent']['dest'], c['config']['from']),
                         ('hecate-16-002 hecate 946d72be', sha(b'host'), '{home}/Library/LaunchAgents/org.bigsurf.hecate.plist',
                          'etc/software.conf'))

    def test_install_swaps_the_tree_and_places_the_user_files_owned_by_the_user(self):
        fake = FakeSurface()
        fake.files[self.PREFIX + '/BUILD'], fake.data[self.PREFIX + '/BUILD'] = sha(b'old'), b'old\n'
        manifest = self.manifest(self.components())
        self.provision(manifest, fake).run()
        self.assertEqual(fake.data[self.PREFIX + '/BUILD'], b'hecate-16-002 hecate 946d72be\n')
        self.assertEqual(fake.data[self.PREFIX + '.old/BUILD'], b'old\n')
        self.assertFalse(fake.exists(self.PREFIX + '.new'))
        self.assertEqual(fake.owners[self.PREFIX], 'root:wheel')
        plist = plistlib.loads(fake.data[self.PLIST])
        self.assertEqual(plist['ProgramArguments'][1], self.CONF)
        self.assertNotIn(b'@HOME@', fake.data[self.PLIST])
        for path in (self.PLIST, self.CONF, '/Users/Shared/bigsurf-hecate', self.HOME + '/.config',
                     self.HOME + '/.config/sunshine'):
            self.assertTrue(fake.owners[path].startswith('newowner:'), path)
        self.assertIn('org.bigsurf.hecate', fake.gui_jobs)
        (self.state / 'state.json').unlink()
        self.provision(manifest, fake).run()
        self.assertEqual(json.loads((self.state / 'state.json').read_text())['steps']['hecate']['status'], 'already')

    def test_an_existing_config_is_kept(self):
        fake = FakeSurface()
        fake.files[self.CONF], fake.data[self.CONF], fake.owners[self.CONF] = sha(b'mine'), b'mine', 'newowner:staff'
        self.provision(self.manifest(self.components()), fake).run()
        self.assertEqual(fake.data[self.CONF], b'mine')

    def test_a_tree_that_is_not_the_manifest_build_is_never_swapped_in(self):
        fake = FakeSurface()
        fake.files[self.PREFIX + '/BUILD'], fake.data[self.PREFIX + '/BUILD'] = sha(b'old'), b'old\n'
        with self.assertRaisesRegex(P.ProvisionError, 'install hecate failed'):
            self.provision(self.manifest(self.components(build_file='hecate-16-003 hecate 0')), fake).run()
        self.assertEqual(fake.data[self.PREFIX + '/BUILD'], b'old\n')
        self.assertNotIn(self.PLIST, fake.files)

    def test_no_gui_session_leaves_the_job_to_the_next_login(self):
        fake = FakeSurface()
        fake.console = '0'
        self.provision(self.manifest(self.components()), fake).run()
        self.assertEqual(fake.gui_jobs, set())
        self.assertTrue(any('loads at login' in line for line in self.out))

    def test_read_back_passes_the_read_only_host(self):
        fake = FakeSurface()
        manifest = self.manifest(self.components())
        self.provision(manifest, fake).run()
        fake.commands.clear()
        rc = P.Provision(manifest, fake, self.root / 'chk', {'user': fake.user}, tool_root=self.root,
                         say=self.out.append, check_only=True).run()
        self.assertEqual(rc, 0, self.out[-3:])
        fake.owners[self.PLIST] = 'root:wheel'   # launchd refuses a gui agent plist the user cannot own
        self.assertEqual(P.Provision(manifest, fake, self.root / 'chk', {'user': fake.user}, tool_root=self.root,
                                     say=self.out.append, check_only=True).run(), 1)

    def test_unsafe_entries_and_archives_are_refused(self):
        for change in ({'prefix': '/opt'}, {'prefix': '/'}, {'prefix': '/opt/bigsurf-x/../..'},
                       {'shared_dir': '/Users/Shared'}, {'shared_dir': '/Library/x'},
                       {'config': {'from': 'etc/software.conf', 'dest': '/etc/x.conf'}},
                       {'binary': '../bin/sh'}, {'enabled': 'no'}):
            with self.assertRaises(P.ProvisionError, msg=str(change)):
                self.manifest(self.components(**change))
        c = self.components()[1]
        c['agent'] = dict(c['agent'], dest='/Library/LaunchAgents/org.bigsurf.hecate.plist')
        with self.assertRaisesRegex(P.ProvisionError, 'agent.dest'):
            self.manifest([{'id': 'probe', 'kind': 'probe', 'after': []}, c])
        for bad in (('./../escape', 'f', b'x'), ('/etc/passwd', 'f', b'x'), ('./bin/out', 'l', '../../etc'),
                    ('./bin/abs', 'l', '/etc/passwd')):
            with self.assertRaisesRegex(P.ProvisionError, 'outside'):
                P.hecate_component(hecate_kit(self.root, HECATE_MEMBERS + [bad]), root=self.root)

    def test_disabled_entry_is_skipped_by_run_check_and_plan_and_enabling_it_runs_it(self):
        fake = FakeSurface()
        comps = self.components(enabled=False)
        comps.append(file_component('after-it', self.root, 'bin-z', b'Z', after=('hecate',)))
        with self.assertRaisesRegex(P.ProvisionError, 'depends on the disabled hecate'):
            self.manifest(comps)
        manifest = self.manifest(comps[:2])
        self.provision(manifest, fake).run()
        self.assertEqual(json.loads((self.state / 'state.json').read_text())['steps']['hecate']['status'], 'skipped')
        self.assertFalse([c for c in fake.commands if '/opt/' in c])
        lines = []
        P.plan(manifest, out=lines.append, root=self.root)
        self.assertTrue(any('[DISABLED: skipped]' in l for l in lines))
        self.assertIn('Skipped (enabled: false in the manifest): hecate', lines)
        self.provision(self.manifest(self.components(enabled=True)), fake).run()
        self.assertEqual(json.loads((self.state / 'state.json').read_text())['steps']['hecate']['status'], 'applied')

    def test_va_tree_from_a_build_directory_installs_with_its_links(self):
        build = self.root / 'build/va-9'
        lib = build / 'root/opt/bigsurf-va/lib'
        lib.mkdir(parents=True)
        (lib / 'libva.2.dylib').write_bytes(b'libva')
        (lib / 'libva.dylib').symlink_to('libva.2.dylib')
        (build / 'build.json').write_text(json.dumps({'files': {'root/opt/bigsurf-va/lib/libva.2.dylib': sha(b'libva')}}))
        c = P.va_component('build/va-9', root=self.root)
        self.assertNotIn('agent', c)
        fake = FakeSurface()
        self.provision(self.manifest([{'id': 'probe', 'kind': 'probe', 'after': []}, dict(c, enabled=True)]), fake).run()
        self.assertEqual(fake.files['/opt/bigsurf-va/lib/libva.dylib'], sha(b'libva'))
        (lib / 'libva.2.dylib').write_bytes(b'rebuilt')
        self.assertTrue(P.local_checks(c, self.root))


class HecateInstallRootTests(Base):
    """tools/hecate-kit/install-root.sh takes the account from its argument, U or the console user, never a default
    name, and refuses to run without one (stat and dscl stubbed; the run stops at the kit's checksum step)."""

    def run_script(self, args=(), env=None, console='root'):
        stubs = self.root / 'stubs'
        stubs.mkdir(exist_ok=True)
        home = self.root / 'home'
        home.mkdir(exist_ok=True)
        (stubs / 'stat').write_text(f'#!/bin/sh\necho {console}\n')
        (stubs / 'dscl').write_text(f'#!/bin/sh\n[ "$3" = /Users/owner ] && echo "NFSHomeDirectory: {home}"\ntrue\n')
        for f in stubs.iterdir():
            f.chmod(0o755)
        (self.root / 'kit').mkdir(exist_ok=True)
        e = {'PATH': f'{stubs}:/usr/bin:/bin', 'K': str(self.root / 'kit'), **(env or {})}
        return subprocess.run(['/bin/sh', str(ROOT / 'tools/hecate-kit/install-root.sh'), *args], env=e,
                              capture_output=True, text=True)

    def test_account_comes_from_argument_u_or_console_and_is_required(self):
        r = self.run_script()
        self.assertEqual(r.returncode, 2)
        self.assertIn('name the account', r.stderr)
        for kw in ({'args': ['owner']}, {'env': {'U': 'owner'}}, {'console': 'owner'}):
            r = self.run_script(**kw)
            self.assertNotIn('install-root.sh:', r.stderr, kw)   # past the account checks, at shasum -c
            self.assertIn('SHA256SUMS', r.stderr, kw)
        r = self.run_script(['someoneelse'])
        self.assertEqual((r.returncode, 'has no home' in r.stderr), (2, True))
        self.assertIn('stat -f %Su /dev/console', (ROOT / 'tools/hecate-kit/install-root.sh').read_text())


class UpdatesTests(Base):
    """#657 M4a: automatic macOS updates off, so no update replaces the kernel the patches are pinned to."""
    def components(self):
        return [{'id': 'probe', 'kind': 'probe', 'after': []}, {'id': 'updates', 'kind': 'updates', 'after': ['probe']}]

    def test_a_fresh_system_gets_updates_off_and_a_rerun_writes_nothing(self):
        fake = FakeSurface()
        manifest = self.manifest(self.components())
        self.provision(manifest, fake).run()
        self.assertEqual((fake.swu.get(P.SWU_KEY), fake.swu_schedule), ('0', 'off'))
        fake.commands.clear()
        self.provision(manifest, fake).run()
        self.assertFalse([c for c in fake.commands if 'defaults write' in c or 'softwareupdate' in c])

    def check(self, manifest, fake):
        return P.Provision(manifest, fake, self.root / 'check-state', {'user': fake.user}, tool_root=self.root,
                           say=self.out.append, check_only=True).run()

    def test_check_running_reads_the_key_and_reports_a_system_with_updates_on(self):
        self.assertTrue(P.ReadOnlyHost(FakeSurface()).allowed(f'defaults read {P.SWU_PREF} {P.SWU_KEY} 2>/dev/null'))
        self.assertFalse(P.ReadOnlyHost(FakeSurface()).allowed(f'defaults write {P.SWU_PREF} {P.SWU_KEY} -bool false'))
        fake = FakeSurface()
        manifest = self.manifest(self.components())
        self.assertEqual(self.check(manifest, fake), 1)
        fake.swu[P.SWU_KEY] = '0'
        self.assertEqual(self.check(manifest, fake), 0)
        self.assertFalse([c for c in fake.commands if 'defaults write' in c or 'softwareupdate' in c])


SEED_DOUBLES = {
    'launchctl': """#!/bin/sh
echo "launchctl $*" >> "$BSFB_STATE/calls"
case $1 in
enable) touch "$BSFB_STATE/enabled-${2#system/}" ;;
print) [ -e "$BSFB_STATE/loaded-${2#system/}" ] ;;
bootstrap) l=$(basename "$3" .plist); [ "$l" = ssh ] && l=com.openssh.sshd
           [ "$l" != com.openssh.sshd ] || [ -e "$BSFB_STATE/enabled-com.openssh.sshd" ] || exit 5
           [ -f "$3" ] || [ "$l" = com.openssh.sshd ] || exit 5; touch "$BSFB_STATE/loaded-$l" ;;
bootout) rm -f "$BSFB_STATE/loaded-${2#system/}" ;;
esac
""",
    'pmset': """#!/bin/sh
echo "pmset $*" >> "$BSFB_STATE/calls"
if [ "$1" = -g ]; then echo "System-wide power settings:"; cat "$BSFB_STATE/pmset" 2>/dev/null; exit 0; fi
shift
while [ $# -ge 2 ]; do k=$1; [ "$k" = disablesleep ] && k=SleepDisabled
  grep -v "^ $k	" "$BSFB_STATE/pmset" > "$BSFB_STATE/pmset.n" 2>/dev/null; printf ' %s\t\t%s\n' "$k" "$2" >> "$BSFB_STATE/pmset.n"
  mv "$BSFB_STATE/pmset.n" "$BSFB_STATE/pmset"; shift 2; done
""",
    'softwareupdate': '#!/bin/sh\necho "softwareupdate $*" >> "$BSFB_STATE/calls"\n',
    'defaults': '#!/bin/sh\nexec /usr/bin/defaults "$@"\n',
    'dscl': """#!/bin/sh
case $2 in
-list) cat "$BSFB_STATE/users" 2>/dev/null; printf '_spotlight 89\\nroot 0\\n' ;;
-read) echo "NFSHomeDirectory: /Users/${3#/Users/}" ;;
esac
""",
}


class SeedPayloadTests(Base):
    """provision.py seed (fresh installation): the payload builder and tools/provision-firstboot.sh against doubles of
    launchctl, pmset, softwareupdate and dscl, with a directory standing in for the new system's root."""

    def setUp(self):
        super().setUp()
        self.key = self.root / 'k.pub'
        self.key.write_text('ssh-ed25519 AAAAC3NzaC1lZDI1NTE5AAAAIFakeKeyForTestsOnly owner@host\n')
        daemon = self.root / 'org.example.job.plist'
        daemon.write_bytes(b'<plist/>')
        job = file_component('job', self.root, 'bin-job', b'JOB')
        job['files'].append({'src': 'org.example.job.plist', 'dest': '/Library/LaunchDaemons/org.example.job.plist',
                             'mode': '644', 'sha256': sha(b'<plist/>')})
        job['launchd'] = 'org.example.job'
        self.components = [
            {'id': 'probe', 'kind': 'probe', 'after': []},
            {'id': 'updates', 'kind': 'updates', 'after': ['probe']},
            {'id': 'pmset', 'kind': 'pmset', 'after': ['probe'], 'settings': {'disablesleep': '1', 'sleep': '0'},
             'readback': {'SleepDisabled': '1', 'sleep': '0'}},
            job,
            file_component('plain', self.root, 'Data File', b'D', dest='/Library/Application Support/BigSurf/x/Data File'),
            {'id': 'args', 'kind': 'boot-args', 'after': ['job'], 'value': 'keepsyms=1'}]
        self.sysroot, self.bin, self.st = self.root / 'sys', self.root / 'bin', self.root / 'st'
        for d in (self.sysroot / 'Library/Preferences', self.bin, self.st):
            d.mkdir(parents=True)
        for name, text in SEED_DOUBLES.items():
            (self.bin / name).write_text(text)
            (self.bin / name).chmod(0o755)

    def build(self, key=True, name='payload'):
        out = self.root / name
        done, remaining = P.seed_payload(self.manifest(self.components), out, self.key if key else None, self.root)
        return out, done, remaining

    def boot(self, payload, *args):
        env = {'PATH': '/usr/bin:/bin', 'BSFB_TEST_ROOT': str(self.sysroot), 'BSFB_TEST_BIN': str(self.bin),
               'BSFB_STATE': str(self.st)}
        return subprocess.run(['/bin/sh', str(payload / 'firstboot.sh'), *args], env=env, capture_output=True, text=True)

    def installed(self):
        """The payload where provision-seed.sh puts it on the new system."""
        out, _, _ = self.build()
        dest = self.sysroot / 'Library/Application Support/BigSurf/provision'
        dest.mkdir(parents=True)
        subprocess.run(['cp', '-R', str(out / 'payload'), str(dest / 'payload')], check=True)
        (self.sysroot / 'Library/LaunchDaemons').mkdir(exist_ok=True)
        shutil.copy(out / f'payload/{P.SEED_LABEL}.plist', self.sysroot / f'Library/LaunchDaemons/{P.SEED_LABEL}.plist')
        return dest

    def status(self):
        return (self.sysroot / 'Library/Application Support/BigSurf/provision/provision.status').read_text()

    def test_payload_holds_the_root_steps_and_names_the_rest(self):
        out, done, remaining = self.build()
        self.assertEqual(done, ['updates', 'pmset', 'job', 'plain'])
        self.assertEqual(remaining, ['remaining over ssh: args (boot-args)'])
        self.assertEqual((out / 'payload/blobs/job/0').read_bytes(), b'JOB')
        r = subprocess.run(['shasum', '-a', '256', '-s', '-c', 'SHA256SUMS'], cwd=out / 'payload')
        self.assertEqual(r.returncode, 0)
        self.assertTrue(os.access(out / 'Install BigSurf.command', os.X_OK))
        plist = plistlib.loads((out / f'payload/{P.SEED_LABEL}.plist').read_bytes())
        self.assertEqual(plist['ProgramArguments'][1], f'{P.SEED_DIR}/payload/firstboot.sh')
        with self.assertRaisesRegex(P.ProvisionError, 'exists'):
            P.seed_payload(self.manifest(self.components), out, None, self.root)

    def test_bad_inputs_are_refused(self):
        self.key.write_text('-----BEGIN OPENSSH PRIVATE KEY-----\nabc\n')
        with self.assertRaisesRegex(P.ProvisionError, 'not one OpenSSH public key'):
            self.build()
        (self.root / 'bin-job').write_bytes(b'other')
        with self.assertRaisesRegex(P.ProvisionError, 'job'):
            self.build(key=False)

    def test_boot_waits_for_the_account_then_finishes_and_removes_itself(self):
        dest = self.installed()
        r = self.boot(dest / 'payload')
        self.assertEqual(r.returncode, 0, r.stdout + r.stderr)
        self.assertTrue(self.status().startswith('WAITING for the first user account'))
        self.assertIn('remaining over ssh: args (boot-args)', self.status())
        self.assertTrue((self.st / 'loaded-com.openssh.sshd').exists())
        self.assertEqual((self.sysroot / 'usr/local/libexec/bin-job').read_bytes(), b'JOB')
        self.assertEqual((self.sysroot / 'Library/Application Support/BigSurf/x/Data File').read_bytes(), b'D')
        self.assertTrue((self.st / 'loaded-org.example.job').exists())
        self.assertIn('SleepDisabled\t\t1', (self.st / 'pmset').read_text())
        pref = self.sysroot / 'Library/Preferences/com.apple.SoftwareUpdate'
        r = subprocess.run(['/usr/bin/defaults', 'read', str(pref), 'AutomaticallyInstallMacOSUpdates'],
                           capture_output=True, text=True)
        self.assertEqual(r.stdout.strip(), '0')
        # Setup Assistant made the account: the next run installs the key once, finishes, removes the daemon.
        (self.st / 'users').write_text('owner 501\n')
        (self.sysroot / 'Users/owner').mkdir(parents=True)
        calls = (self.st / 'calls').read_text()
        r = self.boot(dest / 'payload')
        self.assertEqual(r.returncode, 0, r.stdout + r.stderr)
        self.assertTrue(self.status().startswith('OK\n'), self.status())
        self.assertEqual((self.sysroot / 'Users/owner/.ssh/authorized_keys').read_text(), self.key.read_text())
        self.assertFalse((self.sysroot / f'Library/LaunchDaemons/{P.SEED_LABEL}.plist').exists())
        self.assertFalse((dest / 'payload').exists())
        self.assertIn('rc=0', (dest / 'provision.log').read_text())
        new_calls = (self.st / 'calls').read_text()[len(calls):]
        self.assertNotIn('pmset -a', new_calls)          # steps already done are read back, not applied again
        self.assertNotIn('bootstrap system ' + str(self.sysroot), new_calls)

    def test_install_command_mode_keys_the_invoking_user_and_keeps_the_payload(self):
        out, _, _ = self.build()
        (self.sysroot / 'Users/admin').mkdir(parents=True)
        env_user = dict(SUDO_USER='admin')
        env = {'PATH': '/usr/bin:/bin', 'BSFB_TEST_ROOT': str(self.sysroot), 'BSFB_TEST_BIN': str(self.bin),
               'BSFB_STATE': str(self.st), **env_user}
        for _ in range(2):
            r = subprocess.run(['/bin/sh', str(out / 'payload/firstboot.sh'), '--now'], env=env, capture_output=True, text=True)
            self.assertEqual(r.returncode, 0, r.stdout + r.stderr)
        self.assertTrue(self.status().startswith('OK'))
        self.assertEqual((self.sysroot / 'Users/admin/.ssh/authorized_keys').read_text().count('ssh-ed25519'), 1)
        self.assertTrue((out / 'payload/firstboot.sh').exists())

    def test_remote_seed_uploads_the_folder_and_runs_the_seeder_as_root(self):
        out, _, _ = self.build()
        calls = []

        class FakeHost:
            def remote(self, command, sudo=False, data=None, timeout=0):
                calls.append((command, sudo, data))
                return 0, 'SEED DONE\n'
        with contextlib.redirect_stdout(io.StringIO()):
            self.assertEqual(P.seed_remote(FakeHost(), out, '/Volumes/New - Data'), 0)
        (upload, sudo0, data), (run, sudo1, _) = calls
        self.assertFalse(sudo0)
        with tarfile.open(fileobj=io.BytesIO(data)) as t:
            names = set(t.getnames())
        self.assertTrue({'./provision-seed.sh', './payload/firstboot.sh', './payload/SHA256SUMS'} <= names, names)
        self.assertTrue(sudo1)
        self.assertEqual(run, f"/bin/sh {P.SEED_REMOTE}/provision-seed.sh install '/Volumes/New - Data'")

    def test_damaged_payload_and_failing_step_are_reported(self):
        dest = self.installed()
        with open(dest / 'payload/steps.tsv', 'a') as f:
            f.write('x\n')
        r = self.boot(dest / 'payload')
        self.assertEqual(r.returncode, 2)
        self.assertTrue(self.status().startswith('FAILED payload'))
        subprocess.run(['rm', '-rf', str(dest)], check=True)
        out, _, _ = self.build(name='again')
        (self.bin / 'launchctl').write_text((self.bin / 'launchctl').read_text().replace(
            'bootstrap) l=', 'bootstrap) [ "$(basename "$3")" = org.example.job.plist ] && exit 5; l='))
        r = self.boot(out / 'payload')
        self.assertEqual(r.returncode, 1, r.stdout)
        self.assertTrue(self.status().startswith('FAILED step 4 job'), self.status())


class HibernateArmedTests(Base):
    """While surface.py hibernate arm holds its saved block (#681), a provision run leaves the armed pmset block and
    the S4 boot-args alone; without it, the manifest's values are applied as before."""
    EVERYDAY = 'keepsyms=1 bigsurf-display=2'

    def components(self):
        pm = {'disablesleep': '1', 'hibernatemode': '0', 'sleep': '0'}
        return [{'id': 'probe', 'kind': 'probe', 'after': []},
                {'id': 'pmset', 'kind': 'pmset', 'after': ['probe'], 'settings': pm,
                 'readback': {'SleepDisabled': '1', 'hibernatemode': '0', 'sleep': '0'}},
                {'id': 'args', 'kind': 'boot-args', 'after': ['pmset'], 'value': self.EVERYDAY}]

    def armed_surface(self, armed=True):
        fake = FakeSurface()
        fake.pmset.update(SleepDisabled='0', hibernatemode='25')
        fake.boot_args = self.EVERYDAY + ' bigsurf-s4=1 -hbfxdbg acpi=0x1000000 darkwake=2'
        if armed:
            fake.data[P.HIBERNATE_STATE] = b'{"saved": {"disablesleep": "1"}}'
        return fake

    def test_an_armed_surface_keeps_its_pmset_block_and_s4_arguments(self):
        fake = self.armed_surface()
        self.provision(self.manifest(self.components()), fake).run()
        self.assertEqual((fake.pmset['SleepDisabled'], fake.pmset['hibernatemode']), ('0', '25'))
        self.assertEqual(fake.boot_args, self.EVERYDAY + ' bigsurf-s4=1 -hbfxdbg acpi=0x1000000 darkwake=2')
        self.assertFalse([c for c in fake.commands if c.startswith('pmset -a') or c.startswith('boot-args')])

    def test_without_the_armed_record_the_manifest_block_and_arguments_are_applied(self):
        fake = self.armed_surface(armed=False)
        self.provision(self.manifest(self.components()), fake).run()
        self.assertEqual((fake.pmset['SleepDisabled'], fake.pmset['hibernatemode']), ('1', '0'))
        self.assertEqual(fake.boot_args, self.EVERYDAY)

    def test_armed_boot_args_with_another_change_are_still_rewritten(self):
        fake = self.armed_surface()
        fake.boot_args = 'keepsyms=1 bigsurf-s4=1'   # the display arm is missing: not the manifest plus S4
        self.provision(self.manifest(self.components()), fake).run()
        self.assertEqual(fake.boot_args, self.EVERYDAY)


class ReinstallTests(Base):
    def test_bootstrap_waits_for_the_old_job_to_be_gone_in_both_scripts(self):
        binary, plist = agent_sources(self.root)
        agent = P.agent_component(binary, plist, root=self.root)
        ace = P.ace_component(ace_build(self.root), root=self.root)
        for c, script in ((agent, P.agent_script), (ace, P.ace_script)):
            text = '\n'.join(script(c, lambda i: f'S{i}'))
            label = c['agent']
            out, wait, boot = (text.index(f'launchctl bootout "gui/$'), text.index(f'launchctl print "gui/$'),
                               text.index('launchctl bootstrap "gui/$'))
            self.assertLess(out, wait)
            self.assertLess(wait, boot, label)
            self.assertIn('|| break', text)
        daemon = '\n'.join(P.ace_script(ace, lambda i: f'S{i}'))
        self.assertLess(daemon.index('launchctl bootout system/org.bigsurf.aced'),
                        daemon.index('launchctl print system/org.bigsurf.aced'))
        self.assertLess(daemon.index('launchctl print system/org.bigsurf.aced'),
                        daemon.index('launchctl bootstrap system'))

    def test_ace_has_its_bluetooth_permission_before_the_app_starts(self):
        """The row is written for the console user, and tccd restarted, after the new app is in place and before
        launchd starts it, so the first Bluetooth reading of the new build already finds it; a write that fails
        does not stop the install."""
        ace = P.ace_component(ace_build(self.root), root=self.root)
        lines = P.ace_script(ace, lambda i: f'S{i}')
        grant = next(i for i, line in enumerate(lines) if 'kTCCServiceBluetoothAlways' in line)
        self.assertIn(f"'{P.ACE_BUNDLE}', 0, 2, 3, 1, X'{P.ACE_CSREQ}', 0, ", lines[grant])
        self.assertLess(lines[grant].index('/usr/bin/sqlite3 '), lines[grant].index('killall -u "$ACE_CONSOLE_USER" tccd'))
        self.assertTrue(lines[grant].startswith('if [ "$ACE_CONSOLE" != 0 ]; then '))
        self.assertIn('|| echo ', lines[grant])
        self.assertLess(max(i for i, line in enumerate(lines) if line.startswith('install -o ')), grant)
        self.assertLess(grant, next(i for i, line in enumerate(lines) if 'launchctl bootstrap "gui/$' in line))

    def test_ace_has_its_screen_recording_permission_before_the_app_starts(self):
        """The system database row and the console user's replayd approval are written after the new app is in
        place and before launchd starts it, so the first controller screenshot needs no prompt; a write that fails
        does not stop the install, and a rerun replaces the one approval entry."""
        ace = P.ace_component(ace_build(self.root), root=self.root)
        lines = P.ace_script(ace, lambda i: f'S{i}')
        grant = next(i for i, line in enumerate(lines) if 'kTCCServiceScreenCapture' in line)
        self.assertIn(f"'{P.ACE_BUNDLE}', 0, 2, 3, 1, X'{P.ACE_CSREQ}', 0, ", lines[grant])
        self.assertIn(P.q(P.SYSTEM_TCC), lines[grant])
        self.assertLess(lines[grant].index(f"Delete :{P.ACE_BUNDLE}"), lines[grant].index(f"Add :{P.ACE_BUNDLE} dict"))
        self.assertEqual(lines[grant].count('|| echo '), 2)
        self.assertLess(max(i for i, line in enumerate(lines) if line.startswith('install -o ')), grant)
        self.assertLess(grant, next(i for i, line in enumerate(lines) if 'launchctl bootstrap "gui/$' in line))

    def test_wait_ends_when_the_job_is_gone_and_is_bounded_when_it_never_is(self):
        self.assertEqual(run_wait(3), (0, 4))
        self.assertEqual(run_wait(10 ** 6), (0, 10))


class VtdecTests(Base):
    def metal(self, files, vtdec, everyday):
        kit = self.root / 'kit'
        kit.mkdir(exist_ok=True)
        (kit / 'manifest.json').write_text(json.dumps({'files': {f: '0' * 64 for f in files}}))
        return [{'id': 'probe', 'kind': 'probe', 'after': []},
                {'id': 'metal', 'kind': 'metal', 'after': ['probe'], 'kit': 'kit', 'vtdec': vtdec,
                 'kit_manifest_sha256': P.sha256_file(kit / 'manifest.json')},
                {'id': 'everyday', 'kind': 'boot-args', 'after': ['metal'], 'value': everyday}]

    def test_decoder_registration_needs_its_boot_arg_and_the_dylib_in_the_kit(self):
        with self.assertRaisesRegex(P.ProvisionError, 'must carry bigsurf-metal-vtdec=1'):
            self.manifest(self.metal([P.VTDEC_DYLIB], 1, 'bigsurf-display=2'))
        with self.assertRaisesRegex(P.ProvisionError, 'must be 1-4'):
            self.manifest(self.metal([P.VTDEC_DYLIB], 7, 'bigsurf-display=2 bigsurf-metal-vtdec=7'))
        m = self.manifest(self.metal(['Contents/MacOS/BigSurfMTLDriver'], 1, 'bigsurf-display=2 bigsurf-metal-vtdec=1'))
        self.assertIn('has no Contents/MacOS/libbsvdec_vt.dylib', P.local_checks(m['components'][1], self.root)[0])
        m = self.manifest(self.metal([P.VTDEC_DYLIB], 1, 'bigsurf-display=2 bigsurf-metal-vtdec=1'))
        self.assertEqual(P.local_checks(m['components'][1], self.root), [])


class RecipeSeedTests(Base):
    """#867: the recipe set a fresh installation's shader store starts with: the host-side refusals, the pin, and
    the root script run for real against a store laid out in a temporary folder (no chown, no launchctl)."""
    IDS = ['a' * 64, 'b' * 64]

    def tar(self, name='recipes.tar', members=None, gz=False):
        path = self.root / name
        with tarfile.open(path, 'w:gz' if gz else 'w') as t:
            d = tarfile.TarInfo('recipes'); d.type, d.mode = tarfile.DIRTYPE, 0o755; t.addfile(d)
            for m, data in (members if members is not None else [(f'recipes/{i}.json', b'{}\n') for i in self.IDS]):
                info = tarfile.TarInfo(m)
                if data is None:
                    info.type, info.linkname = tarfile.SYMTYPE, '/etc/passwd'
                    t.addfile(info)
                else:
                    info.size = len(data); t.addfile(info, io.BytesIO(data))
        return name

    def test_recipe_set_counts_a_warm_store_tar(self):
        name = self.tar()
        self.assertEqual(P.recipe_set(name, self.root), (2, sha((self.root / name).read_bytes())))
        c = P.metal_component(self.kit(), self.root, recipes=name)
        self.assertEqual((c['recipes'], c['recipes_count']), (name, 2))

    def test_recipe_set_refusals(self):
        cases = {'link': [('recipes/' + 'c' * 64 + '.json', None)],
                 'outside': [('etc/' + 'c' * 64 + '.json', b'{}')],
                 'traversal': [('recipes/../' + 'c' * 64 + '.json', b'{}')],
                 'name': [('recipes/' + 'c' * 63 + '.json', b'{}')],
                 'big': [('recipes/' + 'c' * 64 + '.json', b'x' * (P.RECIPE_FILE_MAX + 1))],
                 'empty': [],
                 'twice': [('recipes/' + 'c' * 64 + '.json', b'{}')] * 2}
        for why, members in cases.items():
            with self.subTest(why), self.assertRaises(P.ProvisionError):
                P.recipe_set(self.tar(f'{why}.tar', members), self.root)
        with self.assertRaisesRegex(P.ProvisionError, 'not an uncompressed tar'):
            P.recipe_set(self.tar('gz.tar', gz=True), self.root)

    def kit(self):
        (self.root / 'kit').mkdir(exist_ok=True)
        (self.root / 'kit/manifest.json').write_text(json.dumps({'files': {P.VTDEC_DYLIB: '0' * 64}}))
        return 'kit'

    def test_a_changed_recipe_set_is_refused_before_install(self):
        c = P.metal_component(self.kit(), self.root, recipes=self.tar())
        self.assertEqual(P.local_checks(c, self.root), [])
        self.tar(members=[(f'recipes/{self.IDS[0]}.json', b'{}\n')])
        self.assertRegex('; '.join(P.local_checks(c, self.root)), 'recipes.tar differs from the manifest')

    def store(self):
        store = self.root / 'store'
        for d in ('recipes', 'spool', 'aircache'):
            (store / d).mkdir(parents=True)
        stage = self.root / 'stage'
        stage.mkdir()
        shutil.copy(self.root / self.tar(), stage / 'recipes.tar')
        return store, stage

    def seed(self, store, stage, digest, count=2):
        script = P.seed_script(str(stage), digest, count, store=str(store), owner=None, kick=':')
        return subprocess.run(['/bin/sh', '-c', script], capture_output=True, text=True)

    def test_seed_script_puts_the_set_in_the_spool_and_marks_the_store(self):
        store, stage = self.store()
        digest = sha((stage / 'recipes.tar').read_bytes())
        r = self.seed(store, stage, digest)
        self.assertEqual(r.returncode, 0, r.stderr)
        self.assertEqual(sorted(p.name for p in (store / 'spool').iterdir()), [f'{i}.json' for i in self.IDS])
        self.assertEqual(json.loads((store / 'seed.json').read_text()), {'recipes': 2, 'sha256': digest})
        self.assertEqual(sorted(p.name for p in store.iterdir()), ['aircache', 'recipes', 'seed.json', 'spool'])
        self.assertTrue(P.seed_in_place((store / 'seed.json').read_text() + '\n\n', digest))
        self.assertFalse(P.seed_in_place('\n{"complete": true}\n', digest))
        self.assertTrue(P.seed_in_place('\n{"complete": true, "seed": {"sha256": "%s"}}\n' % digest, digest))

    def test_seed_script_refusals_leave_spool_and_marker_alone(self):
        store, stage = self.store()
        digest = sha((stage / 'recipes.tar').read_bytes())
        for why, args in {'other hash': ('0' * 64, 2), 'other count': (digest, 3)}.items():
            with self.subTest(why):
                r = self.seed(store, stage, *args)
                self.assertNotEqual(r.returncode, 0)
                self.assertEqual(list((store / 'spool').iterdir()), [])
                self.assertFalse((store / 'seed.json').exists())
        shutil.rmtree(store / 'spool')
        self.assertNotEqual(self.seed(store, stage, digest).returncode, 0)   # no store made by the kit: nothing made
        self.assertFalse((store / 'spool').exists())

    def test_recipes_need_the_metal_kit(self):
        with self.assertRaisesRegex(P.ProvisionError, '--metal-recipes needs --metal-kit'):
            P.rebuild_manifest('base.json', 'n', root=self.root, metal_recipes='recipes.tar')


class EspSurface(FakeSurface):
    """FakeSurface with the booted ESP behind the bigsurf-esp helper and the watchdog's efi_map readout."""
    HELPER = '/usr/local/libexec/bigsurf-esp'
    OC = P.ESP_MOUNT + '/EFI/OC/OpenCore.efi'

    def __init__(self, opencore, efi_map='efi_map boot_args=0x1\ndescriptor overlaps: 0\n'):
        super().__init__()
        self.opencore, self.efi_map, self.mount_rc = opencore, efi_map, 0

    def remote(self, command, sudo=False, data=None, timeout=0):
        if command == f'sudo -n {self.HELPER} mount-ro':
            self.commands.append(command)
            if not self.mount_rc:
                self.files[self.OC] = sha(self.opencore)
            return self.mount_rc, '' if not self.mount_rc else 'bigsurf-esp: no ESP'
        if command == f'sudo -n {self.HELPER} unmount':
            self.commands.append(command)
            self.files.pop(self.OC, None)
            return 0, ''
        if command.startswith('sysctl -n kern.bigsurf_watchdog.efi_map'):
            self.commands.append(command)
            return (0, self.efi_map) if self.efi_map is not None else (1, 'unknown oid')
        return super().remote(command, sudo, data, timeout)


class OpenCoreCheckTests(Base):
    """#676: --check-running names opencore when the booted ESP holds a stock OpenCore.efi or the map overlaps."""
    FIXED, STOCK = b'fixed opencore', b'stock opencore'

    def components(self, **extra):
        return [{'id': 'probe', 'kind': 'probe', 'after': [], 'csr': '%7f%02%00%00'},
                dict({'id': 'opencore', 'kind': 'opencore', 'after': ['probe'], 'helper': EspSurface.HELPER,
                      'builds': {sha(self.FIXED): 'fixed build'}, 'efi_map_sysctl': 'kern.bigsurf_watchdog.efi_map'},
                     **extra)]

    def check(self, fake, **extra):
        manifest = self.manifest(self.components(**extra))
        return P.Provision(manifest, fake, self.root / 'check-state', {'user': fake.user}, tool_root=self.root,
                           say=self.out.append, check_only=True).run()

    def test_a_fixed_build_without_overlaps_matches_and_leaves_the_esp_unmounted(self):
        fake = EspSurface(self.FIXED)
        self.assertEqual(self.check(fake), 0)
        self.assertIn('opencore         matches: EFI/OC/OpenCore.efi fixed build', '\n'.join(self.out))
        self.assertIn('descriptor overlaps: 0', '\n'.join(self.out))
        self.assertNotIn(EspSurface.OC, fake.files)
        self.assertEqual([c for c in fake.commands if 'bigsurf-esp' in c],
                         [f'sudo -n {EspSurface.HELPER} mount-ro', f'sudo -n {EspSurface.HELPER} unmount'])

    def test_a_stock_build_or_an_overlap_is_named(self):
        self.assertEqual(self.check(EspSurface(self.STOCK)), 1)
        self.assertIn('opencore         DIFFERS: EFI/OC/OpenCore.efi not a fixed build', '\n'.join(self.out))
        self.assertIn('differs: opencore', self.out[-1])
        self.out.clear()
        self.assertEqual(self.check(EspSurface(self.FIXED, 'descriptor overlaps: 1\n')), 1)
        self.assertIn('DIFFERS: EFI/OC/OpenCore.efi fixed build', '\n'.join(self.out))

    def test_an_absent_readout_checks_the_build_only(self):
        self.assertEqual(self.check(EspSurface(self.FIXED, None)), 0)
        self.assertIn('efi_map: readout absent', '\n'.join(self.out))

    def test_an_esp_already_mounted_by_another_tool_is_not_touched(self):
        fake = EspSurface(self.FIXED)
        fake.files[EspSurface.OC] = sha(b'some other esp')
        self.assertEqual(self.check(fake), 1)
        self.assertIn('already holds a mounted ESP', '\n'.join(self.out))
        self.assertFalse([c for c in fake.commands if 'bigsurf-esp' in c])
        self.assertEqual(fake.files[EspSurface.OC], sha(b'some other esp'))

    def test_a_failed_mount_differs_and_still_unmounts(self):
        fake = EspSurface(self.FIXED)
        fake.mount_rc = 1
        self.assertEqual(self.check(fake), 1)
        self.assertIn('did not mount read-only', '\n'.join(self.out))
        self.assertIn(f'sudo -n {EspSurface.HELPER} unmount', fake.commands)

    def test_the_read_only_host_allows_only_the_helper_mounts(self):
        ro = P.ReadOnlyHost(FakeSurface())
        self.assertTrue(ro.allowed(f'sudo -n {EspSurface.HELPER} mount-ro'))
        self.assertTrue(ro.allowed(f'sudo -n {EspSurface.HELPER} unmount'))
        self.assertFalse(ro.allowed(f'sudo -n {EspSurface.HELPER} mount-rw'))
        self.assertFalse(ro.allowed(f'sudo -n {EspSurface.HELPER} mount-ro --guid X'))
        self.assertFalse(ro.allowed('sudo -n /tmp/other mount-ro'))

    def test_a_real_run_never_writes_opencore(self):
        manifest = self.manifest(self.components())
        with self.assertRaises(P.ProvisionError):
            self.provision(manifest, EspSurface(self.STOCK)).run()
        with self.assertRaises(P.ProvisionError):
            self.manifest(self.components(builds={}))


class AmfiSurface(FakeSurface):
    """FakeSurface whose IORegistry root carries BigSurfAMFI's dictionary in ioreg's text form (None: the plugin is
    not loaded, so ioreg -k prints nothing and grep finds no line)."""

    def __init__(self, state, reason=None):
        super().__init__()
        self.amfi_state, self.amfi_reason = state, reason

    def remote(self, command, sudo=False, data=None, timeout=0):
        if command == P.AMFI_READBACK:
            self.commands.append(command)
            if self.amfi_state is None:
                return 0, ''
            reason = f',"Reason"="{self.amfi_reason}"' if self.amfi_reason else ''
            return 0, (f'      "{P.AMFI_PROPERTY}" = {{"State"="{self.amfi_state}","Build"="25G241",'
                       f'"Failsafe"=No,"Anchors"=3{reason}}}\n')
        return super().remote(command, sudo, data, timeout)


class AmfiStepTests(Base):
    """#1073: the everyday boot-args carry no amfi_get_out_of_my_way, so provision.py writes them only after the
    amfi step has read a BigSurfAMFI state that stamps our files in the running boot; the step itself never writes."""
    EVERYDAY = 'keepsyms=1 bigsurf-display=2'

    def components(self):
        return [{'id': 'probe', 'kind': 'probe', 'after': []},
                {'id': 'amfi', 'kind': 'amfi', 'after': ['probe']},
                {'id': 'everyday-args', 'kind': 'boot-args', 'after': ['amfi'], 'value': self.EVERYDAY}]

    def run_in(self, state, fake):
        return P.Provision(self.manifest(self.components()), fake, self.root / f'state-{state}', {'user': fake.user},
                           tool_root=self.root, say=self.out.append).run()

    def test_a_stamping_state_lets_the_everyday_arguments_through(self):
        for state in ('scoped', 'global', 'failsafe-global'):
            fake = AmfiSurface(state, reason='site profile did not match' if state == 'failsafe-global' else None)
            fake.boot_args = 'keepsyms=1 amfi_get_out_of_my_way=0x1 bigsurf-display=2'
            self.run_in(state, fake)
            self.assertEqual(fake.boot_args, self.EVERYDAY, state)
            self.assertLess(fake.commands.index(P.AMFI_READBACK),
                            next(i for i, c in enumerate(fake.commands) if c.startswith('boot-args --exact')))

    def test_no_plugin_or_a_plugin_that_does_not_stamp_stops_before_the_boot_args(self):
        old = 'keepsyms=1 amfi_get_out_of_my_way=0x1 bigsurf-display=2'
        for state in (None, 'off', 'waiting'):
            fake = AmfiSurface(state)
            fake.boot_args = old
            with self.assertRaisesRegex(P.ProvisionError, 'comes from the ESP kit'):
                self.run_in(state, fake)
            self.assertEqual(fake.boot_args, old, state)
            self.assertFalse([c for c in fake.commands if c.startswith('boot-args')], state)

    def test_check_running_reads_the_state_through_the_read_only_host(self):
        self.assertTrue(P.ReadOnlyHost(FakeSurface()).allowed(P.AMFI_READBACK))
        for state, rc in (('scoped', 0), (None, 1)):
            fake = AmfiSurface(state)
            fake.boot_args = self.EVERYDAY
            manifest = self.manifest(self.components())
            self.assertEqual(P.Provision(manifest, P.ReadOnlyHost(fake), self.root / 'check-state', {'user': fake.user},
                                         tool_root=self.root, say=self.out.append, check_only=True).run(), rc)
        self.assertIn('no BigSurfAMFI on the IORegistry root', '\n'.join(self.out))


class CheckRunningTests(Base):
    """--check-running against the running system: reads back, applies nothing, records nothing."""

    WRITES = ('set -e', 'umask 022', 'pmset -a', 'reboot', 'boot-args --exact', 'lease take', 'lease release')

    def check(self, manifest, fake):
        state = self.root / 'check-state'
        rc = P.Provision(manifest, fake, state, {'user': fake.user}, tool_root=self.root, say=self.out.append,
                         check_only=True).run()
        self.assertFalse(state.exists(), 'a check writes no state')
        return rc

    def provisioned(self, components):
        fake = FakeSurface()
        manifest = self.manifest(components)
        self.provision(manifest, fake).run()
        fake.commands.clear()
        return manifest, fake

    def test_system_that_holds_the_manifest_matches_and_is_not_changed(self):
        manifest, fake = self.provisioned(self.standard())
        boot, files = fake.boot, dict(fake.files)
        self.assertEqual(self.check(manifest, fake), 0)
        self.assertIn('every component matches (0 of 4 checked differ)', self.out[-1])
        self.assertEqual((fake.boot, fake.files, fake.lease), (boot, files, None))
        self.assertFalse([c for c in fake.commands if c.startswith(self.WRITES)])

    def test_differing_component_is_named_and_nothing_is_applied(self):
        manifest, fake = self.provisioned(self.standard())
        fake.files['/usr/local/libexec/bin-b'] = sha(b'older build')
        fake.boot_args = 'keepsyms=1 bigsurf-display=2'
        self.assertEqual(self.check(manifest, fake), 1)
        self.assertIn('differs: b, args (2 of 4 checked differ)', self.out[-1])
        self.assertEqual(fake.files['/usr/local/libexec/bin-b'], sha(b'older build'))
        self.assertEqual(fake.boot_args, 'keepsyms=1 bigsurf-display=2')
        self.assertFalse([c for c in fake.commands if c.startswith(self.WRITES)])

    def test_changed_host_source_differs_even_when_the_system_matches(self):
        manifest, fake = self.provisioned(self.standard())
        (self.root / 'bin-c').write_bytes(b'rebuilt')
        self.assertEqual(self.check(manifest, fake), 1)
        self.assertTrue(any('source: bin-c differs from the manifest' in line for line in self.out))

    def test_inert_boot_args_are_not_checked_and_final_reads_back(self):
        _, fake = self.provisioned(self.standard())
        comps = self.standard()
        comps[4]['unless_done'] = ['c']   # the inert boot-args of the real manifest
        comps.append({'id': 'final', 'kind': 'final', 'after': ['c'], 'running': ['org.bigsurf.heartbeat']})
        fake.boot_args = 'anything'
        manifest = self.manifest(comps)
        self.assertEqual(self.check(manifest, fake), 1)   # the heartbeat job is not running on the fake
        self.assertTrue(any(l.split()[0] == 'args' and 'not a component' in l for l in self.out))
        self.assertIn('differs: final', self.out[-1])

    def test_ace_read_back_passes_the_read_only_host(self):
        fake = FakeSurface()
        manifest = self.manifest([{'id': 'probe', 'kind': 'probe', 'after': []},
                                  P.ace_component(ace_build(self.root), root=self.root, after=('probe',))])
        self.provision(manifest, fake).run()
        fake.commands.clear()
        self.assertEqual(self.check(manifest, fake), 0)
        self.assertTrue(any(c.endswith(' status >/dev/null 2>&1') for c in fake.commands))

    def test_read_only_host_refuses_every_write(self):
        host = P.ReadOnlyHost(FakeSurface())
        for command in ('set -e; install -o root -g wheel -m 755 /a /b', 'pmset -a sleep 0',
                        "cd '/Users/Shared/bigsurf-provision/wifi/package' && ./install/bigsurf-wifi-install",
                        'sysctl -n kern.bootargs; nvram boot-args=x', "sudo -n /usr/local/libexec/bigsurf-esp mount",
                        "'/x/aced' status; rm -rf /"):
            with self.assertRaisesRegex(P.ProvisionError, 'refused'):
                host.remote(command, sudo=True)
        with self.assertRaisesRegex(P.ProvisionError, 'refused'):
            host.remote('umask 022; rm -rf /s && mkdir -p /s && tar -xf - -C /s', data=b'x')
        with self.assertRaisesRegex(P.ProvisionError, 'runs no local tool'):
            host.local(['python3', '-I', 'tools/surface.py', 'reboot'])
        self.assertEqual(host.remote('nvram boot-args 2>/dev/null || true')[0], 0)


class BluetoothProvisionTests(Base):
    def source_tree(self):
        build = self.root / 'build/bt'
        install = self.root / 'install'
        build.mkdir(parents=True)
        install.mkdir()
        (build / 'bigsurf-btusb').write_bytes(b'bridge')
        (build / 'bigsurf-flex-connect').write_bytes(b'helper')
        for name in P.BT_INSTALL_FILES:
            (install / name).write_bytes(name.encode())
        return P.bluetooth_component('build/bt', root=self.root, installer_dir='install', after=())

    def test_uploads_and_hashes_helper_beside_bridge_before_install(self):
        fake = FakeSurface()
        component = self.source_tree()
        self.provision(self.manifest([component]), fake).run()
        stage = f'{P.REMOTE_STAGE}/bluetooth'
        self.assertEqual(
            {path[len(stage) + 1:] for path in fake.blobs if path.startswith(stage + '/')},
            {'bigsurf-btusb', 'bigsurf-flex-connect',
             'install/bigsurf-bluetooth-install', 'install/bigsurf-btusb-launch',
             'install/org.bigsurf.bluetooth.plist'})
        installer = next(command for command in fake.commands
                         if Path(shlex.split(command)[0]).name == 'bigsurf-bluetooth-install')
        self.assertEqual(shlex.split(installer)[1], f'{stage}/bigsurf-btusb')
        self.assertEqual(fake.files[f'{P.BT_BIN}/bigsurf-flex-connect'], sha(b'helper'))

    def test_installer_preflight_rejects_a_missing_sibling_helper(self):
        fake = FakeSurface()
        stage = f'{P.REMOTE_STAGE}/bluetooth'
        fake.files[f'{stage}/bigsurf-btusb'] = sha(b'bridge')
        rc, detail = fake.remote(
            f'{stage}/install/bigsurf-bluetooth-install {stage}/bigsurf-btusb', sudo=True)
        self.assertEqual(rc, 2)
        self.assertIn('sibling helper', detail)


class ManifestRebuildTests(Base):
    """--rebuild-manifest (#657 M4a): a kit whose Kexts holds only what it adds, the rest from the ESP pull tar; the
    generated manifest is what --check-running then holds the running system to."""
    SCHED = '4FEE133F79D23C188BF58712BD6BDBA9'
    XE = 'BD1916ED6FB13B90AB92A1260CDA421C'
    check = CheckRunningTests.check

    def sources(self):
        r = self.root
        kit = esp_kit(r, [('BigSurfSched-017.kext', 'BigSurfSched', 'org.bigsurf.BigSurfSched', self.SCHED, True),
                          ('BigSurfXe-780.kext', 'BigSurfXe', 'org.bigsurf.BigSurfXe', self.XE, True)],
                      ['org.bigsurf.BigSurfSched UUID 4FEE133F', 'BigSurfXe UUID BD1916ED'])
        xe = r / kit / 'Kexts/BigSurfXe-780.kext'   # on the ESP from an earlier kit: only in the pull
        members = [(f'./EFI/OC/Kexts/BigSurfXe-780.kext/{p.relative_to(xe)}', 'f', p.read_bytes())
                   for p in sorted(xe.rglob('*')) if p.is_file()]
        for p in sorted(xe.rglob('*'), reverse=True):
            p.unlink() if p.is_file() else p.rmdir()
        xe.rmdir()
        (r / 'pull').mkdir()
        (r / 'pull/esp.tar').write_bytes(tar_bytes(members))
        sched_build(r, 'sched-017')
        bt = r / 'build/bt-9'
        bt.mkdir(parents=True)
        (bt / 'bigsurf-btusb').write_bytes(b'bridge')
        (bt / 'bigsurf-flex-connect').write_bytes(b'connect-helper')
        (bt / 'bigsurf-btctl').write_bytes(b'btctl')
        (bt / 'SHA256SUMS').write_text(f'{sha(b"bridge")}  bigsurf-btusb\n'
                                            f'{sha(b"connect-helper")}  bigsurf-flex-connect\n')
        inst = r / P.BT_INSTALLER
        inst.mkdir(parents=True)
        for n in P.BT_INSTALL_FILES:
            (inst / n).write_bytes(n.encode())
        touch = r / 'build/touch-9'
        app = touch / 'BigSurfTouchReceiver.app/Contents'
        (app / 'MacOS').mkdir(parents=True)
        (app / 'Info.plist').write_bytes(plistlib.dumps({'CFBundleExecutable': 'bigsurf-touch-receiver',
                                                         'CFBundleIdentifier': 'org.bigsurf.touch-receiver'}))
        (app / 'MacOS/bigsurf-touch-receiver').write_bytes(b'receiver')
        for name, plist in (('bigsurf-touch-keyboard', P.TOUCH_KEYBOARD_PLIST), ('bigsurf-pen-session', P.PEN_SESSION_PLIST)):
            (touch / name).write_bytes(name.encode())
            (r / plist).parent.mkdir(parents=True, exist_ok=True)
            (r / plist).write_bytes(plistlib.dumps({'Label': f'org.bigsurf.{name[len("bigsurf-"):]}', 'ProgramArguments':
                                                    [f'/Library/Application Support/BigSurf/bin/{name}']}))
        (touch / 'bigsurf-contact-probe').write_bytes(b'probe')
        lib = r / 'build/va-9/root/opt/bigsurf-va/lib'
        lib.mkdir(parents=True)
        (lib / 'libva.2.dylib').write_bytes(b'libva')
        (r / 'build/va-9/build.json').write_text(json.dumps({'files': {}}))
        (r / 'base.json').write_text(json.dumps({'schema': 1, 'name': 'provision-002', 'components': [
            {'id': 'probe', 'kind': 'probe', 'after': []},
            {'id': 'lease', 'kind': 'lease', 'after': ['probe'], 'holder': 'provision'},
            file_component('heartbeat', r, 'bin-h', b'H'),
            {'id': 'final', 'kind': 'final', 'after': ['heartbeat']},
            {'id': 'release', 'kind': 'release', 'after': ['final'], 'holder': 'provision'}]}))
        return dict(base='base.json', name='provision-003', esp_kit=kit, esp_tree='pull/esp.tar', sched='build/sched-017',
                    bt='build/bt-9', touch='build/touch-9', va='build/va-9', root=r, rules_dir='rules')

    def test_generated_manifest_holds_the_running_system_and_names_a_kext_loaded_with_another_uuid(self):
        out = self.root / 'manifest-out.json'
        out.write_text(json.dumps({'schema': 1, 'name': 'provision-002', 'components': []}))
        manifest = P.rebuild_manifest(**self.sources())
        backup = P.write_manifest(manifest, out, self.root)
        self.assertEqual(json.loads(backup.read_text())['name'], 'provision-002')
        final = P.manifest_final(manifest)
        self.assertEqual(final['esp_uuids'], {'org.bigsurf.BigSurfSched': '4FEE133F-79D2-3C18-8BF5-8712BD6BDBA9',
                                              'org.bigsurf.BigSurfXe': 'BD1916ED-6FB1-3B90-AB92-A1260CDA421C'})
        self.assertIn('--touch-build build/touch-9', manifest['derived_from']['touch'])
        loaded = P.load_manifest(out)
        fake = FakeSurface()   # the bridge is already installed (its installer runs only on a fresh system)
        bt = next(c for c in loaded['components'] if c['id'] == 'bluetooth')
        fake.files.update({f['path']: f['sha256'] for f in bt['readback']})
        fake.jobs.add('org.bigsurf.bluetooth')
        fake.showloaded = (EspUuidTests.line('org.bigsurf.BigSurfSched', '4FEE133F-79D2-3C18-8BF5-8712BD6BDBA9')
                           + EspUuidTests.line('org.bigsurf.BigSurfXe', 'BD1916ED-6FB1-3B90-AB92-A1260CDA421C'))
        self.provision(loaded, fake).run()
        fake.commands.clear()
        self.assertEqual(self.check(loaded, fake), 0, self.out)
        self.assertFalse([c for c in fake.commands if c.startswith(CheckRunningTests.WRITES)])
        fake.showloaded = fake.showloaded.replace('BD1916ED-6FB1', '6F58915F-6773')   # an older BigSurfXe boots
        self.out.clear()
        self.assertEqual(self.check(loaded, fake), 1)
        self.assertIn('differs: final', self.out[-1])
        self.assertTrue(any('ESP kext org.bigsurf.BigSurfXe loaded as' in l and 'want BD1916ED' in l for l in self.out),
                        self.out)

    def test_bundle_in_neither_the_kit_nor_the_pull_and_a_missing_build_are_refused(self):
        src = self.sources()
        (self.root / 'pull/esp.tar').write_bytes(tar_bytes([('./EFI/OC/Kexts/Other.kext/Contents/Info.plist', 'f', b'')]))
        with self.assertRaisesRegex(P.ProvisionError, 'BigSurfXe-780.kext is in neither \\S*kit78/kit/Kexts nor the '
                                                      'ESP pull \\S*pull/esp.tar'):
            P.rebuild_manifest(**src)
        with self.assertRaisesRegex(P.ProvisionError, 'missing source: --va-build build/va-gone'):
            P.rebuild_manifest(**dict(src, va='build/va-gone'))
        out = self.root / 'manifest-out.json'
        self.assertFalse(out.exists())


class BaseEntryRebuildTests(Base):
    """--rebuild-manifest regenerates the base entries (stall, wifi, btctl, ace, accel, display, metal, everyday-args)
    from named builds, so --check-running names the component whose installed copy is another build."""
    ACCEL, DISPLAY = '35E8FDE105E43FEB91751D74AC6D969C', '481A143A27EB3472AB1A98498E2415A4'
    SCHED, XE = ManifestRebuildTests.SCHED, ManifestRebuildTests.XE
    check = CheckRunningTests.check

    def auxkc(self, profile, exe, bid, uuid_hex, installed=b'signed'):
        kit = self.root / f'src/{profile}-kit'
        binary = macho(uuid_hex)
        (kit / f'{exe}.kext/Contents/MacOS').mkdir(parents=True)
        (kit / f'{exe}.kext/Contents/MacOS/{exe}').write_bytes(binary)
        (kit / f'{exe}.kext/Contents/Info.plist').write_bytes(b'info-' + exe.encode())
        (kit / 'manifest.json').write_text(json.dumps({'bundle_id': bid, 'binary_sha256': sha(binary),
                                                       'info_plist_sha256': sha(b'info-' + exe.encode())}))
        ev = self.root / f'src/{profile}-install'
        ev.mkdir()
        (ev / 'record.json').write_text(json.dumps({'action': 'install', 'exit': 0, 'binary_sha256': sha(binary)}))
        (ev / 'after.json').write_text(json.dumps({'cdhash': 'c' * 40, 'bundle_files': {
            'Contents/Info.plist': sha(b'info-' + exe.encode()), f'Contents/MacOS/{exe}': sha(installed + binary)}}))
        return f'src/{profile}-kit', f'src/{profile}-install'

    def sources(self):
        src = ManifestRebuildTests.sources(self)
        r = self.root
        stall = r / 'src/stall'
        stall.mkdir(parents=True)
        for name, data in (('bigsurf-stall', b'stall-new'), ('org.bigsurf.stall.plist', b'stall-plist')):
            (stall / name).write_bytes(data)
        wifi = r / 'src/wifi/package'
        for rel in ('install/bigsurf-wifi-install', 'bin/bigsurf-wifid', 'bin/wpa_supplicant'):
            (wifi / rel).parent.mkdir(parents=True, exist_ok=True)
            (wifi / rel).write_bytes(rel.encode())
        btctl = r / 'src/bt-other'
        btctl.mkdir()
        (btctl / 'bigsurf-btctl').write_bytes(b'btctl-other')
        ace_build(r, 'src/ace')
        metal = r / 'src/metal'
        metal.mkdir()
        (metal / 'manifest.json').write_text(json.dumps({'files': {'Contents/MacOS/BigSurfMTLDriver': sha(b'mtl'),
                                                                   P.VTDEC_DYLIB: sha(b'vt')}}))
        (r / 'src/args.txt').write_text('keepsyms=1 bigsurf-display=2  bsp-link=1 bigsurf-metal-vtdec=1\n')
        base = json.loads((r / 'base.json').read_text())
        stale = [file_component('stall', r, 'old-stall', b'stall-old'),
                 {'id': 'wifi', 'kind': 'wifi', 'after': ['probe'], 'package': 'gone', 'readback': []},
                 {'id': 'ace', 'kind': 'ace', 'after': ['probe'], 'files': []},
                 {'id': 'accel', 'kind': 'auxkc', 'after': ['probe'], 'loaded_uuid': 'OLD'},
                 {'id': 'display', 'kind': 'auxkc', 'after': ['accel'], 'loaded_uuid': 'OLD'},
                 {'id': 'metal', 'kind': 'metal', 'after': ['accel'], 'kit': 'gone'},
                 {'id': 'everyday-args', 'kind': 'boot-args', 'after': ['display', 'metal'], 'value': 'old'}]
        base['components'][2:2] = stale
        final = next(c for c in base['components'] if c['id'] == 'final')
        final.update(loaded=['accel', 'display'], after=['heartbeat', 'stall', 'wifi', 'ace', 'everyday-args'])
        (r / 'base.json').write_text(json.dumps(base))
        return dict(src, stall='src/stall', wifi='src/wifi', btctl='src/bt-other', ace='src/ace', metal='src/metal',
                    everyday_args='src/args.txt',
                    accel=self.auxkc('accel', 'BigSurfAccel', 'org.bigsurf.Accel', self.ACCEL),
                    display=self.auxkc('display', 'BigSurfDisplay', 'org.bigsurf.Display', self.DISPLAY))

    def running(self, manifest, loaded):
        """A Surface that holds the manifest: the regenerated base entries already in place as the manifest says
        (their kits are installed by tools that are not run here), the rest provisioned."""
        fake = FakeSurface()
        by = {c['id']: c for c in manifest['components']}
        for cid in ('stall', 'heartbeat', 'btctl-flex-control', 'ace', 'touch-keyboard', 'pen-session'):
            fake.files.update({f['dest']: f['sha256'] for f in by[cid]['files']})
        for cid in ('wifi', 'bluetooth'):
            fake.files.update({f['path']: f['sha256'] for f in by[cid]['readback']})
        for cid in ('accel', 'display'):
            c = by[cid]
            fake.files[f'/Library/Extensions/{c["bundle"]}/Contents/MacOS/{c["executable"]}'] = c['installed_sha256']
            fake.cdhashes[f'/Library/Extensions/{c["bundle"]}'] = c['cdhash']
            fake.aux_kc += c['bundle_id'] + '\n'
            fake.showloaded += EspUuidTests.line(c['bundle_id'], c['loaded_uuid'])
        fake.files[P.GPU_BUNDLE + '/Contents/MacOS/BigSurfMTLDriver'] = sha(b'mtl')
        fake.files[f'{P.GPU_BUNDLE}/{P.VTDEC_DYLIB}'] = sha(b'vt')
        fake.jobs.update({'org.bigsurf.stall', 'org.bigsurf.wifi', 'org.bigsurf.bluetooth', P.ACE_DAEMON,
                          'org.bigsurf.heartbeat'})
        fake.boot_args = by['everyday-args']['value']
        fake.showloaded += (EspUuidTests.line('org.bigsurf.BigSurfSched', '4FEE133F-79D2-3C18-8BF5-8712BD6BDBA9')
                            + EspUuidTests.line('org.bigsurf.BigSurfXe', 'BD1916ED-6FB1-3B90-AB92-A1260CDA421C'))
        self.provision(loaded, fake).run()
        self.out.clear()
        return fake

    def test_named_builds_replace_the_base_entries_and_a_running_copy_of_another_build_is_named(self):
        manifest = P.rebuild_manifest(**self.sources())
        by = {c['id']: c for c in manifest['components']}
        self.assertEqual(by['stall']['files'][0], {'src': 'src/stall/bigsurf-stall', 'dest': '/usr/local/libexec/'
                         'bigsurf-stall', 'mode': '755', 'sha256': sha(b'stall-new')})
        self.assertEqual(by['wifi']['readback'][0]['sha256'], sha(b'bin/bigsurf-wifid'))
        self.assertEqual(by['btctl-flex-control']['files'][0]['sha256'], sha(b'btctl-other'))
        self.assertEqual(by['bluetooth']['readback'][0]['sha256'], sha(b'bridge'))   # the bridge stays --bt-build's
        self.assertEqual((by['accel']['loaded_uuid'], by['accel']['after']),
                         ('35E8FDE1-05E4-3FEB-9175-1D74AC6D969C', ['probe']))   # the base keeps its place
        self.assertEqual(by['display']['installed_sha256'], sha(b'signed' + macho(self.DISPLAY)))
        self.assertEqual(by['metal']['kit'], 'src/metal')
        self.assertEqual(by['everyday-args']['value'], 'keepsyms=1 bigsurf-display=2 bsp-link=1 bigsurf-metal-vtdec=1')
        self.assertIn('--display-kit src/display-kit --display-install src/display-install',
                      manifest['derived_from']['display'])
        out = self.root / 'manifest-out.json'
        P.write_manifest(manifest, out, self.root)
        loaded = P.load_manifest(out)
        held = self.running(manifest, loaded)
        fake = copy.deepcopy(held)
        self.assertEqual(self.check(loaded, fake), 0, self.out)
        for change, cid, says in (
                (lambda f: f.files.update({'/usr/local/libexec/bigsurf-stall': sha(b'stall-old')}), 'stall',
                 'bigsurf-stall: '),
                (lambda f: setattr(f, 'boot_args', 'keepsyms=1 bigsurf-display=2 bigsurf-metal-vtdec=1'), 'everyday-args', 'now '),
                (lambda f: setattr(f, 'showloaded', f.showloaded.replace('481A143A-27EB', 'E8A91DCA-F1C4')), 'final',
                 'org.bigsurf.Display loaded as')):
            fake = copy.deepcopy(held)
            change(fake)
            self.assertEqual(self.check(loaded, fake), 1)
            self.assertRegex(self.out[-1], f'^differs: {cid} \\(1 of \\d+ checked differ\\)$')
            self.assertTrue(any(l.startswith(f'  {cid:16} DIFFERS:') and says in l for l in self.out), self.out)

    def test_an_install_record_of_another_binary_is_refused(self):
        src = self.sources()
        kit, ev = src['display']
        rec = json.loads((self.root / ev / 'record.json').read_text())
        (self.root / ev / 'record.json').write_text(json.dumps(dict(rec, binary_sha256=sha(b'older'))))
        with self.assertRaisesRegex(P.ProvisionError, 'src/display-install is not a successful install of '
                                                      'src/display-kit'):
            P.rebuild_manifest(**src)
        with self.assertRaisesRegex(P.ProvisionError, 'missing source: --metal-kit src/metal-gone'):
            P.rebuild_manifest(**dict(src, metal='src/metal-gone'))


def watchdog_build(root, name='build/watchdog-9'):
    """A build-watchdog.py output directory's heartbeat files (stand-ins)."""
    (root / name).mkdir(parents=True)
    (root / name / 'bigsurf-heartbeat').write_bytes(b'heartbeat')
    (root / name / 'org.bigsurf.heartbeat.plist').write_bytes(b'heartbeat-plist')
    return name


def chrome_build(root, name='build/chrome-9'):
    """A build-chrome-gpu-launcher.py output directory: the bundle and its build.json (stand-in executable)."""
    app = root / name / P.CHROME_APP / 'Contents'
    (app / 'MacOS').mkdir(parents=True)
    (app / 'Info.plist').write_bytes(plistlib.dumps({'CFBundleExecutable': 'ChromeGPULauncher',
                                                     'CFBundleIdentifier': 'org.bigsurf.chrome-gpu-launcher'}))
    (app / 'MacOS/ChromeGPULauncher').write_bytes(b'launcher')
    (root / name / 'build.json').write_text(json.dumps({'identifier': 'org.bigsurf.chrome-gpu-launcher',
                                                        'executable_sha256': sha(b'launcher'), 'cdhash': 'cc'}))
    return name


class TemplateRebuildTests(Base):
    """Repo R4 (#830): --rebuild-manifest from the tracked template (config/provision-manifest.template.json) and the
    builds that exist; a stub without a build goes, with every reference to it and whatever requires it."""

    def setUp(self):
        super().setUp()
        for rel in (P.TEMPLATE, P.DISPLAY_OVERRIDES, P.EVERYDAY_ARGS):
            (self.root / rel).parent.mkdir(parents=True, exist_ok=True)
            (shutil.copytree if (ROOT / rel).is_dir() else shutil.copyfile)(ROOT / rel, self.root / rel)

    def write(self, manifest):
        out = self.root / 'private/platform/provision-manifest.local.json'   # a fresh clone has no such directory
        P.write_manifest(manifest, out, self.root)
        return P.load_manifest(out)

    def references(self, manifest):
        return {(c['id'], key, dep) for c in manifest['components']
                for key in ('after', 'unless_done', 'if_changed', 'loaded') for dep in c.get(key, [])}

    def test_heartbeat_ace_launcher_and_overrides_from_fake_builds_pass_plan(self):
        r = self.root
        manifest = P.rebuild_manifest(P.TEMPLATE, 'local-1', root=r, heartbeat=watchdog_build(r),
                                      ace=ace_build(r, 'build/ace-9'), chrome_launcher=chrome_build(r), holder='lane-r')
        loaded = self.write(manifest)
        lines = []
        self.assertEqual(P.plan(loaded, out=lines.append, root=r), 0)
        self.assertFalse([l for l in lines if 'SOURCE PROBLEM' in l], lines)
        self.assertEqual([c['id'] for c in manifest['components']],
                         ['probe', 'updates', 'lease', 'helper', 'pmset', 'heartbeat', 'overrides', 'ace',
                          'chrome-gpu-launcher', 'opencore', 'final'])
        by = {c['id']: c for c in manifest['components']}
        self.assertEqual(by['lease']['holder'], 'lane-r')   # the caller's lease; no release step
        self.assertEqual(by['heartbeat']['files'][0], {'src': 'build/watchdog-9/bigsurf-heartbeat', 'dest':
                         '/usr/local/libexec/bigsurf-heartbeat', 'mode': '755', 'sha256': sha(b'heartbeat')})
        self.assertEqual(by['heartbeat']['launchd'], 'org.bigsurf.heartbeat')
        self.assertEqual([f['dest'] for f in by['overrides']['files']],
                         [f'{P.OVERRIDES_DEST}/DisplayVendorID-30e4/DisplayProductID-7ac',
                          f'{P.OVERRIDES_DEST}/DisplayVendorID-756e6b6e/DisplayProductID-717'])
        self.assertEqual((by['chrome-gpu-launcher']['app'], by['chrome-gpu-launcher']['cdhash']),
                         (f'/Applications/{P.CHROME_APP}', 'cc'))
        self.assertEqual(by['ace']['after'], [])   # bluetooth has no build: its reference goes
        self.assertEqual(by['opencore']['after'], ['helper'])
        self.assertEqual(by['opencore']['builds'], P.opencore_builds())
        final = by['final']
        self.assertEqual((final['running'], final['gui_agents'], final['loaded'], final['sysctl'], final['esp_uuids']),
                         (['org.bigsurf.heartbeat', 'org.bigsurf.aced'], ['org.bigsurf.ace'], [],
                          {'kern.bigsurf_watchdog.status': 'mode=armed'}, {}))
        self.assertIn('--heartbeat-build build/watchdog-9', manifest['derived_from']['heartbeat'])

    def test_a_dropped_component_takes_its_references_and_what_requires_it(self):
        r = self.root
        (r / 'src/metal').mkdir(parents=True)
        (r / 'src/metal/manifest.json').write_text(json.dumps({'files': {P.VTDEC_DYLIB: sha(b'vt')}}))
        manifest = P.rebuild_manifest(P.TEMPLATE, 'local-2', root=r, heartbeat=watchdog_build(r), metal='src/metal')
        ids = {c['id'] for c in manifest['components']}
        for cid in ('accel', 'display', 'metal', 'inert-args', 'reboot-inert', 'everyday-args', 'amfi',
                    'reboot-everyday'):
            self.assertNotIn(cid, ids)   # metal requires accel, which has no kit; amfi guards only everyday-args
        self.assertFalse({ref for ref in self.references(manifest) if ref[2] not in ids})
        self.assertIn('metal', manifest['derived_from']['dropped'])
        self.write(manifest)

        accel = BaseEntryRebuildTests.auxkc(self, 'accel', 'BigSurfAccel', 'org.bigsurf.Accel', BaseEntryRebuildTests.ACCEL)
        display = BaseEntryRebuildTests.auxkc(self, 'display', 'BigSurfDisplay', 'org.bigsurf.Display',
                                              BaseEntryRebuildTests.DISPLAY)
        manifest = P.rebuild_manifest(P.TEMPLATE, 'local-3', root=r, accel=accel, display=display)
        by = {c['id']: c for c in manifest['components']}
        self.assertTrue({'inert-args', 'reboot-inert', 'accel', 'display', 'everyday-args', 'reboot-everyday'} <= set(by))
        self.assertNotIn('metal', by)
        self.assertEqual(by['everyday-args']['after'], ['display', 'amfi'])
        self.assertEqual((by['amfi']['kind'], by['amfi']['after']), ('amfi', ['probe']))
        self.assertEqual(by['everyday-args']['value'], (ROOT / P.EVERYDAY_ARGS).read_text().strip())
        self.assertNotIn('metal', by['reboot-everyday']['if_changed'])
        self.assertEqual(by['final']['loaded'], ['accel', 'display'])
        self.assertNotIn('org.bigsurf.heartbeat', by['final']['running'])
        self.write(manifest)

    def test_a_sched_build_brings_the_guard_step_and_its_reboot_before_final(self):
        """#894: tools/bigsurf.py install sched generates its manifest with rebuild_manifest(TEMPLATE, sched=BUILD)
        (PROVISION_BUILDS), as full provisioning does: both get sched-guard after sched (and after the everyday
        reboot when there is one) and its reboot before final; without a sched build both go."""
        r = self.root
        sched = sched_build(r)
        by = {c['id']: c for c in P.rebuild_manifest(P.TEMPLATE, 'local-4', root=r, sched=sched)['components']}
        self.assertEqual(by['sched-guard']['after'], ['sched'])
        self.assertEqual((by['reboot-sched-guard']['after'], by['reboot-sched-guard']['if_changed']),
                         (['sched-guard'], ['sched-guard']))
        self.assertIn('reboot-sched-guard', by['final']['after'])
        loaded = self.write(P.rebuild_manifest(P.TEMPLATE, 'local-4', root=r, sched=sched))
        ids = [c['id'] for c in loaded['ordered']]
        self.assertLess(ids.index('sched'), ids.index('sched-guard'))
        self.assertLess(ids.index('reboot-sched-guard'), ids.index('final'))

        fake = FakeSurface()   # the device path's own entries, on the Surface itself: armed, then the owner reboots
        fake.sched_guard, fake.sched_kext_guard = None, 'guard=absent (bigsurf-sched guard reset writes clean:0)'
        fake.local = lambda argv, timeout=0: (3, 'owner: reboot.') if list(map(str, argv[3:])) == ['reboot'] else (0, '')
        steps = [{'id': 'probe', 'kind': 'probe', 'after': []}, by['sched'], by['sched-guard'], by['reboot-sched-guard']]
        with self.assertRaises(P.OwnerReboot):
            P.Provision(self.manifest(steps), fake, self.state, {'user': fake.user, 'on_device': True},
                        tool_root=r, say=self.out.append).run()
        self.assertEqual(fake.sched_guard, 'clean:0')

        accel = BaseEntryRebuildTests.auxkc(self, 'accel', 'BigSurfAccel', 'org.bigsurf.Accel', BaseEntryRebuildTests.ACCEL)
        display = BaseEntryRebuildTests.auxkc(self, 'display', 'BigSurfDisplay', 'org.bigsurf.Display',
                                              BaseEntryRebuildTests.DISPLAY)
        full = self.write(P.rebuild_manifest(P.TEMPLATE, 'local-5', root=r, sched=sched, accel=accel, display=display))
        ids = [c['id'] for c in full['ordered']]
        self.assertLess(ids.index('reboot-everyday'), ids.index('sched-guard'))   # armed with the everyday kext loaded
        none = {c['id'] for c in P.rebuild_manifest(P.TEMPLATE, 'local-6', root=r, accel=accel, display=display)['components']}
        self.assertFalse({'sched-guard', 'reboot-sched-guard'} & none)

    def test_the_tracked_template_holds_no_hash_and_no_home_path(self):
        text = (ROOT / P.TEMPLATE).read_text()
        for pattern in (r'\b[0-9a-fA-F]{40}\b', r'\b[0-9a-fA-F]{64}\b',
                        r'[0-9A-Fa-f]{8}-[0-9A-Fa-f]{4}-[0-9A-Fa-f]{4}-[0-9A-Fa-f]{4}-[0-9A-Fa-f]{12}'):
            self.assertIsNone(re.search(pattern, text), pattern)
        self.assertIsNone(P.HOME_LITERAL.search(text))


class OnDeviceTests(Base):
    """Repo R1 (#827): on the Surface itself (the access file says on_device) the reboot step is left to the owner:
    surface.py reboot exits 3, the step stays pending with its old boot session, and the rerun after the owner's
    reboot resumes past it. Wi-Fi restarts need no LAN alias there."""

    def device_surface(self):
        fake = FakeSurface()
        fake.reboots_asked = 0
        real_local = fake.local

        def local(argv, timeout=0):
            if Path(str(argv[2])).name == 'surface.py' and list(map(str, argv[3:])) == ['reboot']:
                fake.commands.append('reboot')
                fake.reboots_asked += 1
                return 3, 'owner: reboot.'
            return real_local(argv, timeout)
        fake.local = local
        return fake

    def device_provision(self, fake):
        return P.Provision(self.manifest(self.standard()), fake, self.state, {'user': fake.user, 'on_device': True},
                           tool_root=self.root, say=self.out.append)

    def steps(self):
        return json.loads((self.state / 'state.json').read_text())['steps']

    def test_the_reboot_waits_for_the_owner_and_resumes_after_it(self):
        fake = self.device_surface()
        with self.assertRaises(P.OwnerReboot):
            self.device_provision(fake).run()
        steps = self.steps()
        self.assertEqual((steps['reboot']['status'], steps['reboot']['old_boot']), ('pending', 'BOOT-1'))
        self.assertNotIn('c', steps)
        self.assertEqual(fake.boot, 'BOOT-1')
        # A rerun before the owner rebooted asks again and goes no further.
        with self.assertRaises(P.OwnerReboot):
            self.device_provision(fake).run()
        self.assertEqual((fake.reboots_asked, self.steps()['reboot']['status']), (2, 'pending'))
        self.assertNotIn('c', self.steps())
        fake.boot = 'BOOT-2'   # the owner's reboot
        fake.commands.clear()
        self.device_provision(fake).run()
        steps = self.steps()
        self.assertEqual({s['status'] for s in steps.values()}, {'applied'})
        self.assertEqual(fake.reboots_asked, 2)
        self.assertIn('wait', fake.commands)
        self.assertTrue(any(c.endswith('/usr/local/libexec/bin-c') for c in fake.commands))

    def test_a_reboot_refused_for_another_reason_is_a_failure(self):
        fake = self.device_surface()
        fake.local = lambda argv, timeout=0: (1, 'surface: not rebooting: Boot0080 is missing') \
            if list(map(str, argv[3:])) == ['reboot'] else FakeSurface.local(fake, argv, timeout)
        with self.assertRaises(P.ProvisionError) as caught:
            self.device_provision(fake).run()
        self.assertNotIsInstance(caught.exception, P.OwnerReboot)
        self.assertEqual(self.steps()['reboot']['status'], 'failed')

    def test_wifi_restart_needs_no_lan_alias_on_the_device(self):
        fake = FakeSurface()
        fake.target = 'newowner@localhost'
        wifi = {'id': 'wifi', 'network_restart': True}
        off = P.Provision(self.manifest(self.standard()), fake, self.state, {'user': fake.user})
        with self.assertRaisesRegex(P.ProvisionError, 'LAN alias'):
            off.check_network_alias(wifi)
        self.device_provision(fake).check_network_alias(wifi)

    def test_main_on_the_device_defaults_the_host_and_exits_3_at_the_reboot(self):
        manifest = self.root / 'manifest.json'
        manifest.write_text(json.dumps({'schema': 1, 'name': 't', 'components': [
            {'id': 'probe', 'kind': 'probe', 'after': [], 'csr': '%7f%02%00%00'},
            {'id': 'lease', 'kind': 'lease', 'after': ['probe'], 'holder': 'provision'},
            {'id': 'args', 'kind': 'boot-args', 'after': ['lease'], 'value': 'keepsyms=1'},
            {'id': 'reboot', 'kind': 'reboot', 'after': ['args'], 'if_changed': ['args']},
            {'id': 'release', 'kind': 'release', 'after': ['reboot'], 'holder': 'provision'}]}))
        access = self.root / 'access.json'
        access.write_text(json.dumps({'user': 'newowner', 'host': 'localhost', 'on_device': True,
                                      'sudo_password': 'pw'}))
        fake = self.device_surface()
        hosts = []

        def host(target, password, log=None):
            hosts.append(target)
            return fake
        err = io.StringIO()
        with mock.patch.object(P, 'ACCESS', access), mock.patch.object(P, 'STATE_BASE', self.root / 'prov'), \
                mock.patch.object(P, 'Host', host), contextlib.redirect_stdout(io.StringIO()), \
                contextlib.redirect_stderr(err):
            self.assertEqual(P.main(['--manifest', str(manifest)]), 3)
        self.assertEqual(hosts, ['newowner@localhost'])
        self.assertIn('owner: reboot', err.getvalue())
        # Off the device the host stays required.
        access.write_text(json.dumps({'user': 'newowner', 'host': 'surface-x', 'sudo_password': 'pw'}))
        with mock.patch.object(P, 'ACCESS', access), contextlib.redirect_stderr(io.StringIO()), \
                self.assertRaises(SystemExit):
            P.main(['--manifest', str(manifest)])


if __name__ == '__main__':
    unittest.main()
