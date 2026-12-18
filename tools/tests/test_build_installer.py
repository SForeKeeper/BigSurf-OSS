"""tools/build-installer.py: the AuxKC commands it lifts from tools/stage-auxkc.py, and a package built from a small
manifest checked with pkgutil --payload-files and --expand (the builder's own checks). Nothing is installed."""

import hashlib
import importlib.util
import json
import plistlib
from pathlib import Path
import shutil
import subprocess
import tempfile
import unittest

ROOT = Path(__file__).resolve().parents[2]
spec = importlib.util.spec_from_file_location('build_installer', ROOT / 'tools/build-installer.py')
B = importlib.util.module_from_spec(spec)
spec.loader.exec_module(B)

INERT = 'keepsyms=1 bigsurfxe=1'
EVERYDAY = 'keepsyms=1 bigsurfxe=1 bigsurf-display=2'


class AuxCommandTests(unittest.TestCase):
    def test_place_script_is_stage_auxkc_without_its_sudo_wrapper_or_staging(self):
        for profile, bundle in (('accel', 'BigSurfAccel.kext'), ('display', 'BigSurfDisplay.kext')):
            B.AUX['select_profile'](profile)
            cmds = B.AUX['install_commands']('kit-x', 'stamp', no_authorization=True)
            place = B.unwrap_sudo(cmds['place'][0])
            self.assertTrue(place.startswith('set -e; '))
            self.assertIn(f'codesign --force --sign - /Library/Extensions/{bundle}.new', place)
            self.assertIn(f'{B.AUX["STAGING"]}/kit-x/{bundle}', place)
            self.assertEqual(B.unwrap_sudo(cmds['load'][0]),
                             f'kmutil load --no-authorization --bundle-path /Library/Extensions/{bundle} 2>&1')
        with self.assertRaises(ValueError):
            B.unwrap_sudo('kmutil load -p x')


@unittest.skipUnless(shutil.which('pkgbuild') and shutil.which('productbuild'), 'needs pkgbuild')
class PackageTests(unittest.TestCase):
    def setUp(self):
        self.tmp = tempfile.TemporaryDirectory()
        self.root = Path(self.tmp.name)
        data = b'#!/bin/sh\nexit 0\n'
        (self.root / 'beat').write_bytes(data)
        comps = [
            {'id': 'probe', 'kind': 'probe', 'after': []},
            {'id': 'pmset', 'kind': 'pmset', 'after': ['probe'], 'settings': {'sleep': '0'}, 'readback': {'sleep': '0'}},
            {'id': 'beat', 'kind': 'files', 'after': ['probe'], 'files': [
                {'src': 'beat', 'dest': '/usr/local/libexec/beat', 'mode': '755',
                 'sha256': hashlib.sha256(data).hexdigest()}]},
            {'id': 'inert', 'kind': 'boot-args', 'after': ['beat'], 'value': INERT},
            {'id': 'everyday', 'kind': 'boot-args', 'after': ['inert'], 'value': EVERYDAY},
        ]
        path = self.root / 'm.json'
        path.write_text(json.dumps({'schema': 1, 'name': 'tm', 'components': comps}))
        self.manifest = B.PROV['load_manifest'](path)

    def tearDown(self):
        self.tmp.cleanup()

    def test_package_holds_the_payload_and_the_generated_scripts(self):
        out = self.root / 'installer-9'
        result = B.Builder(self.manifest, 9, out, root=self.root).build()
        self.assertEqual(result['checks'], ['payload-files', 'expand-postinstall', 'sh-n', 'require-restart'])
        base = out / 'root/Library/BigSurf/Installer/tm-installer-9'
        self.assertEqual((base / 'boot-args.inert').read_text().strip(), INERT)
        self.assertEqual((base / 'boot-args.everyday').read_text().strip(), EVERYDAY)
        post = (out / 'scripts/postinstall').read_text()
        self.assertLess(post.index('pmset -a sleep 0'), post.index('/usr/local/libexec/beat'))
        # No AuxKC component: nothing to finish after the restart, the everyday boot-args are written at once.
        self.assertIn('if true; then', post)
        listed = subprocess.run(['pkgutil', '--payload-files', out / 'BigSurf.pkg'], capture_output=True,
                                text=True, check=True).stdout
        self.assertIn('Library/BigSurf/Installer/tm-installer-9/files/beat/0', listed)
        sums = (base / 'payload.sha256').read_text()
        self.assertIn('files/beat/0', sums)
        r = subprocess.run(['shasum', '-a', '256', '-c', 'payload.sha256'], cwd=base, capture_output=True)
        self.assertEqual(r.returncode, 0, r.stdout)

    def test_ace_files_ride_in_the_payload_and_are_read_back_after_install(self):
        files = {'ace/bin/aced': b'aced', 'launchd/org.bigsurf.ace.plist': b'agent',
                 'launchd/org.bigsurf.aced.plist': b'daemon', 'ui/BigSurf Ace.app/Contents/Info.plist': b'info'}
        for rel, data in files.items():
            (self.root / 'ace/package' / rel).parent.mkdir(parents=True, exist_ok=True)
            (self.root / 'ace/package' / rel).write_bytes(data)
        (self.root / 'ace/build.json').write_text(json.dumps({'package_files': sorted(files), 'aced': {'cdhash': 'a'},
                                                             'app': {'cdhash': 'b'}}))
        raw = json.loads((self.root / 'm.json').read_text())
        raw['components'].insert(3, B.PROV['ace_component']('ace', root=self.root, after=('beat',)))
        (self.root / 'm.json').write_text(json.dumps(raw))
        out = self.root / 'installer-9'
        result = B.Builder(B.PROV['load_manifest'](self.root / 'm.json'), 9, out, root=self.root).build()
        self.assertIn('ace', result['components'])
        listed = subprocess.run(['pkgutil', '--payload-files', out / 'BigSurf.pkg'], capture_output=True,
                                text=True, check=True).stdout
        for i in range(len(files)):
            self.assertIn(f'Library/BigSurf/Installer/tm-installer-9/files/ace/{i}', listed)
        post = (out / 'scripts/postinstall').read_text()
        self.assertLess(post.index('/usr/local/libexec/beat'), post.index('launchctl bootstrap system '
                                                                           '/Library/LaunchDaemons/org.bigsurf.aced.plist'))
        self.assertLess(post.index('launchctl bootstrap system /Library/LaunchDaemons/org.bigsurf.aced.plist'),
                        post.index('Info.plist differs after install'))

    def test_sched_daemon_is_booted_out_waited_for_placed_bootstrapped_and_read_back(self):
        d = self.root / 'build/sched-9'
        d.mkdir(parents=True)
        for name, data in (('bigsurf-schedd', b'daemon'), ('bigsurf-sched', b'cli'), ('build-id.txt', b'abc\n')):
            (d / name).write_bytes(data)
        (d / 'rules.default.json').write_text(json.dumps({'thresholds': {'saver_battery_percent': 20}}))
        (d / 'org.bigsurf.schedd.plist').write_bytes(plistlib.dumps({
            'Label': 'org.bigsurf.schedd', 'ProgramArguments': [f'{B.PROV["SCHED_DIR"]}/bigsurf-schedd'],
            'RunAtLoad': True, 'KeepAlive': True}))
        raw = json.loads((self.root / 'm.json').read_text())
        raw['components'].insert(3, B.PROV['sched_component']('build/sched-9', root=self.root, rules_dir='rules',
                                                               after=('beat',)))
        (self.root / 'm.json').write_text(json.dumps(raw))
        out = self.root / 'installer-9'
        result = B.Builder(B.PROV['load_manifest'](self.root / 'm.json'), 9, out, root=self.root).build()
        self.assertIn('sched', result['components'])
        post = (out / 'scripts/postinstall').read_text()
        order = [post.index(x) for x in ('launchctl bootout system/org.bigsurf.schedd',
                                          'launchctl print system/org.bigsurf.schedd',
                                          '"$D/files/sched/2" \'/Library/Application Support/BigSurf/sched/rules.json\'',
                                          'launchctl bootstrap system /Library/LaunchDaemons/org.bigsurf.schedd.plist',
                                          'test -S /var/run/bigsurf-schedd.sock', 'rules.json differs after install')]
        self.assertEqual(order, sorted(order))
        self.assertIn('"saver_battery_percent": 0', (out / 'root/Library/BigSurf/Installer/tm-installer-9/files/sched/2')
                      .read_text())

    def test_touch_keyboard_agent_is_placed_waited_for_and_read_back(self):
        (self.root / 'tk').mkdir()
        (self.root / 'tk/bin').write_bytes(b'bin')
        (self.root / 'tk/a.plist').write_bytes(plistlib.dumps({'Label': 'org.bigsurf.touch-keyboard',
                                                               'ProgramArguments': ['/Library/Application Support/BigSurf/bin/k']}))
        raw = json.loads((self.root / 'm.json').read_text())
        raw['components'].insert(3, B.PROV['agent_component']('tk/bin', 'tk/a.plist', root=self.root, after=('beat',)))
        (self.root / 'm.json').write_text(json.dumps(raw))
        out = self.root / 'installer-9'
        B.Builder(B.PROV['load_manifest'](self.root / 'm.json'), 9, out, root=self.root).build()
        post = (out / 'scripts/postinstall').read_text()
        order = [post.index(x) for x in ('launchctl bootout "gui/$BS_CONSOLE/org.bigsurf.touch-keyboard"',
                                          'launchctl print "gui/$BS_CONSOLE"/org.bigsurf.touch-keyboard',
                                          'launchctl bootstrap "gui/$BS_CONSOLE" /Library/LaunchAgents/'
                                          'org.bigsurf.touch-keyboard.plist', 'k differs after install')]
        self.assertEqual(order, sorted(order))

    def test_pen_session_agent_follows_the_keyboard_agent_with_its_own_files(self):
        (self.root / 'tk').mkdir()
        for name, label in (('k', 'org.bigsurf.touch-keyboard'), ('p', 'org.bigsurf.pen-session')):
            (self.root / f'tk/{name}').write_bytes(name.encode())
            (self.root / f'tk/{name}.plist').write_bytes(plistlib.dumps(
                {'Label': label, 'ProgramArguments': [f'/Library/Application Support/BigSurf/bin/{name}', '--agent']}))
        raw = json.loads((self.root / 'm.json').read_text())
        # Listed before its dependency: the manifest order follows `after`, not the listing.
        raw['components'].insert(3, B.PROV['agent_component']('tk/p', 'tk/p.plist', root=self.root,
                                                               after=('touch-keyboard',), cid='pen-session'))
        raw['components'].insert(4, B.PROV['agent_component']('tk/k', 'tk/k.plist', root=self.root, after=('beat',)))
        (self.root / 'm.json').write_text(json.dumps(raw))
        out = self.root / 'installer-9'
        result = B.Builder(B.PROV['load_manifest'](self.root / 'm.json'), 9, out, root=self.root).build()
        self.assertLess(result['components'].index('touch-keyboard'), result['components'].index('pen-session'))
        base = out / 'root/Library/BigSurf/Installer' / result['name'] / 'files'
        self.assertEqual((base / 'pen-session/0').read_bytes(), b'p')
        self.assertEqual((base / 'touch-keyboard/0').read_bytes(), b'k')
        post = (out / 'scripts/postinstall').read_text()
        order = [post.index(x) for x in ('k differs after install',
                                          'launchctl bootout "gui/$BS_CONSOLE/org.bigsurf.pen-session"',
                                          'launchctl bootstrap "gui/$BS_CONSOLE" /Library/LaunchAgents/'
                                          'org.bigsurf.pen-session.plist', 'p differs after install')]
        self.assertEqual(order, sorted(order))

    def test_app_tool_is_placed_in_applications_and_a_disabled_entry_is_left_out(self):
        app = self.root / 'gl/T.app/Contents'
        (app / 'MacOS').mkdir(parents=True)
        (app / 'Info.plist').write_bytes(plistlib.dumps({'CFBundleExecutable': 'T', 'CFBundleIdentifier': 'org.t'}))
        (app / 'MacOS/T').write_bytes(b'exe')
        (app / 'MacOS/T').chmod(0o755)
        raw = json.loads((self.root / 'm.json').read_text())
        raw['components'].insert(3, B.PROV['tool_component']('gl/T.app', 'launcher', root=self.root,
                                                              apps_dir='/Applications'))
        # Its build is not on disk: a disabled entry is neither checked nor packaged.
        raw['components'].insert(4, {'id': 'va', 'kind': 'opt', 'enabled': False, 'after': ['probe'],
                                     'build': 'missing/va', 'prefix': '/opt/bigsurf-va', 'tree': 'missing/va/root',
                                     'tree_sha256': '0' * 64, 'binary': 'lib/x', 'binary_sha256': '0' * 64})
        (self.root / 'm.json').write_text(json.dumps(raw))
        out = self.root / 'installer-9'
        result = B.Builder(B.PROV['load_manifest'](self.root / 'm.json'), 9, out, root=self.root).build()
        self.assertIn('launcher', result['components'])
        self.assertNotIn('va', result['components'])
        listed = subprocess.run(['pkgutil', '--payload-files', out / 'BigSurf.pkg'], capture_output=True,
                                text=True, check=True).stdout
        self.assertNotIn('/va', listed)
        base = out / 'root/Library/BigSurf/Installer' / result['name'] / 'files/launcher'
        self.assertEqual(sorted(p.read_bytes() for p in base.iterdir()), sorted([b'exe', (app / 'Info.plist').read_bytes()]))
        post = (out / 'scripts/postinstall').read_text()
        self.assertNotIn('/opt/bigsurf-va', post)
        order = [post.index(x) for x in ("refusing to replace", 'rm -rf /Applications/T.app',
                                          "install -o root -g wheel -m 755 \"$D/files/launcher/",
                                          'codesign --verify --strict --deep /Applications/T.app',
                                          'T differs after install')]
        self.assertEqual(order, sorted(order))

    def opt_tree(self, build='va-9\n'):
        """A small /opt tree with a binary, a BUILD file, a config source and a LaunchAgent template."""
        tree = self.root / 'va/root/opt/bigsurf-va'
        (tree / 'lib/dri').mkdir(parents=True)
        (tree / 'lib/dri/iHD_drv_video.so').write_bytes(b'so')
        (tree / 'share').mkdir()
        (tree / 'share/sunshine.conf').write_bytes(b'cfg')
        if build is not None:
            (tree / 'BUILD').write_text(build)
        (self.root / 'va').mkdir(exist_ok=True)
        (self.root / 'va/agent.plist').write_bytes(plistlib.dumps({
            'Label': 'org.bigsurf.va', 'ProgramArguments': ['/opt/bigsurf-va/bin/va', '@HOME@/.config/va.conf']}))
        return B.PROV['opt_component'](
            'va', '/opt/bigsurf-va', 'lib/dri/iHD_drv_video.so', root=self.root,
            tree='va/root/opt/bigsurf-va', after=('beat',), agent_template='va/agent.plist',
            config=('share/sunshine.conf', '{home}/.config/sunshine/sunshine.conf'),
            shared_dir='/Users/Shared/bigsurf-va', enabled=True)

    def test_opt_tree_is_packaged_swapped_and_read_back(self):
        entry = self.opt_tree()
        raw = json.loads((self.root / 'm.json').read_text())
        raw['components'].insert(3, entry)
        (self.root / 'm.json').write_text(json.dumps(raw))
        out = self.root / 'installer-9'
        result = B.Builder(B.PROV['load_manifest'](self.root / 'm.json'), 9, out, root=self.root).build()
        self.assertIn('sh-n', result['checks'])
        self.assertIn('va', result['components'])
        # The payload carries exactly the tar the manifest pins.
        base = out / 'root/Library/BigSurf/Installer' / result['name']
        tar = (base / 'opt/va/tree.tar').read_bytes()
        self.assertEqual(hashlib.sha256(tar).hexdigest(), entry['tree_sha256'])
        self.assertIn('opt/va/tree.tar', (base / 'payload.sha256').read_text())
        listed = subprocess.run(['pkgutil', '--payload-files', out / 'BigSurf.pkg'], capture_output=True,
                                text=True, check=True).stdout
        self.assertIn('Library/BigSurf/Installer/tm-installer-9/opt/va/tree.tar', listed)
        # The agent template is staged unfilled: @HOME@ is the target's, not the builder's.
        self.assertIn(b'@HOME@', (base / 'opt/va/agent.plist').read_bytes())
        post = (out / 'scripts/postinstall').read_text()
        order = [post.index(x) for x in (
            'ACCOUNT=$(stat -f %Su /dev/console', 'launchctl bootout "gui/$BS_CONSOLE/org.bigsurf.va"',
            'rm -rf /opt/bigsurf-va.new', 'tar -xof "$D/opt/va/tree.tar" -C /opt/bigsurf-va.new',
            'chown -R root:wheel /opt/bigsurf-va.new', '= va-9',
            f'= {entry["binary_sha256"]}', 'rm -rf /opt/bigsurf-va.old',
            'mv /opt/bigsurf-va.new /opt/bigsurf-va',
            'sed "s|@HOME@|$ACCOUNT_HOME|g" "$D/opt/va/agent.plist"', 'plutil -lint "$ACCOUNT_HOME"/Library/LaunchAgents/'
            'org.bigsurf.va.plist', '[ -f "$ACCOUNT_HOME"/.config/sunshine/sunshine.conf ] || install',
            'chown "$ACCOUNT" /Users/Shared/bigsurf-va',
            'launchctl bootstrap "gui/$BS_CONSOLE" "$ACCOUNT_HOME"/Library/LaunchAgents/org.bigsurf.va.plist',
            'differs after install', '/opt/bigsurf-va is not root:wheel')]
        self.assertEqual(order, sorted(order))
        # The job is loaded from the agent plist, not from the config file the same entry places.
        bootstrap = post[post.index('launchctl bootstrap'):].splitlines()[0]
        self.assertTrue(bootstrap.endswith('Library/LaunchAgents/org.bigsurf.va.plist'), bootstrap)
        self.assertNotIn('/Library/LaunchAgents/org.bigsurf.va.plist\'', post)   # the home is expanded, not literal

    def test_a_tree_that_does_not_match_its_pin_is_refused(self):
        entry = self.opt_tree()
        b = B.Builder(B.PROV['load_manifest'](self.root / 'm.json'), 9, self.root / 'unused', root=self.root)
        b.payload.mkdir(parents=True)
        with self.assertRaisesRegex(ValueError, 'the tree tar is'):
            b.part_opt({**entry, 'tree_sha256': '0' * 64})

    @unittest.skipUnless((B.ROOT / 'private/platform/provision-manifest.json').exists(), 'needs the private manifest')
    def test_the_real_manifest_opt_entry_packages_the_tree_it_pins(self):
        real = B.PROV['load_manifest'](B.ROOT / 'private/platform/provision-manifest.json')
        va = next(c for c in real['components'] if c['id'] == 'va')
        if not (B.ROOT / va['tree']).is_dir():
            self.skipTest(f'{va["tree"]} is not on disk')
        mine = self.root / 'real.json'
        mine.write_text(json.dumps({'schema': 1, 'name': 'real', 'components': [
            {'id': 'probe', 'kind': 'probe', 'after': []}, {**va, 'enabled': True},
            {'id': 'inert', 'kind': 'boot-args', 'after': ['va'], 'value': INERT},
            {'id': 'everyday', 'kind': 'boot-args', 'after': ['inert'], 'value': EVERYDAY}]}))
        out = self.root / 'installer-9'
        result = B.Builder(B.PROV['load_manifest'](mine), 9, out, root=B.ROOT).build()
        base = out / 'root/Library/BigSurf/Installer' / result['name']
        self.assertEqual(hashlib.sha256((base / 'opt/va/tree.tar').read_bytes()).hexdigest(), va['tree_sha256'])
        post = (out / 'scripts/postinstall').read_text()
        self.assertIn(f'"$(shasum -a 256 /opt/bigsurf-va.new/{va["binary"]} | cut -c1-64)" = {va["binary_sha256"]}', post)
        on_disk = hashlib.sha256((B.ROOT / va['tree'] / va['binary']).read_bytes()).hexdigest()
        self.assertEqual(on_disk, va['binary_sha256'])

    def test_existing_output_is_refused(self):
        out = self.root / 'installer-9'
        out.mkdir()
        with self.assertRaisesRegex(ValueError, 'exists'):
            B.Builder(self.manifest, 9, out, root=self.root).build()


if __name__ == '__main__':
    unittest.main()
