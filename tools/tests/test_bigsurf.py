#!/usr/bin/env python3
"""Repo R1 (#827): tools/bigsurf.py bootstrap and doctor against a fake device root.

The device is a double (FakeDevice): its NVRAM boot-path, boot session, a loopback ssh that reaches this boot only
once the user's key is in the fake home's authorized_keys, sudo with one password, and an ESP tree it "pulls" from
a directory. The checkout is a temporary root; tools/surface.py is the real module with its private paths pointed
there. Nothing contacts a machine."""
import contextlib
import importlib.util
import io
import json
import os
from pathlib import Path
import plistlib
import stat
import sys
import tempfile
from unittest import mock
import unittest

ROOT = Path(__file__).resolve().parents[2]
ESP_GUID = '0F0E0D0C-0B0A-4908-8706-050403020100'
INTERNAL_PATH = (f'PciRoot(0x0)/Pci(0x1C,0x0)/Pci(0x0,0x0)/NVMe(0x1,00-00-00-00-00-00-00-01)/'
                 f'HD(1,GPT,{ESP_GUID},0x28,0x64000)/\\EFI\\OC\\OpenCore.efi%00')
IDENTITY = {'SystemProductName': 'iMac20,1', 'SystemSerialNumber': 'TESTSERIAL01', 'MLB': 'TESTMLB000000001',
            'SystemUUID': '00000000-0000-4000-8000-000000000001', 'ROM': b'\x02\x00\x00\x00\x00\x01'}


def load(name, path):
    spec = importlib.util.spec_from_file_location(name, path)
    module = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(module)
    return module


def esp_tree(root, identity=IDENTITY):
    oc = root / 'EFI/OC'
    (oc / 'Kexts/Lilu.kext/Contents').mkdir(parents=True)
    (oc / 'Kexts/Lilu.kext/Contents/Info.plist').write_bytes(b'<plist/>')
    config = {'Kernel': {'Add': [{'BundlePath': 'Lilu.kext', 'Enabled': True}]},
              'PlatformInfo': {'Generic': {**identity, 'SpoofVendor': True}}}
    (oc / 'config.plist').write_bytes(plistlib.dumps(config))
    return root


class QuietHibernate:
    """surface.SurfaceHibernate on a disarmed Surface (installs are gated on hibernation, #681); without it the
    install would read the host's own pmset and nvram."""
    def read_state(self):
        return None

    def text(self, command):
        return {'pmset -g custom': 'AC Power:\n hibernatemode 0\n sleep 0\n',
                'pmset -g': 'System-wide power settings:\n SleepDisabled 1\n'}.get(command)


class FakeDevice:
    def __init__(self, home, esp, surface, password='right', boot_path=INTERNAL_PATH):
        self.home_dir, self.esp, self.surface, self.password = home, esp, surface, password
        self.boot_path_value = boot_path
        self.boot = 'BOOT-1'
        self.answers = []          # passwords typed at the prompt, in order
        self.asked = 0
        self.helpers = 0
        self.pulls = []
        self.keys_made = []

    def user(self):
        return 'owner'

    def home(self):
        return self.home_dir

    def nvram(self, name):
        if name == self.surface.BOOT_PATH_VAR and self.boot_path_value:
            return f'{name}\t{self.boot_path_value}\n'
        return None

    def boot_session(self):
        return self.boot

    def loopback_session(self, user):
        pub = self.home_dir / '.ssh/id_ed25519.pub'
        auth = self.home_dir / '.ssh/authorized_keys'
        if pub.exists() and auth.exists() and pub.read_text().strip() in auth.read_text().splitlines():
            return self.boot
        return None

    def ssh_keygen(self, path):
        self.keys_made.append(path)
        Path(path).write_text('PRIVATE\n')
        Path(str(path) + '.pub').write_text('ssh-ed25519 AAAATEST bigsurf-loopback\n')

    def sudo_ok(self, password):
        return password == self.password

    def ask_password(self, user):
        self.asked += 1
        return self.answers.pop(0) if self.answers else ''

    def install_helper(self, surface):
        assert json.loads(surface.ACCESS.read_text())['on_device'] is True   # the helper install reads it
        self.helpers += 1

    def pull_esp(self, surface, dest):
        self.pulls.append(dest)
        dest = Path(dest)
        dest.mkdir(parents=True, exist_ok=False)
        import shutil
        shutil.copytree(self.esp / 'EFI', dest / 'EFI')
        return dest

    def path_exists(self, path):
        return path == self.surface.HELPER and self.helpers > 0

    def toolchain_run(self, argv, **kwargs):
        return {'/usr/bin/xcode-select': '/Library/Developer/CommandLineTools\n',
                'clang': 'Apple clang version 17.0.0 (clang-1700.0.13.5)\nTarget: x86_64-apple-darwin25.7.0\n',
                '--show-sdk-path': str(self.home_dir) + '\n', '--show-sdk-version': '26.4\n',
                '--show-sdk-build-version': '25E241\n'}[argv[0] if argv[0] != '/usr/bin/xcrun' else
                                                       argv[1] if argv[1] == 'clang' else argv[3]]

    def command(self, argv):
        return {'/usr/bin/uname': 'x86_64', '/usr/bin/xcode-select': '/Library/Developer/CommandLineTools'}.get(
            argv[0])


class Bootstrap(unittest.TestCase):
    def setUp(self):
        self.tmp = tempfile.TemporaryDirectory()
        self.root = Path(self.tmp.name) / 'clone'
        (self.root / 'tools').mkdir(parents=True)
        os.symlink('AGENTS.md', self.root / 'CLAUDE.md')
        import shutil
        shutil.copytree(ROOT / 'config', self.root / 'config')
        shutil.copy2(ROOT / 'refs.lock', self.root / 'refs.lock')   # doctor reads the xe build's pins (no refs/)
        self.home = Path(self.tmp.name) / 'home'
        self.home.mkdir()
        self.b = load('bigsurf_under_test', ROOT / 'tools/bigsurf.py')
        self.s = load('surface_for_bigsurf', ROOT / 'tools/surface.py')
        self.s.ACCESS = self.root / 'private/surface-access.json'
        self.s.BASELINE = self.root / 'private/baseline'
        patcher = mock.patch.object(self.b, 'ROOT', self.root)
        patcher.start()
        self.addCleanup(patcher.stop)
        self.device = FakeDevice(self.home, esp_tree(Path(self.tmp.name) / 'esp'), self.s)
        self.device.answers = ['right']

    def tearDown(self):
        self.tmp.cleanup()

    def bootstrap(self):
        with contextlib.redirect_stdout(io.StringIO()) as out, contextlib.redirect_stderr(io.StringIO()):
            rc = self.b.bootstrap(self.device, self.s)
        return rc, out.getvalue()

    def doctor(self):
        with contextlib.redirect_stdout(io.StringIO()) as out:
            rc = self.b.doctor(self.device, self.s)
        return rc, out.getvalue()

    def test_a_fresh_clone_bootstraps(self):
        rc, out = self.bootstrap()
        self.assertEqual(rc, 0)
        access = json.loads(self.s.ACCESS.read_text())
        self.assertEqual(access, {'user': 'owner', 'host': 'localhost', 'on_device': True, 'sudo_password': 'right',
                                  'internal_disk': {'esp': ESP_GUID}})
        self.assertEqual(stat.S_IMODE(self.s.ACCESS.stat().st_mode), 0o600)
        self.assertNotIn('right', out)
        # The loopback key was made and authorized; the helper installed once.
        self.assertEqual(len(self.device.keys_made), 1)
        self.assertEqual(self.device.helpers, 1)
        # The base kit is the booted ESP's config and kexts.
        kit = self.s.BASELINE
        self.assertEqual((kit / 'config.plist').read_bytes(), (self.device.esp / 'EFI/OC/config.plist').read_bytes())
        self.assertTrue((kit / 'Kexts/Lilu.kext/Contents/Info.plist').is_file())
        meta = json.loads((kit / 'kit.json').read_text())
        self.assertEqual((meta['holder'], meta['risk']), ('bootstrap', 'attended'))
        self.s.load_kit(kit)
        smbios = self.root / 'private/smbios.plist'
        self.assertEqual(plistlib.loads(smbios.read_bytes()), IDENTITY)
        self.assertEqual(stat.S_IMODE(smbios.stat().st_mode), 0o600)
        for secret in ('TESTSERIAL01', 'TESTMLB000000001', IDENTITY['SystemUUID']):
            self.assertNotIn(secret, out)
        self.assertEqual(self.doctor()[0], 0)

    def test_a_rerun_keeps_everything_and_asks_nothing(self):
        self.bootstrap()
        before = {p: p.read_bytes() for p in (self.root / 'private').rglob('*') if p.is_file()}
        self.device.asked = 0
        rc, out = self.bootstrap()
        self.assertEqual((rc, self.device.asked, len(self.device.pulls)), (0, 0, 1))
        after = {p: p.read_bytes() for p in (self.root / 'private').rglob('*') if p.is_file()}
        self.assertEqual(after, before)
        self.assertIn('kept private/baseline', out)

    def test_the_development_macs_access_file_is_refused(self):
        self.s.ACCESS.parent.mkdir(parents=True)
        self.s.ACCESS.write_text(json.dumps({'user': 'u', 'host': 'surface-x', 'sudo_password': 'pw'}))
        with self.assertRaisesRegex(self.b.Failure, 'another machine'):
            self.bootstrap()
        self.assertEqual(json.loads(self.s.ACCESS.read_text())['host'], 'surface-x')
        self.assertEqual((self.device.helpers, self.device.pulls), (0, []))

    def test_a_machine_not_booted_through_opencore_is_refused_before_any_write(self):
        self.device.boot_path_value = None
        with self.assertRaisesRegex(self.b.Failure, 'not booted through OpenCore'):
            self.bootstrap()
        self.assertFalse((self.root / 'private').exists())

    def test_a_wrong_password_writes_nothing(self):
        self.device.answers = ['wrong', 'wrong', 'wrong']
        with self.assertRaisesRegex(self.b.Failure, 'three times'):
            self.bootstrap()
        self.assertFalse(self.s.ACCESS.exists())
        self.assertEqual(self.device.helpers, 0)

    def test_an_identity_that_differs_from_the_esp_is_left_alone(self):
        smbios = self.root / 'private/smbios.plist'
        smbios.parent.mkdir(parents=True)
        other = plistlib.dumps({**IDENTITY, 'SystemSerialNumber': 'OTHERSERIAL1'})
        smbios.write_bytes(other)
        with self.assertRaisesRegex(self.b.Failure, 'differs from the identity'):
            self.bootstrap()
        self.assertEqual(smbios.read_bytes(), other)

    def test_an_identity_switch_names_the_identity_file_the_esp_carries_and_no_value(self):
        # Platform ID2: the ESP was switched to private/identity/new.plist while smbios.plist still holds the old one
        smbios = self.root / 'private/smbios.plist'
        (self.root / 'private/identity').mkdir(parents=True)
        old = {**IDENTITY, 'SystemProductName': 'OldModel1,1', 'SystemSerialNumber': 'OTHERSERIAL1',
               'SystemUUID': '00000000-0000-4000-8000-000000000009'}
        smbios.write_bytes(plistlib.dumps(old))
        (self.root / 'private/identity/new.plist').write_bytes(plistlib.dumps(IDENTITY))
        with self.assertRaises(self.b.Failure) as caught:
            self.bootstrap()
        message = str(caught.exception)
        self.assertIn('SystemProductName, SystemSerialNumber, SystemUUID', message)
        self.assertIn('private/identity/new.plist', message)
        for value in ('OTHERSERIAL1', IDENTITY['SystemSerialNumber'], IDENTITY['MLB'], IDENTITY['SystemUUID'],
                      old['SystemUUID']):
            self.assertNotIn(value, message)
        self.assertEqual(plistlib.loads(smbios.read_bytes()), old)

    def test_doctor_names_what_is_missing(self):
        rc, out = self.doctor()
        self.assertEqual(rc, 1)
        self.assertIn('MISSING  access file', out)
        self.bootstrap()
        import shutil
        shutil.rmtree(self.s.BASELINE)
        rc, out = self.doctor()
        self.assertEqual(rc, 1)
        self.assertIn('MISSING  base kit', out)

    def test_doctor_reports_a_scheduler_guard_without_a_record(self):
        """#894: on the device, a loaded BigSurfSched whose guard has no record is a problem line."""
        self.bootstrap()
        self.assertEqual(self.doctor()[0], 0)   # no BigSurfSched loaded: no line
        command = self.device.command
        self.device.command = lambda argv: ('guard=absent (bigsurf-sched guard reset writes clean:0)'
                                            if argv[-1] == 'kern.bigsurf_sched.guard' else command(argv))
        rc, out = self.doctor()
        self.assertEqual(rc, 1)
        self.assertIn('MISSING  scheduler guard: scheduler off: its boot guard has no record', out)



def tarball(path, top, entries):
    """A gzip tar with one top directory; ENTRIES maps a relative name to bytes, ('link', target) or None (dir)."""
    import tarfile
    with tarfile.open(path, 'w:gz') as archive:
        for name, value in [(None, None)] + list(entries.items()):
            info = tarfile.TarInfo(top if name is None else f'{top}/{name}')
            if name is None or value is None:
                info.type, info.mode = tarfile.DIRTYPE, 0o755
                archive.addfile(info)
            elif isinstance(value, tuple):
                info.type, info.linkname = tarfile.SYMTYPE, value[1]
                archive.addfile(info)
            else:
                info.size, info.mode = len(value), 0o755 if name.endswith('.sh') else 0o644
                archive.addfile(info, io.BytesIO(value))
    import hashlib
    return hashlib.sha256(Path(path).read_bytes()).hexdigest()


class Inputs(unittest.TestCase):
    """Repo R2 (#828): bigsurf.py fetch places pinned files from caches (or a download double), refuses any other
    hash, and unpacks source archives the way the build scripts read them; build names its output by commit and
    builder and records its inputs."""

    def setUp(self):
        import hashlib
        self.tmp = tempfile.TemporaryDirectory()
        self.root = Path(self.tmp.name) / 'clone'
        (self.root / 'config').mkdir(parents=True)
        self.cache = Path(self.tmp.name) / 'cache'
        (self.cache / 'src-archive').mkdir(parents=True)
        self.src_sha = tarball(self.cache / 'src-archive/Src.tar.gz', 'org-Src-abc123', {
            'Headers': None, 'Headers/a.h': b'int a;\n', 'Headers/link.h': ('link', 'a.h'),
            'tools/run.sh': b'#!/bin/sh\n', 'Sdk': None, 'Sdk/s.h': b'int s;\n', 'LICENSE.txt': b'L\n'})
        (self.cache / 'Plain.efi').write_bytes(b'EFI')
        self.plain_sha = hashlib.sha256(b'EFI').hexdigest()
        self.write_lock()
        self.b = load('bigsurf_inputs', ROOT / 'tools/bigsurf.py')
        patcher = mock.patch.object(self.b, 'ROOT', self.root)
        patcher.start()
        self.addCleanup(patcher.stop)

    def tearDown(self):
        self.tmp.cleanup()

    def write_lock(self, src_sha=None):
        rows = [('src', 'downloads/src-archive/Src.tar.gz', src_sha or self.src_sha,
                 'https://example.invalid/Src.tar.gz', 'tar:build/deps/Src'),
                ('sdk', 'downloads/src-archive/Src.tar.gz', src_sha or self.src_sha,
                 'https://example.invalid/Src.tar.gz', 'tar:build/deps/SdkOnly:Sdk/,LICENSE.txt'),
                ('plain', 'downloads/Plain.efi', self.plain_sha, 'https://example.invalid/Plain.efi', '-')]
        (self.root / 'config/inputs.lock').write_text('# test lock\n' + ''.join('\t'.join(r) + '\n' for r in rows))
        (self.root / 'config/components.json').write_text(json.dumps({
            'boot_kc': {'device': '/nonexistent/BootKernelExtensions.kc', 'capture': 'private/kc'},
            'components': {'demo': {'sources': ['src'], 'build': ['tools/build-demo.py', '--output', '{output}',
                                                                    '--deps', '{unpacked:src}'],
                                    'inputs': ['src', 'plain'], 'products': ['demo.bin'],
                                    'install': {}, 'reboots': 0}}}))

    def fetch(self, *ids, caches=None, network=False, fetcher=None):
        with contextlib.redirect_stdout(io.StringIO()) as out:
            self.b.fetch(ids, [self.cache] if caches is None else caches, network=network, fetcher=fetcher)
        return out.getvalue()

    def test_fetch_from_a_cache_places_and_unpacks_every_input(self):
        out = self.fetch('demo', 'sdk')
        self.assertIn('from cache', out)
        src = self.root / 'build/deps/Src'
        self.assertEqual((src / 'Headers/a.h').read_bytes(), b'int a;\n')
        self.assertEqual(os.readlink(src / 'Headers/link.h'), 'a.h')
        self.assertTrue(os.access(src / 'tools/run.sh', os.X_OK))
        only = self.root / 'build/deps/SdkOnly'
        self.assertEqual(sorted(str(p.relative_to(only)) for p in only.rglob('*')),
                         ['LICENSE.txt', 'Sdk', 'Sdk/s.h'])
        self.assertEqual((self.root / 'downloads/Plain.efi').read_bytes(), b'EFI')
        # A second fetch finds everything in place and changes nothing.
        out = self.fetch('demo', 'sdk', caches=[])
        self.assertIn('already unpacked', out)

    def test_a_file_with_another_hash_is_refused_and_kept(self):
        target = self.root / 'downloads/Plain.efi'
        target.parent.mkdir(parents=True)
        target.write_bytes(b'OTHER')
        with self.assertRaisesRegex(self.b.Failure, 'another sha256'):
            self.fetch('plain')
        self.assertEqual(target.read_bytes(), b'OTHER')

    def test_no_cache_hit_and_no_network_is_refused(self):
        with self.assertRaisesRegex(self.b.Failure, 'no-network'):
            self.fetch('plain', caches=[])
        self.assertFalse((self.root / 'downloads/Plain.efi').exists())

    def test_a_download_with_the_wrong_bytes_is_not_kept(self):
        urls = []

        class Wrong(self.b.Fetcher):
            def download(inner, url, target):
                urls.append(url)
                Path(target).write_bytes(b'TAMPERED')
        with self.assertRaisesRegex(self.b.Failure, 'not the pinned'):
            self.fetch('plain', fetcher=Wrong([], True))
        self.assertEqual(urls, ['https://example.invalid/Plain.efi'])
        self.assertEqual(list((self.root / 'downloads').iterdir()), [])

    def test_an_existing_tree_is_verified_or_refused(self):
        self.fetch('src')
        Path(self.b.stamp_path(self.b.lock_rows()['src'])).unlink()
        self.assertIn('verified against', self.fetch('src'))
        Path(self.b.stamp_path(self.b.lock_rows()['src'])).unlink()
        (self.root / 'build/deps/Src/Headers/a.h').write_bytes(b'changed\n')
        with self.assertRaisesRegex(self.b.Failure, 'differs from'):
            self.fetch('src')

    def zip_row(self, members):
        import hashlib
        import zipfile
        path = self.cache / 'OpenCore.zip'
        with zipfile.ZipFile(path, 'w') as z:
            for name, (data, mode) in members.items():
                info = zipfile.ZipInfo(name)
                info.external_attr = mode << 16
                z.writestr(info, data)
        sha = hashlib.sha256(path.read_bytes()).hexdigest()
        with open(self.root / 'config/inputs.lock', 'a') as lock:
            lock.write('\t'.join(('oc', 'downloads/OpenCore.zip', sha, 'https://example.invalid/oc.zip',
                                  'zip:build/oc')) + '\n')

    def test_a_zip_unpacks_with_its_modes_and_is_verified_after(self):
        self.zip_row({'Utilities/ocvalidate/ocvalidate': (b'#!/bin/sh\n', 0o100755),
                      'Docs/Changelog.md': (b'log\n', 0o100644), 'X64/EFI/OC/Kexts/': (b'', 0o40755)})
        self.fetch('oc')
        self.assertTrue((self.root / 'build/oc/X64/EFI/OC/Kexts').is_dir())
        tool = self.root / 'build/oc/Utilities/ocvalidate/ocvalidate'
        self.assertTrue(os.access(tool, os.X_OK))
        self.assertFalse(os.access(self.root / 'build/oc/Docs/Changelog.md', os.X_OK))
        Path(self.b.stamp_path(self.b.lock_rows()['oc'])).unlink()
        self.assertIn('verified against', self.fetch('oc'))
        Path(self.b.stamp_path(self.b.lock_rows()['oc'])).unlink()
        tool.write_bytes(b'changed\n')
        with self.assertRaisesRegex(self.b.Failure, 'differs from'):
            self.fetch('oc')

    def test_a_zip_member_leaving_the_tree_is_refused(self):
        self.zip_row({'../outside': (b'x', 0o100644)})
        with self.assertRaisesRegex(self.b.Failure, 'unsafe archive member'):
            self.fetch('oc')
        self.assertFalse((self.root / 'build/oc').exists())

    def test_an_archive_link_leaving_the_tree_is_refused(self):
        sha = tarball(self.cache / 'src-archive/Src.tar.gz', 'top', {'evil': ('link', '../../outside')})
        self.write_lock(sha)
        with self.assertRaisesRegex(self.b.Failure, 'leaves the tree'):
            self.fetch('src')
        self.assertFalse((self.root / 'build/deps/Src').exists())

    def test_build_names_the_output_by_commit_and_records_its_inputs(self):
        import subprocess
        (self.root / 'tools').mkdir()
        (self.root / 'src').mkdir()
        (self.root / 'src/demo.c').write_text('int main(void){return 0;}\n')
        (self.root / 'tools/build-demo.py').write_text(
            'import argparse, pathlib\np = argparse.ArgumentParser()\np.add_argument("--output")\n'
            'p.add_argument("--deps")\na = p.parse_args()\nout = pathlib.Path(a.output)\nout.mkdir()\n'
            '(out / "demo.bin").write_bytes((pathlib.Path(a.deps) / "Headers/a.h").read_bytes())\n')
        (self.root / '.gitignore').write_text('/build/\n/downloads/\n/private/\n')
        for argv in (['init', '-q'], ['add', '.'], ['-c', 'user.name=t', '-c', 'user.email=t@t', 'commit', '-qm', 'x']):
            subprocess.run(['git', '-C', str(self.root), *argv], check=True, capture_output=True)
        with self.assertRaisesRegex(self.b.Failure, 'fetch demo'):
            self.b.build('demo', on_device=False)
        self.fetch('demo')
        commit = subprocess.run(['git', '-C', str(self.root), 'rev-parse', '--short=8', 'HEAD'],
                                capture_output=True, text=True).stdout.strip()
        with contextlib.redirect_stdout(io.StringIO()):
            self.assertEqual(self.b.build('demo', on_device=False), 0)
        output = self.root / 'build' / f'demo-{commit}-mac'
        record = json.loads((output / 'bigsurf-build.json').read_text())
        self.assertEqual(record['inputs'], {'src': self.src_sha, 'plain': self.plain_sha})
        self.assertFalse(record['dirty'])
        self.assertEqual((output / 'demo.bin').read_bytes(), b'int a;\n')
        with contextlib.redirect_stdout(io.StringIO()) as out:
            self.b.build('demo', on_device=False)
        self.assertIn('already built', out.getvalue())
        (self.root / 'src/demo.c').write_text('changed\n')
        with contextlib.redirect_stdout(io.StringIO()):
            self.b.build('demo', on_device=False)
        self.assertEqual(len(list((self.root / 'build').glob(f'demo-{commit}-mac-dirty-*/demo.bin'))), 1)

    def test_a_build_of_several_commands_reads_another_components_build_of_this_commit(self):
        import subprocess
        (self.root / 'tools').mkdir()
        (self.root / 'src').mkdir()
        (self.root / 'src/demo.c').write_text('int main(void){return 0;}\n')
        (self.root / 'tools/build-demo.py').write_text(
            'import argparse, pathlib\np = argparse.ArgumentParser()\np.add_argument("--output")\n'
            'p.add_argument("--deps")\na = p.parse_args()\nout = pathlib.Path(a.output)\nout.mkdir()\n'
            '(out / "demo.bin").write_bytes((pathlib.Path(a.deps) / "Headers/a.h").read_bytes())\n')
        (self.root / 'tools/build-step.py').write_text(
            'import argparse, pathlib\np = argparse.ArgumentParser()\np.add_argument("--output")\n'
            'p.add_argument("--take")\na = p.parse_args()\nout = pathlib.Path(a.output)\nout.mkdir()\n'
            '(out / "x").write_bytes(pathlib.Path(a.take).read_bytes())\n')
        comps = json.loads((self.root / 'config/components.json').read_text())
        comps['components']['pair'] = {
            'sources': ['src'], 'build': [['tools/build-step.py', '--output', '{output}/a', '--take', '{build:demo}/demo.bin'],
                                          ['tools/build-step.py', '--output', '{output}/b', '--take', '{output}/a/x']],
            'inputs': [], 'products': ['a/x', 'b/x'], 'install': {}, 'reboots': 0}
        (self.root / 'config/components.json').write_text(json.dumps(comps))
        (self.root / '.gitignore').write_text('/build/\n/downloads/\n/private/\n')
        for argv in (['init', '-q'], ['add', '.'], ['-c', 'user.name=t', '-c', 'user.email=t@t', 'commit', '-qm', 'x']):
            subprocess.run(['git', '-C', str(self.root), *argv], check=True, capture_output=True)
        commit = subprocess.run(['git', '-C', str(self.root), 'rev-parse', '--short=8', 'HEAD'],
                                capture_output=True, text=True).stdout.strip()
        with self.assertRaisesRegex(self.b.Failure, 'build demo first'):
            self.b.build('pair', on_device=False)
        self.fetch('demo')
        output = self.root / 'build' / f'pair-{commit}-mac'
        (output / 'a').mkdir(parents=True)   # what a cut-off build leaves: no bigsurf-build.json
        with contextlib.redirect_stdout(io.StringIO()) as out:
            self.assertEqual(self.b.build('demo', on_device=False), 0)
            self.assertEqual(self.b.build('pair', on_device=False), 0)
        self.assertIn(f'removed the unfinished build/pair-{commit}-mac', out.getvalue())
        record = json.loads((output / 'bigsurf-build.json').read_text())
        self.assertEqual(record['builds'], {'demo': f'build/demo-{commit}-mac'})
        self.assertEqual(sorted(record['products']), ['a/x', 'b/x'])
        self.assertEqual(len(record['argv']), 2)
        self.assertEqual((output / 'b/x').read_bytes(), b'int a;\n')


def macho(identity):
    import struct
    import uuid
    command = struct.pack('<II', 0x1b, 24) + uuid.UUID(identity).bytes
    return struct.pack('<8I', 0xfeedfacf, 0x01000007, 3, 11, 1, len(command), 0, 0) + command


def write_kext(parent, name, identifier, version, identity, libraries=None, **extra):
    bundle = parent / name
    executable = name.split('-')[0].removesuffix('.kext')
    (bundle / 'Contents/MacOS').mkdir(parents=True)
    (bundle / 'Contents/Info.plist').write_bytes(plistlib.dumps({
        'CFBundleIdentifier': identifier, 'CFBundleExecutable': executable, 'CFBundleVersion': version,
        'OSBundleLibraries': {'com.apple.kpi.libkern': '8.0.0', **(libraries or {})}, **extra}))
    (bundle / 'Contents/MacOS' / executable).write_bytes(macho(identity))
    return bundle


WATCHDOG_UUID = 'DCC13AFB-4A7E-3DCB-9097-3A8C719434BC'


class Install(unittest.TestCase):
    """Repo R3 (#829): bigsurf.py install for an esp-kext pulls the running ESP, makes the kit with tools/prepare-kit.py
    and runs the real tools/surface.py install against a directory ESP (ssh replaced by a local sh, the root helper's
    mounts by no-ops, as in test_surface_fallbacks.py); on the device it ends with exit 3. status reads the loaded
    UUIDs after a simulated boot change."""

    def setUp(self):
        import shutil
        import subprocess
        self.subprocess = subprocess
        self.tmp = tempfile.TemporaryDirectory()
        base = Path(self.tmp.name)
        self.root = base / 'clone'
        (self.root / 'private').mkdir(parents=True)
        shutil.copytree(ROOT / 'config', self.root / 'config')
        self.b = load('bigsurf_install', ROOT / 'tools/bigsurf.py')
        self.s = load('surface_install', ROOT / 'tools/surface.py')
        self.esp = base / 'esp'
        ok = base / 'ocvalidate'
        ok.write_text('#!/bin/sh\necho "No issues found."\n')
        ok.chmod(0o755)
        s = self.s
        s.ROOT, s.ACCESS, s.BASELINE = self.root, self.root / 'private/surface-access.json', self.root / 'private/baseline'
        s.DEPLOYS, s.MOUNT, s.LEASE = self.root / 'private/deploys', str(self.esp), str(base / 'lease.json')
        s.OC_BUILD, s.OCVALIDATE = base / 'no-build', ok
        s.REBOOT_PENDING, s.REBOOT_LOG = self.root / 'private/reboot-pending.json', self.root / 'private/reboots.jsonl'
        s.ACCESS.write_text(json.dumps({'user': 'owner', 'host': 'localhost', 'on_device': True}))
        (base / 'lease.json').write_text(json.dumps({'holder': 'lane-r', 'since': 'now'}))
        oc = self.esp / 'EFI/OC'
        write_kext(oc / 'Kexts', 'Lilu.kext', 'as.vit9696.Lilu', '1.7.2', '11111111-1111-1111-1111-111111111111',
                   OSBundleCompatibleVersion='1.2.0')
        write_kext(oc / 'Kexts', 'VirtualSMC.kext', 'as.vit9696.VirtualSMC', '1.3.8',
                   '22222222-2222-2222-2222-222222222222', {'as.vit9696.Lilu': '1.2.0'})
        (oc / 'OpenCore.efi').write_bytes(b'opencore')
        (self.esp / 'EFI/BOOT').mkdir(parents=True)
        (self.esp / 'EFI/BOOT/BOOTx64.efi').write_bytes(b'boot')
        self.config = {'ACPI': {}, 'Booter': {}, 'DeviceProperties': {}, 'Misc': {'Boot': {}}, 'NVRAM': {},
                       'PlatformInfo': {'Generic': {'SystemSerialNumber': 'TESTSERIAL01'}}, 'UEFI': {},
                       'Kernel': {'Quirks': {}, 'Add': [
                           {'BundlePath': p, 'Enabled': True, 'ExecutablePath': f'Contents/MacOS/{p[:-5]}',
                            'PlistPath': 'Contents/Info.plist', 'Arch': 'x86_64', 'Comment': p, 'MinKernel': '',
                            'MaxKernel': ''} for p in ('Lilu.kext', 'VirtualSMC.kext')]}}
        (oc / 'config.plist').write_bytes(plistlib.dumps(self.config))
        self.build = self.make_build('watchdog-1a2b3c4d-surface', WATCHDOG_UUID)
        self.boot, self.loaded, self.ticks = 'BOOT-1', '', 0
        patches = [mock.patch.object(self.b, 'ROOT', self.root),
                   mock.patch.object(s, 'ssh_run', self.remote), mock.patch.object(s, 'stamp', self.stamp),
                   mock.patch.object(s, 'SurfaceHibernate', QuietHibernate),
                   mock.patch.object(s, 'esp_free', return_value=1 << 30),
                   mock.patch.object(s, 'boot_probe', lambda timeout=8: [self.boot, 'boot time']),
                   mock.patch.object(s, 'read_boot_check', return_value=(True, 'Boot0080 is on the booted disk'))]
        for p in patches:
            p.start()
            self.addCleanup(p.stop)

    def tearDown(self):
        self.tmp.cleanup()

    def make_build(self, name, identity):
        out = self.root / 'build' / name
        write_kext(out, 'BigSurfWatchdog.kext', 'org.bigsurf.BigSurfWatchdog', '1.0.0', identity,
                   {'as.vit9696.Lilu': '1.7.2'})
        (out / 'bigsurf-build.json').write_text(json.dumps({'component': 'watchdog'}))
        return out

    def stamp(self):
        self.ticks += 1
        return f'20261120T10{self.ticks:04d}'

    def remote(self, command, data=None, timeout=300):
        if command.startswith(f'sudo -n {self.s.HELPER} ') or 'sudo -S' in command:
            return self.subprocess.CompletedProcess(command, 0, b'', b'')
        if command.startswith('kmutil showloaded'):
            return self.subprocess.CompletedProcess(command, 0, self.loaded.encode(), b'')
        if command.startswith('nvram boot-args'):   # surface.py install records the boot-args in the configs
            value = getattr(self, 'nvram', 'keepsyms=1')
            return self.subprocess.CompletedProcess(command, 0, f'boot-args\t{value}\n'.encode(), b'')
        if command.startswith('sysctl -n kern.bigsurf_sched.guard'):
            return self.subprocess.CompletedProcess(command, 0, getattr(self, 'sched_guard', '').encode(), b'')
        return self.subprocess.run(['sh', '-c', command], input=data, capture_output=True, timeout=timeout)

    def install(self, build=None, kinds=None):
        comps = self.b.components()
        if kinds is not None:
            comps['components']['watchdog']['install'] = kinds
        with mock.patch.object(self.b, 'components', return_value=comps), \
                contextlib.redirect_stdout(io.StringIO()) as out, contextlib.redirect_stderr(io.StringIO()):
            try:
                rc = self.b.install('watchdog', 'lane-r', self.b.Device(), self.s, build_dir=build or self.build)
            except SystemExit as e:
                rc = e.code
        return rc, out.getvalue()

    def status(self):
        with contextlib.redirect_stdout(io.StringIO()) as out:
            rc = self.b.status(self.s)
        return rc, out.getvalue()

    def test_status_names_a_scheduler_its_guard_keeps_off(self):
        """#894: with sched installed and BigSurfSched loaded, a guard that has no record or is held is a problem
        line in plain words; an armed guard is ok."""
        (self.root / 'private/bigsurf-installs.json').write_text(json.dumps({'sched': {'build': 'b', 'boot': 'BOOT-0'}}))
        self.sched_guard = 'guard=absent (bigsurf-sched guard reset writes clean:0)\n'
        rc, out = self.status()
        self.assertEqual(rc, 1, out)
        self.assertIn('PROBLEM  sched guard: scheduler off: its boot guard has no record', out)
        self.sched_guard = 'guard=held at-boot=clean:2 now=clean:2 shutdown-notification=registered\n'
        self.assertIn('sudo bigsurf-sched guard reset', self.status()[1])
        self.sched_guard = 'guard=may-arm at-boot=clean:0 now=routed:0 shutdown-notification=registered\n'
        rc, out = self.status()
        self.assertEqual(rc, 0, out)
        self.assertIn('ok       sched guard: boot guard armed', out)

    def test_install_puts_one_bundle_on_the_esp_and_leaves_the_reboot_to_the_owner(self):
        rc, out = self.install(kinds={'esp-kext': 'BigSurfWatchdog.kext'})
        self.assertEqual(rc, 3, out)
        self.assertIn('owner: reboot', out)
        oc = self.esp / 'EFI/OC'
        config = plistlib.loads((oc / 'config.plist').read_bytes())
        paths = [e['BundlePath'] for e in config['Kernel']['Add']]
        self.assertEqual(paths, ['Lilu.kext', 'BigSurfWatchdog-1a2b3c4d-surface.kext', 'VirtualSMC.kext'])
        self.assertEqual(config['PlatformInfo'], self.config['PlatformInfo'])
        self.assertEqual((oc / 'Kexts/BigSurfWatchdog-1a2b3c4d-surface.kext/Contents/MacOS/BigSurfWatchdog').read_bytes(),
                         (self.build / 'BigSurfWatchdog.kext/Contents/MacOS/BigSurfWatchdog').read_bytes())
        self.assertTrue((self.esp / 'EFI/OC-fallback-1/config.plist').is_file())   # the pre-install ESP, rotated
        self.assertTrue(self.s.REBOOT_PENDING.exists())
        state = json.loads((self.root / 'private/bigsurf-installs.json').read_text())
        self.assertEqual(state['watchdog']['loaded'], {'org.bigsurf.BigSurfWatchdog': WATCHDOG_UUID})
        self.assertEqual(state['watchdog']['boot'], 'BOOT-1')

        rc, out = self.status()
        self.assertEqual(rc, 3, out)
        self.boot = 'BOOT-2'
        self.loaded = (f'  171    0 0xffffff7f8a1b2000 0x9000 0x9000 org.bigsurf.BigSurfWatchdog (1.0.0) '
                       f'{WATCHDOG_UUID} <8 6 5 3 2 1>\n')
        rc, out = self.status()
        self.assertEqual(rc, 0, out)
        self.assertIn(WATCHDOG_UUID, out)
        self.loaded = self.loaded.replace(WATCHDOG_UUID, '00000000-0000-0000-0000-000000000000')
        self.assertEqual(self.status()[0], 1)

        # The same build again: the ESP already enables it, so nothing is written and no reboot is asked.
        before = (oc / 'config.plist').read_bytes()
        rc, out = self.install(kinds={'esp-kext': 'BigSurfWatchdog.kext'})
        self.assertEqual(rc, 0, out)
        self.assertIn('already enables', out)
        self.assertEqual((oc / 'config.plist').read_bytes(), before)

    def test_a_different_build_under_a_name_the_esp_has_is_refused(self):
        self.assertEqual(self.install(kinds={'esp-kext': 'BigSurfWatchdog.kext'})[0], 3)
        import shutil
        shutil.rmtree(self.build)
        self.make_build('watchdog-1a2b3c4d-surface', '33333333-3333-3333-3333-333333333333')
        before = (self.esp / 'EFI/OC/config.plist').read_bytes()
        with self.assertRaisesRegex(self.b.Failure, 'already has BigSurfWatchdog-1a2b3c4d-surface.kext'):
            self.install(kinds={'esp-kext': 'BigSurfWatchdog.kext'})
        self.assertEqual((self.esp / 'EFI/OC/config.plist').read_bytes(), before)

    def install_audio(self, name, libraries):
        out = self.root / 'build' / name
        write_kext(out, 'BigSurfAudio.kext', 'org.bigsurf.Audio', '1.0.0', '55555555-5555-5555-5555-555555555555',
                   {'com.apple.iokit.IOPCIFamily': '2.9', **libraries})
        (out / 'bigsurf-build.json').write_text(json.dumps({'component': 'audio'}))
        with contextlib.redirect_stdout(io.StringIO()) as text, contextlib.redirect_stderr(io.StringIO()):
            try:
                rc = self.b.install('audio', 'lane-r', self.b.Device(), self.s, build_dir=out)
            except SystemExit as e:
                rc = e.code
        return rc, text.getvalue()

    def test_audio_is_injected_by_opencore_and_its_boot_argument_stays_off(self):
        """#855: config/components.json's audio entry. The esp build links Boot KC families only, so it goes on the
        ESP; a base whose config sets bigsurfaudio is refused, since the install must leave the kext inert. (A build
        that links IOAudioFamily takes the AuxKC route: AuxSequence.test_audio_*.)"""
        oc = self.esp / 'EFI/OC'
        armed = {**self.config, 'NVRAM': {'Add': {'7C436110-AB2A-4BBB-A880-FE41995C9F82': {
            'boot-args': '-v bigsurfaudio=1'}}}}
        (oc / 'config.plist').write_bytes(plistlib.dumps(armed))
        with self.assertRaisesRegex(self.b.Failure, 'bigsurfaudio=1'):
            self.install_audio('audio-0b0b0b0b-surface', {})
        self.assertEqual(plistlib.loads((oc / 'config.plist').read_bytes()), armed)
        (oc / 'config.plist').write_bytes(plistlib.dumps(self.config))
        rc, out = self.install_audio('audio-1a2b3c4d-surface', {})
        self.assertEqual(rc, 3, out)
        config = plistlib.loads((oc / 'config.plist').read_bytes())
        self.assertIn('BigSurfAudio-1a2b3c4d-surface.kext', [e['BundlePath'] for e in config['Kernel']['Add']])
        # NVRAM is the base's, plus the boot-args NVRAM holds now as the live config's default (surface.py install).
        base = plistlib.loads(self.s.with_boot_args(plistlib.dumps(self.config), 'keepsyms=1', False))
        self.assertEqual(config['NVRAM'], base['NVRAM'])

    def test_a_second_build_replaces_the_first(self):
        self.install(kinds={'esp-kext': 'BigSurfWatchdog.kext'})
        second = self.make_build('watchdog-5e6f7a8b-surface', '44444444-4444-4444-4444-444444444444')
        rc, _ = self.install(second, kinds={'esp-kext': 'BigSurfWatchdog.kext'})
        self.assertEqual(rc, 3)
        add = plistlib.loads((self.esp / 'EFI/OC/config.plist').read_bytes())['Kernel']['Add']
        self.assertEqual([(e['BundlePath'], e['Enabled']) for e in add],
                         [('Lilu.kext', True), ('BigSurfWatchdog-5e6f7a8b-surface.kext', True),
                          ('BigSurfWatchdog-1a2b3c4d-surface.kext', False), ('VirtualSMC.kext', True)])

    def test_provision_installs_generate_the_manifest_with_the_callers_lease_and_keep_earlier_builds(self):
        """Repo R4 (#830): install heartbeat takes the watchdog build's daemon into a manifest generated from the
        template and hands it to provision.py (a double here) for the access file's host; a later install keeps it."""
        (self.build / 'bigsurf-heartbeat').write_bytes(b'heartbeat')
        (self.build / 'org.bigsurf.heartbeat.plist').write_bytes(b'heartbeat-plist')
        chrome = self.root / 'build/chrome-gpu-launcher-1a2b3c4d-surface'
        app = chrome / 'Chrome (BigSurf GPU).app/Contents'
        (app / 'MacOS').mkdir(parents=True)
        (app / 'Info.plist').write_bytes(plistlib.dumps({'CFBundleExecutable': 'ChromeGPULauncher',
                                                         'CFBundleIdentifier': 'org.bigsurf.chrome-gpu-launcher'}))
        (app / 'MacOS/ChromeGPULauncher').write_bytes(b'launcher')
        (chrome / 'bigsurf-build.json').write_text(json.dumps({'component': 'chrome-gpu-launcher'}))
        runs, manifests, exits = [], [], [0, 3]
        path = self.root / self.b.PROVISION_MANIFEST

        def provision(argv):
            runs.append(argv)
            manifests.append(json.loads(path.read_text()))
            return exits.pop(0)

        def install(cid, build):
            with contextlib.redirect_stdout(io.StringIO()):
                return self.b.install(cid, 'lane-r', self.b.Device(), self.s, build_dir=build, provisioner=provision)

        self.assertEqual(install('heartbeat', self.build), 0)
        self.assertEqual(runs, [['--manifest', str(path), '--host', 'localhost']])
        by = {c['id']: c for c in manifests[0]['components']}
        self.assertEqual(by['lease']['holder'], 'lane-r')
        self.assertFalse([c for c in manifests[0]['components'] if c['kind'] == 'release'])
        self.assertEqual(by['heartbeat']['files'][0]['src'], 'build/watchdog-1a2b3c4d-surface/bigsurf-heartbeat')
        self.assertNotIn('chrome-gpu-launcher', by)
        self.assertEqual(install('chrome-gpu-launcher', chrome), 3)   # provision.py's owner reboot passes through
        by = {c['id']: c for c in manifests[1]['components']}
        self.assertEqual(by['heartbeat']['files'][0]['src'], 'build/watchdog-1a2b3c4d-surface/bigsurf-heartbeat')
        self.assertEqual(by['chrome-gpu-launcher']['build'], 'build/chrome-gpu-launcher-1a2b3c4d-surface')
        state = json.loads((self.root / 'private/bigsurf-installs.json').read_text())
        self.assertEqual((state['heartbeat']['provision'], state['chrome-gpu-launcher']['provision']),
                         (['heartbeat'], ['chrome-gpu-launcher']))

    def test_first_policy_after_sched_upgrade(self):
        """Launchd on the first boot sends whichever daemon's policy the ESP install left on disk.
        Drive that wire image through the production kext channel, including the previous 816-byte ABI."""
        import struct
        from functools import partial
        fixture = load('provision_sched_fixture', ROOT / 'tools/tests/test_provision.py')
        provision = fixture.P
        host = fixture.FakeSurface('owner')
        host.lease = 'lane-r'
        build = self.root / fixture.sched_build(self.root, 'sched-1a2b3c4d-surface')
        write_kext(build, 'BigSurfSched.kext', 'org.bigsurf.BigSurfSched', '0.1.0', WATCHDOG_UUID,
                   {'as.vit9696.Lilu': '1.7.2'})
        (build / 'bigsurf-build.json').write_text(json.dumps({'component': 'sched'}))
        probe = build / 'boot-policy'
        self.subprocess.run(['xcrun', 'clang++', '-std=c++17', '-Wall', '-Wextra', '-Werror',
                             '-I', ROOT / 'kexts/BigSurfSched', '-I', ROOT / 'userspace/BigSurfSched',
                             ROOT / 'tools/tests/fixtures/sched/BootPolicy.cpp', '-o', probe],
                            env={**os.environ, 'TMPDIR': self.tmp.name}, check=True)
        current = self.subprocess.check_output([probe, 'publish'])
        # The common header through overrideCount is identical. Both daemons have zero live app overrides.
        previous = struct.pack('<II', 1, 816) + current[8:816]
        daemon = provision.SCHED_DIR + '/bigsurf-schedd'
        host.jobs.add(provision.SCHED_LABEL)
        host.data[daemon], host.files[daemon] = previous, fixture.sha(previous)
        (build / 'bigsurf-schedd').write_bytes(current)

        access = self.root / 'private/surface-access.json'
        access.write_text(json.dumps({'host': 'localhost', 'on_device': True, 'user': 'owner', 'sudo_password': 'test'}))
        use_test_root = partial(provision.Provision, tool_root=self.root)
        with mock.patch.object(provision, 'ACCESS', access), mock.patch.object(provision, 'Host', return_value=host), \
                mock.patch.object(provision, 'STATE_BASE', self.root / 'state'), \
                mock.patch.object(provision, 'Provision', use_test_root), \
                contextlib.redirect_stdout(io.StringIO()), self.assertRaises(SystemExit) as reboot:
            self.b.install('sched', 'lane-r', self.b.Device(), self.s, build_dir=build, provisioner=provision.main)
        self.assertEqual(reboot.exception.code, 3)
        first = self.subprocess.run([probe], input=host.data[daemon], capture_output=True)
        self.assertEqual(first.returncode, 0, first.stdout.decode())

    def test_a_blocked_component_is_refused(self):
        path = self.root / 'config/components.json'
        comps = json.loads(path.read_text())
        comps['components']['held'] = {'install': {'esp-kext': 'Held.kext'}, 'blocked': 'needs Xcode'}
        path.write_text(json.dumps(comps))
        with self.assertRaisesRegex(self.b.Failure, 'blocked: needs Xcode'):
            self.b.install('held', 'lane-r', self.b.Device(), self.s)

    # Repo #829/#830 input stack: a set of bundles in one kit, then the touch agents from the build's hid/.

    def lpss_build(self):
        out = self.root / 'build/lpss-1a2b3c4d-surface'
        write_kext(out / 'gpio', 'LunarGPIO.kext', 'org.bigsurf.LunarGPIO', '0.4.0', GPIO_UUID,
                   OSBundleCompatibleVersion='0.2.0')
        write_kext(out / 'i2c', 'VoodooI2C.kext', 'com.alexandred.VoodooI2C', '3.0.0', I2C_UUID,
                   {'org.bigsurf.LunarGPIO': '0.4.0'}, IOKitPersonalities={'BigSurfI2CQualification': {
                       'IOClass': 'BigSurfI2CQualification', 'EnableQualification': True,
                       'EnableLocalPowerCycle': True}})
        (out / 'bigsurf-build.json').write_text(json.dumps({'component': 'lpss'}))
        return out

    LPSS = {'install': {'esp-kext': ['i2c/VoodooI2C.kext', 'gpio/LunarGPIO.kext'],
                        'provision': ['touch-keyboard', 'pen-session', 'touch-receiver', 'contact-probe']},
            'provision_dir': 'hid', 'reboots': 1,
            'kit': {'identifiers': ['org.bigsurf.LunarGPIO', 'com.alexandred.VoodooI2C'],
                    'personality_off': ['EnableLocalPowerCycle'],
                    'personality_set': {'com.alexandred.VoodooI2C': {'BigSurfI2CQualification': {
                        'IOPropertyMatch': {'IOName': 'MSHW0585'}}}}}}

    def install_lpss(self, build, provisioner=None):
        comps = self.b.components()
        comps['components']['lpss'] = self.LPSS
        with mock.patch.object(self.b, 'components', return_value=comps), \
                contextlib.redirect_stdout(io.StringIO()) as out, contextlib.redirect_stderr(io.StringIO()):
            try:
                rc = self.b.install('lpss', 'lane-r', self.b.Device(), self.s, build_dir=build, provisioner=provisioner)
            except SystemExit as e:
                rc = e.code
        return rc, out.getvalue()

    def test_a_bundle_set_goes_on_providers_first_and_the_rerun_after_the_reboot_installs_the_agents(self):
        import shutil
        build = self.lpss_build()
        rc, out = self.install_lpss(build)   # listed consumer first: the kit still puts LunarGPIO first
        self.assertEqual(rc, 3, out)
        self.assertIn('after the reboot: python3 -I tools/bigsurf.py install lpss', out)
        oc = self.esp / 'EFI/OC'
        config = plistlib.loads((oc / 'config.plist').read_bytes())
        self.assertEqual([e['BundlePath'] for e in config['Kernel']['Add']],
                         ['Lilu.kext', 'VirtualSMC.kext', 'LunarGPIO-1a2b3c4d-surface.kext',
                          'VoodooI2C-1a2b3c4d-surface.kext'])
        info = plistlib.loads((oc / 'Kexts/VoodooI2C-1a2b3c4d-surface.kext/Contents/Info.plist').read_bytes())
        self.assertEqual(info['IOKitPersonalities']['BigSurfI2CQualification'],
                         {'IOClass': 'BigSurfI2CQualification', 'EnableQualification': True,
                          'EnableLocalPowerCycle': False, 'IOPropertyMatch': {'IOName': 'MSHW0585'}})
        state = json.loads((self.root / 'private/bigsurf-installs.json').read_text())
        self.assertEqual(state['lpss']['loaded'], {'org.bigsurf.LunarGPIO': GPIO_UUID, 'com.alexandred.VoodooI2C': I2C_UUID})

        # After the reboot: the ESP holds the set as the kit wrote it, so nothing is written; the agents go on.
        hid = build / 'hid'
        (hid / 'BigSurfTouchReceiver.app/Contents/MacOS').mkdir(parents=True)
        (hid / 'BigSurfTouchReceiver.app/Contents/Info.plist').write_bytes(plistlib.dumps(
            {'CFBundleIdentifier': 'org.bigsurf.touch-receiver', 'CFBundleExecutable': 'bigsurf-touch-receiver'}))
        (hid / 'BigSurfTouchReceiver.app/Contents/MacOS/bigsurf-touch-receiver').write_bytes(b'receiver')
        for name in ('bigsurf-touch-keyboard', 'bigsurf-pen-session', 'bigsurf-contact-probe'):
            (hid / name).write_bytes(name.encode())
        (self.root / 'userspace').mkdir()
        shutil.copytree(ROOT / 'userspace/BigSurfTouch', self.root / 'userspace/BigSurfTouch')
        before, manifests = (oc / 'config.plist').read_bytes(), []
        path = self.root / self.b.PROVISION_MANIFEST

        def provision(argv):
            manifests.append(json.loads(path.read_text()))
            return 0
        rc, out = self.install_lpss(build, provision)
        self.assertEqual(rc, 0, out)
        self.assertIn('already enables', out)
        self.assertEqual((oc / 'config.plist').read_bytes(), before)
        by = {c['id']: c for c in manifests[0]['components']}
        self.assertEqual(by['touch-keyboard']['files'][0]['src'], 'build/lpss-1a2b3c4d-surface/hid/bigsurf-touch-keyboard')
        self.assertEqual(by['pen-session']['files'][0]['src'], 'build/lpss-1a2b3c4d-surface/hid/bigsurf-pen-session')
        self.assertIn('touch-receiver', by)
        self.assertIn('contact-probe', by)
        state = json.loads((self.root / 'private/bigsurf-installs.json').read_text())
        self.assertEqual(state['lpss']['provision_build'], 'build/lpss-1a2b3c4d-surface/hid')


GPIO_UUID = '0A0A0A0A-0000-4000-8000-000000000001'
I2C_UUID = '0A0A0A0A-0000-4000-8000-000000000002'


class Guards(unittest.TestCase):
    """Repo #829: the component checks bigsurf.py install runs around a kit (GUARDS): the production touch checks of
    tools/prepare-ef-kit.py and the set checks of tools/prepare-typecover.py."""

    def setUp(self):
        import shutil
        self.tmp = tempfile.TemporaryDirectory()
        self.root = Path(self.tmp.name) / 'clone'
        (self.root / 'drivers/TypeCover/build').mkdir(parents=True)
        shutil.copy(ROOT / 'drivers/TypeCover/build/validation.py', self.root / 'drivers/TypeCover/build/validation.py')
        self.b = load('bigsurf_guards', ROOT / 'tools/bigsurf.py')
        for p in (mock.patch.object(self.b, 'ROOT', self.root),
                  mock.patch.object(self.b, 'codesign_verify', lambda path: self.signed)):
            p.start()
            self.addCleanup(p.stop)
        self.signed = None

    def tearDown(self):
        self.tmp.cleanup()

    def touch(self):
        import struct
        out = self.root / 'build/lpss-x'
        i2c = write_kext(out / 'i2c', 'VoodooI2C.kext', 'com.alexandred.VoodooI2C', '3.0.0', I2C_UUID)
        vi = write_kext(out / 'hid', 'VoodooInput.kext', 'as.acidanthera.voodoo.driver.VoodooInput', '1.2', GPIO_UUID,
                        BigSurfOptionalTrackpoint=True)
        binary = vi / 'Contents/MacOS/VoodooInput'
        binary.write_bytes(binary.read_bytes() + b'\0VoodooInputTrackpointEnabled\0')
        hid = write_kext(out / 'hid', 'BigSurfI2CHID.kext', 'org.bigsurf.I2CHID', '0.1.0', WATCHDOG_UUID,
                         {'com.alexandred.VoodooI2C': '3.0.0'})
        (out / 'hid/bigsurf-pen-session').write_bytes(struct.pack('<4I', 0xfeedfacf, 0x01000007, 3, 2) + b'\0' * 16)
        return out, [i2c, vi, hid]

    def test_the_touch_checks_before_the_kit(self):
        out, bundles = self.touch()
        comp = {'provision_dir': 'hid'}
        self.b.guard_touch(comp, out, bundles)
        self.signed = 'code object is not signed at all'
        with self.assertRaisesRegex(self.b.Failure, 'codesign --verify --strict'):
            self.b.guard_touch(comp, out, bundles)
        self.signed = None
        helper = out / 'hid/bigsurf-pen-session'
        good = helper.read_bytes()
        helper.write_bytes(good.replace(b'\x07\x00\x00\x01', b'\x0c\x00\x00\x01', 1))   # arm64
        with self.assertRaisesRegex(self.b.Failure, 'thin x86_64 executable'):
            self.b.guard_touch(comp, out, bundles)
        helper.write_bytes(good)
        binary = bundles[1] / 'Contents/MacOS/VoodooInput'
        binary.write_bytes(binary.read_bytes().replace(b'TrackpointEnabled', b'TrackpointEnable_'))
        with self.assertRaisesRegex(self.b.Failure, 'VoodooInputTrackpointEnabled'):
            self.b.guard_touch(comp, out, bundles)
        with self.assertRaisesRegex(self.b.Failure, 'explicit controller'):
            self.b.guard_touch(comp, out, bundles[1:])
        info = plistlib.loads((bundles[1] / 'Contents/Info.plist').read_bytes())
        del info['BigSurfOptionalTrackpoint']
        (bundles[1] / 'Contents/Info.plist').write_bytes(plistlib.dumps(info))
        with self.assertRaisesRegex(self.b.Failure, 'BigSurfOptionalTrackpoint'):
            self.b.guard_touch(comp, out, bundles)

    def test_the_exclusive_qualifier_may_match_only_mshw0585_after_the_kit(self):
        kit, base = self.root / 'kit', self.root / 'pull/EFI'
        qualifier = {'IOClass': 'BigSurfI2CQualification', 'EnableQualification': True}
        write_kext(kit / 'Kexts', 'VoodooI2C-x.kext', 'com.alexandred.VoodooI2C', '3.0.0', I2C_UUID,
                   IOKitPersonalities={'q': dict(qualifier, IOPropertyMatch={'IOName': 'MSHW0585'})})
        write_kext(base / 'OC/Kexts', 'VoodooI2C-old.kext', 'com.alexandred.VoodooI2C', '3.0.0', I2C_UUID,
                   IOKitPersonalities={'q': qualifier})
        entries = [{'BundlePath': 'VoodooI2C-old.kext', 'Enabled': False}, {'BundlePath': 'VoodooI2C-x.kext', 'Enabled': True}]
        (kit / 'config.plist').write_bytes(plistlib.dumps({'Kernel': {'Add': entries}}))
        self.b.guard_touch({}, None, [], kit=kit, base=base)
        entries[0]['Enabled'] = True
        (kit / 'config.plist').write_bytes(plistlib.dumps({'Kernel': {'Add': entries}}))
        with self.assertRaisesRegex(self.b.Failure, 'VoodooI2C-old.kext: the exclusive'):
            self.b.guard_touch({}, None, [], kit=kit, base=base)

    def test_the_typecover_set_checks(self):
        import hashlib
        out = self.root / 'build/typecover-x'
        (self.root / 'drivers/TypeCover/src.cpp').write_text('int x;\n')
        libs = {'VoodooInput': {}, 'VoodooSerial': {}, 'TypeCoverSAM': {'com.xavier.VoodooSerial': '1.2'},
                'TypeCoverHID': {'org.bigsurf.TypeCoverSAM': '0.1.0'}}
        bundles = {}
        for name, identifier in self.b.TYPECOVER_SET.items():
            b = write_kext(out, f'{name}.kext', identifier, '1.2' if name in ('VoodooInput', 'VoodooSerial') else '0.2.0',
                           I2C_UUID, libs[name], CFBundlePackageType='KEXT', CFBundleInfoDictionaryVersion='6.0',
                           OSBundleCompatibleVersion='0.1.0')
            bundles[name] = {'plist_sha256': hashlib.sha256((b / 'Contents/Info.plist').read_bytes()).hexdigest(),
                             'executable_sha256': hashlib.sha256((b / 'Contents/MacOS' / name).read_bytes()).hexdigest()}
        (out / 'manifest.json').write_text(json.dumps({'inputs': {'drivers/TypeCover/src.cpp':
            hashlib.sha256(b'int x;\n').hexdigest()}, 'bundles': bundles}))
        self.b.guard_typecover({}, out, [])
        (out / 'TypeCoverHID.kext/Contents/MacOS/TypeCoverHID').write_bytes(b'\xcf\xfa\xed\xfe' + b'\0' * 12)
        with self.assertRaisesRegex(self.b.Failure, 'not an x86_64 kext: TypeCoverHID'):
            self.b.guard_typecover({}, out, [])
        (self.root / 'drivers/TypeCover/src.cpp').write_text('int y;\n')
        with self.assertRaisesRegex(self.b.Failure, 'build input changed: drivers/TypeCover/src.cpp'):
            self.b.guard_typecover({}, out, [])
        kit, base = self.root / 'kit', self.root / 'pull/EFI'
        kit.mkdir()
        write_kext(base / 'OC/Kexts', 'VoodooInput-tc.kext', 'as.acidanthera.voodoo.driver.VoodooInput', '1.2', I2C_UUID)
        (kit / 'config.plist').write_bytes(plistlib.dumps({'Kernel': {'Add': [{'BundlePath': 'VoodooInput-tc.kext',
                                                                                'Enabled': True}]}}))
        with self.assertRaisesRegex(self.b.Failure, 'install lpss first'):
            self.b.guard_typecover({}, out, [], kit=kit, base=base)
        write_kext(base / 'OC/Kexts', 'VoodooInput-touch.kext', 'as.acidanthera.voodoo.driver.VoodooInput', '1.2',
                   I2C_UUID, BigSurfOptionalTrackpoint=True)
        (kit / 'config.plist').write_bytes(plistlib.dumps({'Kernel': {'Add': [{'BundlePath': 'VoodooInput-touch.kext',
                                                                                'Enabled': True}]}}))
        self.b.guard_typecover({}, out, [], kit=kit, base=base)



EARLY_UUID, DISPLAY_UUID, ACCEL_UUID = ('5E5E5E5E-0000-4000-8000-000000000001', 'D15D15D1-0000-4000-8000-000000000002',
                                        'ACCE1ACC-0000-4000-8000-000000000003')
AUDIO_UUID = 'A0D10A0D-0000-4000-8000-000000000004'
EVERYDAY = ('keepsyms=1 bigsurf-ram=3 bigsurfxe=1 bigsurf-ram-xe=1 bigsurf-display=2 bigsurf-present=1 '
            'bigsurf-present-trace=1 bigsurf-accel-boot=1 bigsurf-xe-display=1 bigsurf-present-trace-after=360 '
            'bsp-link=1 other-lane=7')
INERT = ('keepsyms=1 bigsurf-ram=3 bigsurfxe=1 bigsurf-ram-xe=1 bigsurf-xe-display=1 '
         'bigsurf-present-trace-after=360 bsp-link=1 other-lane=7')


class AuxSequence(unittest.TestCase):
    """Repo R5 (#831): install of a component with AuxKC parts (display: DisplayEarly on the ESP and org.bigsurf.Display
    in the AuxKC; accel) runs in the everyday boot and resumes after the owner's reboot, against the Install harness's
    directory ESP and real tools/surface.py install. A double stands for tools/stage-auxkc.py, the only tool the
    sequence runs: it never writes boot-args. A reboot moves to a new boot UUID, whose running boot-args are the NVRAM
    value and whose loaded kexts are the ESP's enabled bundles and the AuxKC's: a kext installed in a boot loads in
    the next."""

    setUp_install = Install.setUp
    tearDown = Install.tearDown
    stamp = Install.stamp
    make_build = Install.make_build

    def setUp(self):
        self.setUp_install()
        self.running = self.nvram = EVERYDAY
        self.aux, self.calls, self.aux_rc, self.boots = {}, [], 0, 1
        out = self.root / 'build/display-1a2b3c4d-surface'
        write_kext(out / 'candidate-early', 'BigSurfDisplayEarly.kext', 'org.bigsurf.DisplayEarly', '0.1.0', EARLY_UUID)
        write_kext(out / 'candidate', 'BigSurfDisplay.kext', 'org.bigsurf.Display', '0.1.0', DISPLAY_UUID)
        (out / 'bigsurf-build.json').write_text(json.dumps({'component': 'display'}))
        self.display = out
        out = self.root / 'build/accel-1a2b3c4d-surface'
        write_kext(out, 'BigSurfAccel.kext', 'org.bigsurf.Accel', '0.1.0', ACCEL_UUID)
        (out / 'bigsurf-build.json').write_text(json.dumps({'component': 'accel'}))
        self.accel = out
        self.comps = self.b.components()
        self.comps['components']['display']['kit']['guards'] = []   # guards: R5Guards below
        self.listing()

    def listing(self):
        """kmutil showloaded of this boot: the ESP's enabled bundles and the AuxKC's (as staged at the last reboot)."""
        config = plistlib.loads((self.esp / 'EFI/OC/config.plist').read_bytes())
        rows = {}
        for e in config['Kernel']['Add']:
            info = plistlib.loads((self.esp / 'EFI/OC/Kexts' / e['BundlePath'] / 'Contents/Info.plist').read_bytes())
            binary = (self.esp / 'EFI/OC/Kexts' / e['BundlePath'] / e['ExecutablePath']).read_bytes()
            if e['Enabled']:
                rows[info['CFBundleIdentifier']] = self.s.macho_uuid(binary)
        rows.update(self.aux)
        self.loaded = ''.join(f'  1 0 0xffffff7f80000000 0x1000 0x1000 {bid} (1.0) {u} <1>\n' for bid, u in rows.items())

    def reboot(self):
        self.boots += 1
        self.boot, self.running = f'BOOT-{self.boots}', self.nvram
        self.listing()

    def remote(self, command, data=None, timeout=300):
        if command.startswith('sysctl -n kern.bootargs'):
            return self.subprocess.CompletedProcess(command, 0, f'{self.running}\n\x01\nboot-args\t{self.nvram}\n'.encode(), b'')
        return Install.remote(self, command, data, timeout)

    def runner(self, argv):
        argv = [str(a) for a in argv]
        self.calls.append(argv)
        self.assertEqual(argv[0], 'stage-auxkc.py')
        profile = argv[argv.index('--profile') + 1]
        if 'prepare' in argv:
            Path(argv[argv.index('--output') + 1]).mkdir(parents=True)
            return 0
        self.assertIn('--no-authorization', argv)
        self.assertEqual(argv[argv.index('--lease-holder') + 1], 'lane-r')
        if self.aux_rc == 0:
            self.aux[f'org.bigsurf.{profile.capitalize()}'] = {'display': DISPLAY_UUID, 'accel': ACCEL_UUID,
                                                              'audio': AUDIO_UUID}[profile]
        return self.aux_rc

    def install(self, cid, build=None):
        with mock.patch.object(self.b, 'components', return_value=self.comps), \
                contextlib.redirect_stdout(io.StringIO()) as out, contextlib.redirect_stderr(io.StringIO()):
            try:
                rc = self.b.install(cid, 'lane-r', self.b.Device(), self.s,
                                    build_dir=build or {'display': self.display, 'accel': self.accel}[cid],
                                    tool_runner=self.runner)
            except SystemExit as e:
                rc = e.code
        return rc, out.getvalue()

    def status(self):
        with contextlib.redirect_stdout(io.StringIO()) as out:
            rc = self.b.status(self.s)
        return rc, out.getvalue()

    def esp_paths(self):
        add = plistlib.loads((self.esp / 'EFI/OC/config.plist').read_bytes())['Kernel']['Add']
        return [e['BundlePath'] for e in add if e['Enabled']]

    def test_display_in_the_everyday_boot_takes_one_owner_reboot(self):
        rc, out = self.install('display')                     # boot 1, everyday: the ESP part and the AuxKC part
        self.assertEqual(rc, 3, out)
        self.assertIn('owner: reboot', out)
        self.assertIn('BigSurfDisplayEarly-1a2b3c4d-surface.kext', self.esp_paths())
        self.assertEqual([(c[0], c[3]) for c in self.calls],
                         [('stage-auxkc.py', 'prepare'), ('stage-auxkc.py', '--lease-holder')])
        self.assertEqual(self.nvram, EVERYDAY)                # the boot-args are not written
        self.assertEqual(self.status()[0], 3)
        self.calls.clear()
        self.assertEqual(self.install('display')[0], 3)       # a rerun before the reboot changes nothing
        self.assertEqual(self.calls, [])

        self.reboot()                                         # boot 2, everyday: the build runs
        rc, out = self.status()
        self.assertEqual(rc, 0, out)
        self.assertIn(f'org.bigsurf.Display loaded with UUID {DISPLAY_UUID}', out)
        self.assertIn(f'org.bigsurf.DisplayEarly loaded with UUID {EARLY_UUID}', out)
        rc, out = self.install('display')
        self.assertEqual((rc, self.calls), (0, []), out)
        self.assertIn('installed display', out)
        self.assertFalse((self.root / self.b.BOOT_SEQUENCE).exists())

    def test_two_components_share_one_reboot(self):
        self.assertEqual(self.install('display')[0], 3)
        self.assertEqual(self.install('accel')[0], 3)
        self.assertEqual(({c[0] for c in self.calls}, self.nvram), ({'stage-auxkc.py'}, EVERYDAY))
        self.reboot()
        self.assertEqual(self.status()[0], 0)
        self.assertEqual(self.install('accel')[0], 0)
        self.assertEqual(self.install('display')[0], 0)
        self.assertFalse((self.root / self.b.BOOT_SEQUENCE).exists())

    def test_a_refused_or_unapproved_auxkc_install_stops_with_the_reason_and_resumes(self):
        for rc, why in ((3, 'refused by a guard'), (4, 'still asked for an approval')):
            self.aux_rc = rc
            with self.subTest(rc=rc), self.assertRaisesRegex(self.b.Failure, why):
                self.install('accel')
        self.assertEqual(self.nvram, EVERYDAY)
        self.aux_rc = 0
        self.assertEqual(self.install('accel')[0], 3)
        self.reboot()
        self.assertEqual(self.install('accel')[0], 0)

    def legacy_request(self, boot, **builds):
        """The sequence file of the tools/bigsurf.py that installed in an inert boot: each component of BUILDS waits
        at step `inert`, with the inert NVRAM value that version wrote and the everyday value it replaced."""
        self.b.write_sequence({'everyday': EVERYDAY, 'inert': INERT, 'components': {
            cid: {'step': 'inert', 'boot': boot, 'build': str(build.relative_to(self.root))}
            for cid, build in builds.items()}})

    def test_a_recorded_inert_request_is_refused_while_the_boot_args_leave_xe_unstarted(self):
        """NVRAM still holds the inert value such a request wrote, alone or with a token a lane put back since
        (a presenter trace, a display test value): the next boot would arm BigSurfXe without bigsurf-accel-boot=1 and
        bigsurf-display=2. The install is refused with the command that restores the recorded value, nothing runs,
        NVRAM is not written and the request stays for status to report."""
        for extra in ('', ' bigsurf-present-trace=1', ' bigsurf-display=1'):
            with self.subTest(nvram='inert' + extra):
                self.legacy_request('BOOT-0', display=self.display, accel=self.accel)
                self.nvram = self.running = INERT + extra
                with self.assertRaises(self.b.Failure) as refused:
                    self.install('display')
                self.assertIn(f"python3 -I tools/surface.py boot-args --exact '{EVERYDAY}'", str(refused.exception))
                self.assertEqual((self.calls, self.nvram), ([], INERT + extra))
                seq = self.b.read_sequence()
                self.assertEqual(({c: e['step'] for c, e in seq['components'].items()}, seq['everyday']),
                                 ({'display': 'inert', 'accel': 'inert'}, EVERYDAY))
                self.assertEqual(self.status()[0], 3)

    def test_a_recorded_inert_request_is_dropped_once_the_boot_args_start_xe_again(self):
        """NVRAM is the everyday value again (here with another lane's token): the request is dropped without a
        boot-args write, display installs in this boot, and accel, which waited in the same request, is named with
        its install command."""
        self.legacy_request('BOOT-0', display=self.display, accel=self.accel)
        self.nvram = self.running = EVERYDAY + ' later-lane=1'
        rc, out = self.install('display')
        self.assertEqual(rc, 3, out)
        self.assertEqual(({c[0] for c in self.calls}, self.nvram), ({'stage-auxkc.py'}, EVERYDAY + ' later-lane=1'))
        self.assertIn('accel: its install has not run: python3 -I tools/bigsurf.py install accel --lease-holder lane-r',
                      out)
        self.assertNotIn('display: its install has not run', out)
        seq = self.b.read_sequence()
        self.assertEqual((set(seq), list(seq['components'])), ({'components'}, ['display']))

    def test_a_boot_after_the_install_that_does_not_run_the_build_is_reported(self):
        self.install('accel')
        self.aux.clear()                                       # kmutil did not keep it
        self.reboot()
        with self.assertRaisesRegex(self.b.Failure, 'does not run it'):
            self.install('accel')
        self.assertEqual(self.status()[0], 1)


    def audio_build(self, name, ioaudio):
        """An audio build: the auxkc variant (component audio-auxkc) links IOAudioFamily, the esp one does not."""
        out = self.root / 'build' / name
        libraries = {'com.apple.iokit.IOPCIFamily': '2.9', **({'com.apple.iokit.IOAudioFamily': '1.0.0'} if ioaudio else {})}
        write_kext(out, 'BigSurfAudio.kext', 'org.bigsurf.Audio', '1.0.0', AUDIO_UUID if ioaudio else
                   '55555555-5555-5555-5555-555555555555', libraries)
        (out / 'bigsurf-build.json').write_text(json.dumps({'component': 'audio-auxkc' if ioaudio else 'audio'}))
        return out

    def test_audio_that_links_ioaudiofamily_goes_to_the_auxkc_and_keeps_the_esp(self):
        """Audio-only AuxKC uses the ordinary boot and preserves the ESP and all boot arguments."""
        esp, aux = self.esp_paths(), self.audio_build('audio-auxkc-1a2b3c4d-surface', True)
        rc, out = self.install('audio', aux)
        self.assertEqual(rc, 3, out)
        self.assertEqual([c[0] for c in self.calls], ['stage-auxkc.py', 'stage-auxkc.py'])
        installs = [c for c in self.calls if c[0] == 'stage-auxkc.py']
        self.assertEqual([c[c.index('--profile') + 1] for c in installs], ['audio', 'audio'])
        self.assertIn('--build', installs[0])
        self.assertEqual((self.esp_paths(), self.nvram), (esp, EVERYDAY))
        self.calls.clear()
        self.assertEqual((self.install('audio', aux)[0], self.calls), (3, []))
        self.reboot()
        rc, out = self.status()
        self.assertEqual(rc, 0, out)
        self.assertIn(f'org.bigsurf.Audio loaded with UUID {AUDIO_UUID}', out)
        self.assertEqual(self.install('audio', aux)[0], 0)
        self.calls.clear()
        with self.assertRaisesRegex(self.b.Failure, 'Auxiliary KC holds audio'):
            self.install('audio', self.audio_build('audio-5e6f7a8b-surface', False))
        self.assertEqual((self.esp_paths(), self.calls, self.nvram), (esp, [], EVERYDAY))

    def test_audio_auxkc_route_first_disables_the_esp_copy_and_reboots(self):
        """An ESP org.bigsurf.Audio (an A2-A5 esp build) goes off through a disable-only kit (fallbacks rotated) before
        the AuxKC build. A rerun in that same boot does nothing more; the next boot stages the AuxKC."""
        rc, out = self.install('audio', self.audio_build('audio-1a2b3c4d-surface', False))   # the esp route
        self.assertEqual(rc, 3, out)
        self.reboot()
        self.assertIn('BigSurfAudio-1a2b3c4d-surface.kext', self.esp_paths())
        before = self.esp_paths()
        aux = self.audio_build('audio-auxkc-5e6f7a8b-surface', True)
        rc, out = self.install('audio', aux)
        self.assertEqual(rc, 3, out)
        self.assertIn('owner: reboot', out)
        self.assertEqual(self.esp_paths(), [b for b in before if b != 'BigSurfAudio-1a2b3c4d-surface.kext'])
        previous = plistlib.loads((self.esp / 'EFI/OC-fallback-1/config.plist').read_bytes())['Kernel']['Add']
        self.assertEqual([e['BundlePath'] for e in previous if e['Enabled']], before)   # fallback 1: the ESP before
        self.assertEqual((self.calls, self.nvram), ([], EVERYDAY))   # no AuxKC step yet
        self.assertNotIn('bundles', json.loads((self.root / 'private/bigsurf-installs.json').read_text())['audio'])
        self.calls.clear()
        rc, out = self.install('audio', aux)                  # same boot: the ESP copy still runs
        self.assertEqual((rc, self.calls), (3, []), out)
        self.reboot()
        rc, out = self.install('audio', aux)                  # normal boot without the ESP copy
        self.assertEqual(rc, 3, out)
        self.assertEqual([c[c.index('--profile') + 1] for c in self.calls if c[0] == 'stage-auxkc.py'],
                         ['audio', 'audio'])
        self.assertEqual(self.nvram, EVERYDAY)
        self.reboot()
        self.assertEqual(self.install('audio', aux)[0], 0)

    def test_audio_variant_builds_install_only_as_audio(self):
        aux = self.audio_build('audio-auxkc-1a2b3c4d-surface', True)
        with self.assertRaisesRegex(self.b.Failure, 'is a build of'):
            self.install('accel', aux)


class R5Guards(unittest.TestCase):
    """Repo R5 (#831): the prepare-display-kit.py and prepare-xe-kit.py checks kept as install guards."""

    def setUp(self):
        import hashlib
        import shutil
        self.sha = lambda p: hashlib.sha256(Path(p).read_bytes()).hexdigest()
        self.tmp = tempfile.TemporaryDirectory()
        self.root = Path(self.tmp.name)
        self.b = load('bigsurf_r5_guards', ROOT / 'tools/bigsurf.py')
        patcher = mock.patch.object(self.b, 'ROOT', self.root)
        patcher.start()
        self.addCleanup(patcher.stop)
        self.build = self.root / 'build/display-x'
        early = self.build / 'candidate-early/BigSurfDisplayEarly.kext'
        (early / 'Contents/MacOS').mkdir(parents=True)
        shutil.copy2(ROOT / 'drivers/Display/early/Info.plist', early / 'Contents/Info.plist')
        (early / 'Contents/MacOS/BigSurfDisplayEarly').write_bytes(macho(EARLY_UUID))
        binary = self.sha(early / 'Contents/MacOS/BigSurfDisplayEarly')
        (self.build / 'candidate-early/build.json').write_text(json.dumps(
            {'candidate_only': True, 'hardware_qualified': False, 'installation_performed': False, 'variant': 'early',
             'binary_sha256': binary}))
        self.report = {'offline_verdict': 'PASS', 'counts': {'PASS': 9, 'FAIL': 0}, 'source_hashes': {'a': '1'},
                       'source_hashes_after': {'a': '1'}, 'early_candidate_binary_sha256': binary,
                       'early_candidate_build_json_sha256': self.sha(self.build / 'candidate-early/build.json')}
        self.write_report()

    def tearDown(self):
        self.tmp.cleanup()

    def write_report(self):
        (self.build / 'report.json').write_text(json.dumps(self.report))

    def test_display_early_before_the_kit(self):
        self.b.guard_display_early({}, self.build, [])
        self.report['counts']['FAIL'] = 1
        self.write_report()
        with self.assertRaisesRegex(self.b.Failure, 'DK-VALIDATION'):
            self.b.guard_display_early({}, self.build, [])
        self.report['counts']['FAIL'] = 0
        self.write_report()
        info = self.build / 'candidate-early/BigSurfDisplayEarly.kext/Contents/Info.plist'
        plist = plistlib.loads(info.read_bytes())
        plist['CFBundleVersion'] = '9.9.9'
        info.write_bytes(plistlib.dumps(plist))
        with self.assertRaisesRegex(self.b.Failure, 'DK-BUNDLE-PLIST'):
            self.b.guard_display_early({}, self.build, [])

    def kit(self, add, boot_args=None, resolution='2880x1920'):
        kit = self.root / 'kit'
        kit.mkdir(exist_ok=True)
        config = {'Kernel': {'Add': add}, 'UEFI': {'Output': {'Resolution': resolution}},
                  'NVRAM': {'Add': {'7C436110-AB2A-4BBB-A880-FE41995C9F82': {'boot-args': boot_args or 'keepsyms=1'}}}}
        (kit / 'config.plist').write_bytes(plistlib.dumps(config))
        return kit

    def test_display_early_on_the_pulled_esp(self):
        xe = {'BundlePath': 'BigSurfXe-1a2b3c4d-surface.kext', 'Enabled': True}
        self.b.guard_display_early({}, self.build, [], kit=self.kit([]), base=self.root)
        # bigsurfxe=1 in the config's own boot-args is the everyday line since BigSurfXe drives the panel (#309).
        self.b.guard_display_early({}, self.build, [], kit=self.kit([], boot_args='keepsyms=1 bigsurfxe=1'), base=self.root)
        for kit, why in ((lambda: self.kit([], resolution='Max'), 'DK-RESOLUTION'),
                         (lambda: self.kit([xe]), 'install xe first')):
            with self.subTest(why=why), self.assertRaisesRegex(self.b.Failure, why):
                self.b.guard_display_early({}, self.build, [], kit=kit(), base=self.root)
        (self.root / 'build/xe-1a2b3c4d-surface').mkdir(parents=True)
        (self.root / 'build/xe-1a2b3c4d-surface/build.json').write_text(json.dumps({'pass': True, 'input_files': {}}))
        self.b.write_installs({'xe': {'build': 'build/xe-1a2b3c4d-surface', 'bundles': [xe['BundlePath']]}})
        with self.assertRaisesRegex(self.b.Failure, 'lacks'):   # no source of the contract commits
            self.b.guard_display_early({}, self.build, [], kit=self.kit([xe]), base=self.root)

    def xe_build(self, **change):
        import runpy
        xk = runpy.run_path(str(ROOT / 'tools/prepare-xe-kit.py'))
        out = self.root / 'build/xe-x'
        bundle = out / 'BigSurfXe.kext'
        (bundle / 'Contents/MacOS').mkdir(parents=True, exist_ok=True)
        (bundle / 'Contents/Info.plist').write_bytes((ROOT / 'kexts/BigSurfXe/Info.plist').read_bytes())
        (bundle / 'Contents/MacOS/BigSurfXe').write_bytes(macho('0E0E0E0E-0000-4000-8000-000000000004'))
        rows = xk['read_lock'](xk['FIRMWARE_LOCKS']['disp'])
        info = {'pass': True, 'failure': None, 'candidate_complete': True, 'candidate_only': True,
                'hardware_qualified': False, 'installation_performed': False, 'stage_profile': 'disp', 'uapi': True,
                'verdicts': [{'check': 'T-BUNDLE', 'pass': True,
                              'details': {'binary_sha256': self.sha(bundle / 'Contents/MacOS/BigSurfXe')}},
                             {'check': 'T-FW', 'pass': True, 'details': {'embedded': [
                                 {'name': r['name'], 'size': int(r['size']), 'embedded_sha256': r['sha256'],
                                  'table_sha256': r['sha256']} for r in rows]}}]}
        info.update(change)
        (out / 'build.json').write_text(json.dumps(info))
        return out

    def test_the_xe_build_checks(self):
        comp = {'kit': {'xe_profile': 'disp'}}
        self.b.guard_xe_build(comp, self.xe_build(), [])
        for change, why in (({'stage_profile': 'd2'}, 'XK-BUILD-PROFILE'), ({'pass': False}, 'XK-BUILD-PASS'),
                            ({'verdicts': [{'check': 'T-FW', 'pass': True, 'details': {'embedded': []}}]},
                             'XK-FW-EMBEDDED')):
            with self.subTest(why=why), self.assertRaisesRegex(self.b.Failure, why):
                self.b.guard_xe_build(comp, self.xe_build(**change), [])


class Refs(unittest.TestCase):
    """Repo R5 (#831): fetch places a component's refs/ checkouts through tools/fetch-refs.sh (a double here) and build
    refuses them off their refs.lock pins."""

    def setUp(self):
        import shutil
        self.tmp = tempfile.TemporaryDirectory()
        self.root = Path(self.tmp.name)
        shutil.copytree(ROOT / 'config', self.root / 'config')
        (self.root / 'refs.lock').write_text('# test\nlinux-firmware\thttps://example.invalid/fw.git\tmain\t' + 'a' * 40 +
                                             '\t/xe/\n')
        self.b = load('bigsurf_refs', ROOT / 'tools/bigsurf.py')
        comps = self.b.components()
        comps['components'] = {'xe': {'sources': [], 'build': ['tools/none.py'], 'inputs': [], 'products': [],
                                      'refs': ['linux-firmware']}}
        for p in (mock.patch.object(self.b, 'ROOT', self.root), mock.patch.object(self.b, 'components', return_value=comps),
                  mock.patch.object(self.b, 'lock_rows', return_value={})):
            p.start()
            self.addCleanup(p.stop)

    def tearDown(self):
        self.tmp.cleanup()

    def checkout(self, commit):
        git = self.root / 'refs/linux-firmware/.git'
        git.mkdir(parents=True, exist_ok=True)
        (git / 'HEAD').write_text(commit + '\n')

    def test_fetch_runs_fetch_refs_for_the_missing_pins_only(self):
        asked = []

        class Fetcher:
            def refs(inner, names):
                asked.append(names)
                self.checkout('a' * 40)
        with contextlib.redirect_stdout(io.StringIO()):
            with self.assertRaisesRegex(self.b.Failure, 'no-network'):
                self.b.fetch(['xe'], network=False, fetcher=Fetcher())
            self.b.fetch(['xe'], fetcher=Fetcher())
            self.b.fetch(['xe'], network=False, fetcher=Fetcher())
        self.assertEqual(asked, [['linux-firmware']])

    def test_build_refuses_a_checkout_off_its_pin(self):
        self.checkout('b' * 40)
        with mock.patch.object(self.b, 'git', return_value='1a2b3c4d'), \
                self.assertRaisesRegex(self.b.Failure, 'refs/linux-firmware at the refs.lock pins'):
            self.b.build('xe', on_device=True)


if __name__ == '__main__':
    unittest.main()
