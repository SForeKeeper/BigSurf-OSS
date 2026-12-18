"""Tests for tools/stage-xe.py: sysctl write validation, reads, boot-args plan, kit install/uninstall.

A fake transport stands in for ssh and a fake runner for tools/surface.py; nothing contacts the Surface.
"""

import contextlib
import hashlib
import importlib.util
import io
import json
import os
from pathlib import Path
import plistlib
import re
import struct
import subprocess
import tarfile
import tempfile
import unittest

HERE = Path(__file__).resolve().parent
ROOT = HERE.parents[1]


def load(name, path):
    spec = importlib.util.spec_from_file_location(name, ROOT / path)
    module = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(module)
    return module


st = load('stage_xe', 'tools/stage-xe.py')


class FakeTransport:
    def __init__(self, answers=None, host='me@surface', password='pw'):
        self.host, self.sudo_password = host, password
        self.answers = answers or {}
        self.calls = []

    def run(self, command, data=None, timeout=300, secret=False):
        self.calls.append((command, data, secret))
        answer = self.answers.get(command, (0, b''))
        if callable(answer):
            answer = answer()
        code, out = answer
        return st.Result(code, out, b'' if code == 0 else b'sysctl: Resource busy\n')


class WriteTests(unittest.TestCase):
    def test_validation(self):
        self.assertEqual(st.check_write('stage', 2)[:2], ('stage', '2'))
        self.assertEqual(st.check_write('stage', 'abort')[:2], ('stage', '99'))
        self.assertEqual(st.check_write('wdog', 0)[1], '0')
        self.assertEqual(st.check_write('env', 'xe.pg=0 xe.engines=rcs0,bcs0')[1], 'xe.pg=0 xe.engines=rcs0,bcs0')
        self.assertEqual(st.check_write('env', '')[1], '')
        self.assertEqual(st.write_command('env', 'xe.pg=1 xe.guard=0')[0],
                         "sudo -S -p '' /usr/sbin/sysctl -w 'debug.bigsurfxe_env=xe.pg=1 xe.guard=0'")
        self.assertEqual(st.write_command('env', 'xe.pg=1 xe.guard=0', 'helper')[0],
                         "sudo -n /usr/local/libexec/bigsurf-esp xe-stage env 'xe.pg=1 xe.guard=0'")
        self.assertEqual(st.check_write('ggtt_scan_full', 1)[2], ['xe-stage', 'scan-full', '1'])
        for name, value in (('stage', 0), ('stage', 7), ('stage', 98), ('stage', '2; reboot'), ('stage', True),
                            ('rc6', 0), ('wdog', 4), ('wdog', 601), ('env', 'a=b  c=d'), ('env', 'a=$(x)'), ('env', 'novalue'),
                            ('env', 'x' * 512), ('clear_guard', 0), ('ggtt_scan_full', 2), ('progress', 1),
                            ('uapi', 2), ('uapi', -1), ('uapi', '1; reboot')):
            with self.subTest(name=name, value=value), self.assertRaises(st.StageError):
                st.check_write(name, value)

    def test_uapi_window_write(self):
        # D2 (PLAN section 5.1 item 3): debug.bigsurfxe_uapi 1 opens, 0 closes; no helper verb exists for it
        self.assertEqual(st.write_command('uapi', 1), ("sudo -S -p '' /usr/sbin/sysctl -w debug.bigsurfxe_uapi=1", True))
        self.assertEqual(st.write_command('uapi', '0')[0], "sudo -S -p '' /usr/sbin/sysctl -w debug.bigsurfxe_uapi=0")
        with self.assertRaisesRegex(st.StageError, 'no verb'):
            st.write_command('uapi', 1, 'helper')
        t = FakeTransport()
        self.assertTrue(st.sysctl_write(t, 'uapi', 1)['ok'])
        self.assertEqual(t.calls, [("sudo -S -p '' /usr/sbin/sysctl -w debug.bigsurfxe_uapi=1", b'pw\n', True)])

    def test_commands(self):
        command, password = st.write_command('stage', 3)
        self.assertEqual(command, "sudo -S -p '' /usr/sbin/sysctl -w debug.bigsurfxe_stage=3")
        self.assertTrue(password)
        command, password = st.write_command('env', 'xe.pg=1', sudo='helper')
        self.assertEqual(command, 'sudo -n /usr/local/libexec/bigsurf-esp xe-stage env xe.pg=1')
        self.assertFalse(password)
        self.assertEqual(st.write_command('stage', 'abort', 'helper')[0],
                         'sudo -n /usr/local/libexec/bigsurf-esp xe-stage 99')
        with self.assertRaises(st.StageError):
            st.write_command('stage', 1, sudo='doas')

    def test_sysctl_write_sends_password_on_stdin_only(self):
        t = FakeTransport()
        record = st.request_stage(t, 2)
        self.assertTrue(record['ok'])
        command, data, secret = t.calls[0]
        self.assertNotIn('pw', command)
        self.assertEqual((data, secret), (b'pw\n', True))
        record = st.request_stage(t, 'rc6', sudo='helper')
        self.assertEqual(t.calls[1], ('sudo -n /usr/local/libexec/bigsurf-esp xe-stage rc6', None, False))
        with self.assertRaises(st.StageError):
            st.sysctl_write(FakeTransport(password=None), 'stage', 1)

    def test_refused_write(self):
        t = FakeTransport({"sudo -S -p '' /usr/sbin/sysctl -w debug.bigsurfxe_stage=4": (1, b'')})
        record = st.request_stage(t, 4)
        self.assertFalse(record['ok'])
        self.assertIn('busy', record['stderr'])


class ReadTests(unittest.TestCase):
    def test_parse_sysctls(self):
        text = ('state=gated:2\nstage=2\nrunning=0\nprogress=2007\nsummary=s1=1 s2=1 s3=0 s4=0 s5=0 s6=0 r=0\n'
                'wdog=0\nenv=\nuapi=\x01absent\n')
        parsed = st.parse_sysctls(text)
        self.assertEqual(parsed['summary'], 's1=1 s2=1 s3=0 s4=0 s5=0 s6=0 r=0')
        self.assertEqual(parsed['env'], '')
        self.assertIsNone(parsed['uapi'])   # a d1 kit has no debug.bigsurfxe_uapi
        self.assertEqual(st.parse_sysctls(text.replace('uapi=\x01absent', 'uapi=1'))['uapi'], '1')
        absent = st.parse_sysctls(''.join(f'{o}=\x01absent\n' for o in st.READ_OIDS))
        self.assertEqual(set(absent.values()), {None})
        with self.assertRaises(st.StageError):
            st.parse_sysctls('state=armed-idle\n')
        with self.assertRaises(st.StageError):
            st.parse_sysctls(text + 'bogus=1\n')

    def test_results_and_boot_args(self):
        t = FakeTransport({st.RESULTS_COMMAND: (0, struct.pack('<8i', 0, 1, -1006, 0, 0, 0, 0, 0)),
                           st.BOOT_ARGS_COMMAND: (0, b'keepsyms=1 tlbto_us=0\n\x01\nboot-args\tkeepsyms=1\n')})
        self.assertEqual(st.read_results(t), [0, 1, -1006, 0, 0, 0, 0, 0])
        self.assertEqual(st.read_boot_args(t), {'running': 'keepsyms=1 tlbto_us=0', 'nvram': 'keepsyms=1'})
        self.assertIsNone(st.read_results(FakeTransport({st.RESULTS_COMMAND: (1, b'')})))
        # profile d2: int32[9], index 8 = U (A-K1-1); any other size is unreadable
        d2 = FakeTransport({st.RESULTS_COMMAND: (0, struct.pack('<9i', 0, 1, 1, 1, 1, 1, 0, 0, 1))})
        self.assertEqual(st.read_results(d2), [0, 1, 1, 1, 1, 1, 0, 0, 1])
        for size in (28, 40, 0):
            self.assertIsNone(st.read_results(FakeTransport({st.RESULTS_COMMAND: (0, b'\0' * size)})))
        stats = b'\x01\0\0\0' + b'\0' * 772
        self.assertEqual(st.read_uapi_stats(FakeTransport({st.UAPI_STATS_COMMAND: (0, stats)})), stats)
        self.assertIsNone(st.read_uapi_stats(FakeTransport({st.UAPI_STATS_COMMAND: (1, b'')})))
        self.assertEqual(st.UAPI_STATS_COMMAND, '/usr/sbin/sysctl -b debug.bigsurfxe_uapi_stats')
        unset = FakeTransport({st.BOOT_ARGS_COMMAND: (0, b'keepsyms=1\n\x01\n')})
        self.assertIsNone(st.read_boot_args(unset)['nvram'])


class BootArgsTests(unittest.TestCase):
    def test_plan(self):
        plan = st.boot_args_plan('keepsyms=1 debug=0x100 -v tlbto_us=0 msgbuf=4194304')
        self.assertEqual(plan['proposed'], 'keepsyms=1 debug=0x100 tlbto_us=0 msgbuf=4194304 bigsurfxe=1')
        self.assertEqual((plan['added'], plan['removed']), (['bigsurfxe=1'], ['-v']))
        self.assertEqual(plan['command'], "python3 -I tools/surface.py boot-args "
                                          "'keepsyms=1 debug=0x100 tlbto_us=0 msgbuf=4194304 bigsurfxe=1'")
        plan = st.boot_args_plan('keepsyms=1 tlbto_us=5 bigsurfxe=0 bigsurf-display=1 bigsurf-ggtt-start=0x1')
        self.assertEqual(plan['proposed'], 'keepsyms=1 tlbto_us=0 bigsurfxe=1')
        self.assertEqual(plan['removed'], ['tlbto_us=5', 'bigsurfxe=0', 'bigsurf-display=1', 'bigsurf-ggtt-start=0x1'])
        same = st.boot_args_plan('keepsyms=1 tlbto_us=0 bigsurfxe=1')
        self.assertFalse(same['changed'])
        disarm = st.boot_args_plan('keepsyms=1 tlbto_us=0 bigsurfxe=1 -v', arm=False)
        self.assertEqual((disarm['proposed'], disarm['removed']), ('keepsyms=1 tlbto_us=0 -v', ['bigsurfxe=1']))
        self.assertEqual(st.boot_args_plan('')['proposed'], 'tlbto_us=0 bigsurfxe=1')


def make_kit(root):
    """A minimal prepare-xe-kit.py-shaped output (manifest re-hashes kit/ and uninstall-kit/)."""
    out = root / 'xe-kit'
    for part, config in (('kit', b'staged-config'), ('uninstall-kit', b'base-config')):
        (out / part).mkdir(parents=True)
        (out / part / 'config.plist').write_bytes(config)
        (out / part / 'kit.json').write_text(json.dumps({'name': part, 'holder': 'D', 'risk': 'attended',
                                                          'description': 'x'}))
    manifest = {'schema': 1, 'tool': 'tools/prepare-xe-kit.py',
                'base_config_sha256': hashlib.sha256(b'base-config').hexdigest(),
                'staged_config_sha256': hashlib.sha256(b'staged-config').hexdigest(),
                'kit_files': st.tree_hashes(out)}
    (out / 'manifest.json').write_text(json.dumps(manifest))
    return out


class KitTests(unittest.TestCase):
    def setUp(self):
        self.tmp = tempfile.TemporaryDirectory()
        self.root = Path(self.tmp.name)
        self.kit = make_kit(self.root)
        self.access = self.root / 'access.json'
        self.access.write_text(json.dumps({'user': 'me', 'host': 'surface', 'sudo_password': 'pw'}))
        self.runs = []

    def tearDown(self):
        self.tmp.cleanup()

    def esp(self, config):
        return FakeTransport({f'cat {st.MOUNT}/EFI/OC/config.plist': (0, config)})

    def runner(self, argv):
        self.runs.append(argv)
        return st.Result(0)

    def test_install_from_base(self):
        t = self.esp(b'base-config')
        record = st.install(self.kit, t, runner=self.runner, access_path=self.access)
        self.assertTrue(record['performed'])
        self.assertEqual(self.runs[0][-2:], ['install', str(self.kit.resolve() / 'kit')])
        self.assertEqual(self.runs[0][1], '-I')
        commands = [c for c, _, _ in t.calls]
        self.assertEqual(commands, [f'sudo -n {st.HELPER} mount-ro', f'cat {st.MOUNT}/EFI/OC/config.plist',
                                    f'sudo -n {st.HELPER} unmount'])

    def test_install_refuses_foreign_esp_config(self):
        with self.assertRaisesRegex(st.StageError, 'another lane'):
            st.install(self.kit, self.esp(b'someone-else'), runner=self.runner, access_path=self.access)
        self.assertEqual(self.runs, [])
        st.install(self.kit, self.esp(b'someone-else'), runner=self.runner, access_path=self.access, force_base=True)
        self.assertEqual(len(self.runs), 1)

    def test_install_is_idempotent(self):
        record = st.install(self.kit, self.esp(b'staged-config'), runner=self.runner, access_path=self.access)
        self.assertFalse(record['performed'])
        self.assertEqual(self.runs, [])

    def test_uninstall(self):
        with self.assertRaisesRegex(st.StageError, 'nothing of ours'):
            st.uninstall(self.kit, self.esp(b'base-config'), runner=self.runner, access_path=self.access)
        st.uninstall(self.kit, self.esp(b'staged-config'), runner=self.runner, access_path=self.access, reboot=True)
        self.assertEqual(self.runs[0][-3:], ['install', str(self.kit.resolve() / 'uninstall-kit'), '--reboot'])

    def test_kit_tamper_and_host(self):
        other = FakeTransport({f'cat {st.MOUNT}/EFI/OC/config.plist': (0, b'base-config')}, host='me@elsewhere')
        with self.assertRaisesRegex(st.StageError, 'differs'):
            st.install(self.kit, other, runner=self.runner, access_path=self.access)
        (self.kit / 'kit/config.plist').write_bytes(b'edited')
        with self.assertRaisesRegex(st.StageError, 'differs from its manifest'):
            st.verify_kit(self.kit)
        with self.assertRaisesRegex(st.StageError, 'no manifest'):
            st.verify_kit(self.root)

    def test_surface_failure(self):
        with self.assertRaisesRegex(st.StageError, 'exit 1'):
            st.install(self.kit, self.esp(b'base-config'), runner=lambda argv: st.Result(1),
                       access_path=self.access)

    def test_real_prepare_output_verifies(self):
        """A kit made by prepare-xe-kit.py itself passes verify_kit (shared manifest contract)."""
        prep = load('prepare_xe_kit_for_stage', 'tools/prepare-xe-kit.py')
        build = self.root / 'build'
        (build / 'BigSurfXe.kext/Contents/MacOS').mkdir(parents=True)
        blob = b'guc' * 300
        (build / 'BigSurfXe.kext/Contents/Info.plist').write_bytes(plistlib.dumps({
            'CFBundleExecutable': 'BigSurfXe', 'CFBundleIdentifier': 'org.bigsurf.BigSurfXe',
            'CFBundlePackageType': 'KEXT', 'CFBundleShortVersionString': '0.1.0', 'CFBundleVersion': '0.1.0',
            'IOKitPersonalities': {'BigSurfXe': dict(prep.PERSONALITY)}, 'OSBundleCompatibleVersion': '0.1.0',
            'OSBundleLibraries': dict(prep.LIBRARIES), 'OSBundleRequired': 'Root'}))
        binary = struct.pack('<8I', 0xFEEDFACF, 0x01000007, 3, 11, 0, 0, 0, 0) + blob + hashlib.sha256(blob).digest()
        (build / 'BigSurfXe.kext/Contents/MacOS/BigSurfXe').write_bytes(binary)
        digest = hashlib.sha256(blob).hexdigest()
        verdicts = [{'check': 'T-BUNDLE', 'pass': True, 'details': {'binary_sha256': hashlib.sha256(binary).hexdigest()}},
                    {'check': 'T-FW', 'pass': True, 'details': {'embedded': [
                        {'name': 'xe/lnl_guc_70.bin', 'size': len(blob), 'table_sha256': digest,
                         'embedded_sha256': digest}]}}]
        (build / 'build.json').write_text(json.dumps({
            'pass': True, 'failure': None, 'candidate_complete': True, 'candidate_only': True,
            'hardware_qualified': False, 'installation_performed': False, 'verdicts': verdicts}))
        lock = self.root / 'lock'
        lock.write_text('name\tpath\tsize\tsha256\n'
                        f'xe/lnl_guc_70.bin\txe/lnl_guc_70.bin\t{len(blob)}\t{hashlib.sha256(blob).hexdigest()}\n')
        base = self.root / 'base'
        base.mkdir()
        (base / 'kit.json').write_text(json.dumps({'name': 'b', 'holder': 'B', 'risk': 'attended', 'description': 'd'}))
        (base / 'config.plist').write_bytes(plistlib.dumps({'Kernel': {'Add': []}}))
        validator = self.root / 'ocv'
        validator.write_text('#!/bin/sh\nexit 0\n')
        os.chmod(validator, 0o755)
        prep.prepare(build, base, 'xe-d1-300', '300', self.root / 'made', validator=validator, lock=lock)
        manifest = st.verify_kit(self.root / 'made')
        self.assertEqual(manifest['base_config_sha256'], hashlib.sha256((base / 'config.plist').read_bytes()).hexdigest())


def make_userland_kit(root, kit_id='bsxe-probe-007'):
    """A bundle/build.py-shaped output: <root>/<id>/kit/ with kit.json hashing every other file."""
    kit = root / kit_id / 'kit'
    files = {'bin/bsxe-xe': b'\xcf\xfa\xed\xfexe', 'bin/bsxe-vk': b'\xcf\xfa\xed\xfevk',
             'lib/libdrm.2.dylib': b'drm', 'share/vulkan/icd.d/intel_icd.x86_64.json': b'{}',
             'BigSurfXeProbe.app/Contents/MacOS/BigSurfXeProbe': b'\xcf\xfa\xed\xfeprobe',
             'BigSurfXeProbe.app/Contents/Info.plist': b'<plist/>'}
    for rel, data in files.items():
        (kit / rel).parent.mkdir(parents=True, exist_ok=True)
        (kit / rel).write_bytes(data)
        os.chmod(kit / rel, 0o755 if b'\xcf\xfa' in data else 0o644)
    meta = {'schema': 1, 'tool': 'userspace/BigSurfXe/bundle/build.py', 'id': kit_id, 'files': st.tree_hashes(kit)}
    (kit / 'kit.json').write_text(json.dumps(meta))
    return kit.parent


class FakeHome:
    """Executes push-userland's remote commands against a local directory standing in for the ssh user's $HOME,
    with /bin/sh (no ssh). Only the fixed command shapes push_userland sends are accepted."""

    def __init__(self, test, home, host='me@surface'):
        self.test, self.home, self.host, self.sudo_password = test, home, host, 'pw'
        self.calls = []

    lease = '{"holder": "D"}'

    def run(self, command, data=None, timeout=300, secret=False):
        self.calls.append(command)
        if command == st.LEASE_COMMAND:
            return st.Result(0, self.lease.encode(), b'')
        self.test.assertNotIn('sudo', command)
        for word in re.findall(r'"([^"]*)"', command):
            self.test.assertTrue(word.startswith('$HOME/bigsurf-xe'), command)   # never outside ~/bigsurf-xe
        done = subprocess.run(['/bin/sh', '-c', command], input=data, capture_output=True,
                              env={'HOME': str(self.home), 'PATH': '/usr/bin:/bin'}, timeout=timeout)
        return st.Result(done.returncode, done.stdout, done.stderr)


class PushUserlandTests(unittest.TestCase):
    def setUp(self):
        self.tmp = tempfile.TemporaryDirectory()
        self.root = Path(self.tmp.name)
        self.kit = make_userland_kit(self.root)
        self.home = self.root / 'home'
        self.home.mkdir()
        self.access = self.root / 'access.json'
        self.access.write_text(json.dumps({'user': 'me', 'host': 'surface', 'sudo_password': 'pw'}))

    def tearDown(self):
        self.tmp.cleanup()

    def test_dry_run_writes_nothing(self):
        t = FakeHome(self, self.home)
        record = st.push_userland(self.kit, t, dry_run=True, access_path=self.access)
        self.assertEqual((record['performed'], record['kit_id'], record['files']), (False, 'bsxe-probe-007', 7))
        self.assertEqual(list(self.home.iterdir()), [])
        self.assertEqual(len(t.calls), 2)   # the lease, then only the hash listing
        self.assertEqual(t.calls[0], st.LEASE_COMMAND)

    def test_push_verifies_and_is_idempotent(self):
        t = FakeHome(self, self.home)
        record = st.push_userland(self.kit / 'kit', t, access_path=self.access)
        self.assertTrue(record['performed'])
        remote = self.home / 'bigsurf-xe/bsxe-probe-007'
        self.assertEqual(st.tree_hashes(remote), st.tree_hashes(self.kit / 'kit'))
        self.assertTrue(os.access(remote / 'bin/bsxe-xe', os.X_OK))
        self.assertFalse(os.access(remote / 'lib/libdrm.2.dylib', os.X_OK))
        self.assertEqual(os.stat(self.home / 'bigsurf-xe').st_mode & 0o777, 0o700)
        self.assertEqual(list((self.home / 'bigsurf-xe/.incoming').iterdir()), [])
        again = st.push_userland(self.kit, t, access_path=self.access)
        self.assertFalse(again['performed'])
        self.assertIn('identical', again['reason'])

    def test_loader_kit_is_pushed_under_the_same_checks(self):
        """The ANV loader kit (userspace/BigSurfXe/icd/build.py) is copied below ~/bigsurf-xe/ like the D2 kit, and a
        file that no longer matches its kit.json stops the push before the Surface is written."""
        for index, tool in enumerate((st.ICD_KIT_TOOL, st.WSI_TOOLS_KIT_TOOL, st.WINE_DXVK_KIT_TOOL), start=1):
            kit_id = f'vulkan-icd-00{index}'
            loader = make_userland_kit(self.root / f'loader-{index}', kit_id=kit_id)
            meta = json.loads((loader / 'kit/kit.json').read_text())
            meta['tool'] = tool
            (loader / 'kit/kit.json').write_text(json.dumps(meta))
            t = FakeHome(self, self.home)
            self.assertTrue(st.push_userland(loader, t, access_path=self.access)['performed'])
            self.assertEqual(st.tree_hashes(self.home / f'bigsurf-xe/{kit_id}'), st.tree_hashes(loader / 'kit'))
            (loader / 'kit/lib/libdrm.2.dylib').write_bytes(b'another libdrm')
            with self.assertRaisesRegex(st.StageError, 'differs from its kit.json'):
                st.push_userland(loader, t, access_path=self.access)

    def test_refusals(self):
        t = FakeHome(self, self.home)
        st.push_userland(self.kit, t, access_path=self.access)
        other = make_userland_kit(self.root / 'other')
        (other / 'kit/lib/libdrm.2.dylib').write_bytes(b'drm2')
        meta = json.loads((other / 'kit/kit.json').read_text())
        meta['files'] = st.tree_hashes(other / 'kit', skip=('kit.json',))
        (other / 'kit/kit.json').write_text(json.dumps(meta))
        with self.assertRaisesRegex(st.StageError, 'never overwritten'):
            st.push_userland(other, t, access_path=self.access)
        (self.kit / 'kit/bin/bsxe-vk').write_bytes(b'tampered')
        with self.assertRaisesRegex(st.StageError, 'differs from its kit.json'):
            st.push_userland(self.kit, t, access_path=self.access)
        with self.assertRaisesRegex(st.StageError, 'no kit.json'):
            st.verify_userland_kit(self.root)
        with self.assertRaisesRegex(st.StageError, 'differs'):
            st.push_userland(other, FakeHome(self, self.home, host='me@elsewhere'), access_path=self.access)
        held = FakeHome(self, self.home)
        held.lease = '{"holder": "B"}'
        with self.assertRaisesRegex(st.StageError, "held by 'B'"):
            st.push_userland(other, held, access_path=self.access)
        for bad in ('../x', '-rf', 'a b', '$(id)', ''):
            with self.subTest(kit_id=bad), self.assertRaises(st.StageError):
                st.userland_dir(bad)

    def test_staged_copy_mismatch_is_refused(self):
        class Corrupting(FakeHome):
            def run(self, command, data=None, timeout=300, secret=False):
                if data:   # change one file's bytes in transit
                    data = data.replace(b'drm', b'DRM', 1)
                return super().run(command, data, timeout, secret)
        with self.assertRaisesRegex(st.StageError, 'staged copy differs'):
            st.push_userland(self.kit, Corrupting(self, self.home), access_path=self.access)
        self.assertFalse((self.home / 'bigsurf-xe/bsxe-probe-007').exists())

    def test_tar_is_deterministic(self):
        first = st.kit_tar(self.kit / 'kit')
        os.utime(self.kit / 'kit/bin/bsxe-xe', (1, 1))
        self.assertEqual(st.kit_tar(self.kit / 'kit'), first)
        with tarfile.open(fileobj=io.BytesIO(first)) as tar:
            names = tar.getnames()
        self.assertEqual(names, sorted(names))


class CliTests(unittest.TestCase):
    def test_stage_scan_full_writes_first(self):
        t = FakeTransport()
        original = st.make_transport
        st.make_transport = lambda host, access: t
        try:
            with contextlib.redirect_stdout(io.StringIO()), contextlib.redirect_stderr(io.StringIO()):
                self.assertEqual(st.main(['stage', '2', '--scan-full', '1']), 0)
        finally:
            st.make_transport = original
        self.assertEqual([c for c, _, _ in t.calls],
                         ["sudo -S -p '' /usr/sbin/sysctl -w debug.bigsurfxe_ggtt_scan_full=1",
                          "sudo -S -p '' /usr/sbin/sysctl -w debug.bigsurfxe_stage=2"])

    def test_bad_value_exits_2(self):
        with tempfile.TemporaryDirectory() as tmp:
            access = Path(tmp) / 'a.json'
            access.write_text(json.dumps({'user': 'u', 'host': 'h', 'sudo_password': 'p'}))
            err = io.StringIO()
            with contextlib.redirect_stderr(err):
                self.assertEqual(st.main(['--access', str(access), 'wdog', '3']), 2)
            self.assertIn('5..600', err.getvalue())
            with contextlib.redirect_stderr(io.StringIO()):
                self.assertEqual(st.main(['--access', str(Path(tmp) / 'none.json'), 'status']), 2)



class RamScanoutBootArgsTests(unittest.TestCase):
    """#102 boot_args_plan(ram=True): the combined boot on top of DisplayEarly's tokens."""
    DISPLAY = ('keepsyms=1 -v tlbto_us=0 bigsurfwifi=1 bigsurf-ram=3 bigsurf-ggtt-start=0x1000000 '
               'bigsurf-ggtt-bytes=0x1000000')

    def test_keep_and_drop(self):
        keep = st.boot_args_plan(self.DISPLAY + ' bigsurf-display=1 bigsurfxe=0', ram=True, tlbto='keep')
        self.assertEqual(keep['proposed'], 'keepsyms=1 tlbto_us=0 bigsurfwifi=1 bigsurf-ram=3 '
                                           'bigsurf-ggtt-start=0x1000000 bigsurf-ggtt-bytes=0x1000000 bigsurfxe=1 '
                                           'bigsurf-ram-xe=1')
        self.assertEqual(keep['removed'], ['-v', 'bigsurf-display=1', 'bigsurfxe=0'])
        self.assertEqual(keep['added'], ['bigsurfxe=1', 'bigsurf-ram-xe=1'])
        self.assertEqual(keep['tlbto'], {'choice': 'keep', 'kept': ['tlbto_us=0']})
        self.assertTrue(keep['ram_scanout'])
        drop = st.boot_args_plan(self.DISPLAY, ram=True, tlbto='drop')
        self.assertNotIn('tlbto_us=0', drop['proposed'].split())
        self.assertEqual(drop['removed'], ['-v', 'tlbto_us=0'])
        for plan in (keep, drop):   # stable once applied; never adds tlbto_us=0
            self.assertFalse(st.boot_args_plan(plan['proposed'], ram=True, tlbto=plan['tlbto']['choice'])['changed'])
            self.assertNotIn('tlbto_us=0', plan['added'])
        # #44: bigsurf-display=2 (the adopting framebuffer, no GFX0 open) is kept only in a RAM-scanout plan.
        adopt = st.boot_args_plan(self.DISPLAY + ' bigsurf-display=2 bigsurf-display=1', ram=True, tlbto='keep')
        self.assertIn('bigsurf-display=2', adopt['proposed'].split())
        self.assertEqual(adopt['removed'], ['-v', 'bigsurf-display=1'])
        self.assertNotIn('bigsurf-display=2', st.boot_args_plan(self.DISPLAY + ' bigsurf-display=2')['proposed'])
        nonzero = st.boot_args_plan(self.DISPLAY.replace('tlbto_us=0', 'tlbto_us=5'), ram=True, tlbto='keep')
        self.assertIn('tlbto_us=5', nonzero['proposed'].split())
        # the same proposal as tools/stage-display.py --mode ram-early-xe (token order included)
        self.assertTrue(keep['proposed'].endswith('bigsurfxe=1 bigsurf-ram-xe=1'))

    def test_refusals_and_d1_unchanged(self):
        for tlbto in (None, 'auto'):
            with self.subTest(tlbto=tlbto), self.assertRaisesRegex(st.StageError, 'keep|drop'):
                st.boot_args_plan(self.DISPLAY, ram=True, tlbto=tlbto)
        with self.assertRaisesRegex(st.StageError, 'belongs to'):
            st.boot_args_plan(self.DISPLAY, tlbto='keep')
        with self.assertRaisesRegex(st.StageError, 'bigsurf-ram=3'):
            st.boot_args_plan('keepsyms=1 bigsurf-ram=2', ram=True, tlbto='keep')
        with self.assertRaisesRegex(st.StageError, 'bigsurf-ggtt-bytes'):
            st.boot_args_plan('bigsurf-ram=3 bigsurf-ggtt-start=0x1000000', ram=True, tlbto='keep')
        d1 = st.boot_args_plan(self.DISPLAY + ' bigsurf-ram-xe=1')
        self.assertEqual(d1['proposed'], 'keepsyms=1 tlbto_us=0 bigsurfwifi=1 bigsurfxe=1')   # D1 drops them all
        self.assertNotIn('ram_scanout', d1)
        disarm = st.boot_args_plan(self.DISPLAY + ' bigsurfxe=1 bigsurf-ram-xe=1', arm=False, ram=True)
        self.assertEqual(disarm['removed'], ['bigsurfxe=1'])   # --disarm stays "remove bigsurfxe=*"
        self.assertEqual(st.RAM_SCANOUT_PREFIXES, ('bigsurf-ram', 'bigsurf-ggtt-'))

    def test_cli_refuses_before_ssh(self):
        for argv in (['boot-args', '--ram-scanout'], ['boot-args', '--tlbto', 'keep'],
                     ['boot-args', '--disarm', '--ram-scanout', '--tlbto', 'drop']):
            with self.subTest(argv=argv), contextlib.redirect_stderr(io.StringIO()) as err, \
                    tempfile.TemporaryDirectory() as tmp:
                self.assertEqual(st.main(['--access', str(Path(tmp) / 'none.json')] + argv), 2)
                self.assertIn('tlbto' if '--disarm' not in argv else 'disarm', err.getvalue())


class XeDisplayBootArgsTests(unittest.TestCase):
    """The retired exact flag is compatibility input: plans keep it unchanged and never require it."""
    DAILY = ('keepsyms=1 bigsurf-ram=3 bigsurf-ggtt-start=0x1000000 bigsurf-ggtt-bytes=0x3000000 bigsurfxe=1 '
             'bigsurf-ram-xe=1 bigsurf-display=2 bigsurf-present=1 bigsurf-accel-boot=1 bigsurf-drm-diag=1')

    def test_legacy_exact_flag_is_harmless(self):
        legacy = self.DAILY + ' bigsurf-xe-display=1'
        kept = st.boot_args_plan(legacy, ram=True, tlbto='keep')
        self.assertFalse(kept['changed'])
        self.assertEqual(kept['proposed'], legacy)
        self.assertNotIn('bigsurf-xe-display=1', kept['added'])
        plain = st.boot_args_plan(self.DAILY, ram=True, tlbto='keep')
        self.assertFalse(plain['changed'])
        self.assertNotIn('bigsurf-xe-display=1', plain['proposed'])


if __name__ == '__main__':
    unittest.main()
