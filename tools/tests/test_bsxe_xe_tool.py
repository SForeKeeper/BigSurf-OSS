"""Exercise the BigSurfXe command line against a host fake and check the ioctl ABI shared with the kext.

The host build supplies the production binaries, ABI probes and transport tests. Set BSXE_XE_BUILD to reuse
a finished build. The fake injects device errors and corrupts stores without opening a device.
"""

import json
import os
from pathlib import Path
import platform
import re
import subprocess
import sys
import tempfile
import unittest

HERE = Path(__file__).resolve().parent
ROOT = HERE.parents[1]
SOURCE = ROOT / 'userspace/BigSurfXe'
KEXT = ROOT / 'kexts/BigSurfXe'
FIXTURES = HERE / 'fixtures/xe/uapi'
BUILD = None
_TEMP = None

LIVE = ('opens-live', 'umaps-live', 'umap-bytes-live', 'xe-files-live', 'bo-live', 'bo-bytes-live', 'vm-live',
        'execq-live', 'syncobj-live')

# Struct sizes derived by hand from the field lists in Linux 6.14 xe_drm.h, drm-kmod drm.h and nmx_drm_uapi.h
# (LP64, natural alignment); an independent oracle for the compiled probe.
SIZES = {
    'drm_version': 64, 'drm_gem_close': 8, 'drm_get_cap': 16, 'drm_prime_handle': 12, 'drm_pciinfo': 16,
    'drm_syncobj_create': 8, 'drm_syncobj_destroy': 8, 'drm_syncobj_handle': 16, 'drm_syncobj_wait': 40,
    'drm_syncobj_array': 16, 'drm_syncobj_eventfd': 24, 'drm_xe_device_query': 40,
    'drm_xe_engine_class_instance': 8, 'drm_xe_engine': 32, 'drm_xe_query_engines': 8, 'drm_xe_mem_region': 88,
    'drm_xe_gt': 96, 'drm_xe_gem_create': 56, 'drm_xe_gem_mmap_offset': 40, 'drm_xe_vm_create': 32,
    'drm_xe_vm_destroy': 24, 'drm_xe_vm_bind_op': 80, 'drm_xe_vm_bind': 136, 'drm_xe_exec_queue_create': 48,
    'drm_xe_exec_queue_destroy': 24, 'drm_xe_sync': 48, 'drm_xe_exec': 56, 'drm_xe_wait_user_fence': 72,
    'drm_xe_observation_param': 32, 'nmx_drm_mmap': 32, 'nmx_drm_munmap': 16, 'nmx_drm_sysfs_get': 4168,
    'drm_xe_vm_bind.bind': 24, 'drm_xe_vm_bind.num_syncs': 108, 'drm_xe_vm_bind_op.addr': 32,
    'drm_xe_sync.addr': 16, 'drm_xe_exec.address': 24, 'drm_xe_wait_user_fence.timeout': 40,
    'drm_version.name': 24, 'drm_pciinfo.vendor_id': 6,
}


def setUpModule():
    global BUILD, _TEMP
    reuse = os.environ.get('BSXE_XE_BUILD')
    if reuse:
        BUILD = Path(reuse)
        return
    _TEMP = tempfile.TemporaryDirectory(prefix='bsxe-xe-test-')
    BUILD = Path(_TEMP.name) / 'build'
    subprocess.run([sys.executable, '-I', str(SOURCE / 'xetool/build.py'), '--output', str(BUILD)], check=True,
                   stdout=subprocess.DEVNULL)


def tearDownModule():
    if _TEMP:
        _TEMP.cleanup()


def run_tool(argv, binary='bsxe-xe-fake', prefix=()):
    env = dict(os.environ, ASAN_OPTIONS='detect_leaks=0:halt_on_error=1:abort_on_error=1',
               UBSAN_OPTIONS='halt_on_error=1:print_stacktrace=1')
    result = subprocess.run([*prefix, str(BUILD / binary), *argv], text=True, capture_output=True, env=env,
                            timeout=60)
    lines = result.stdout.splitlines()
    if len(lines) != 1:
        raise AssertionError(f'{argv}: expected one JSON line, got {result.stdout!r} {result.stderr!r}')
    return result.returncode, json.loads(lines[0]), result.stderr


def live_equal(record):
    before, after = record.get('stats_before'), record.get('stats_after')
    if before is None or after is None:
        return False
    return all(before.get(k) == after.get(k) for k in LIVE)


HEADERS = (
    (SOURCE / 'include/uapi/drm/drm.h', KEXT / 'vendor/drm-kmod/include/uapi/drm/drm.h'),
    (SOURCE / 'include/uapi/drm/xe_drm.h', KEXT / 'vendor/linux-6.14/include/uapi/drm/xe_drm.h'),
    (SOURCE / 'include/bsxe_drm_uapi.h', KEXT / 'shim/nullmoth/bsdcompat/include/nmx_drm_uapi.h'),
)


def declarations(path):
    return re.sub(r'/\*.*?\*/|//[^\n]*', ' ', path.read_text(), flags=re.S)


def abi_fields(header):
    # The compiled probe checks sizes and selected offsets. Equal-width fields can still trade places.
    return {name: re.findall(r'\w+|\S', body) for name, body in re.findall(
        r'^(?:struct|enum)\s+(\w+)\s*\{(.*?)^\};', header, flags=re.M | re.S)}


def abi_constants(header):
    return {name: re.findall(r'\w+|\S', value) for name, value in re.findall(
        r'^#define[ \t]+(DRM_IO\w*|DRM_XE_\w+|NMX_DRM_\w+|DRM_COMMAND_BASE|DRM_CAP_SYNCOBJ)\b(.+)$',
        header.replace('\\\n', ' '), flags=re.M)}


class AbiTests(unittest.TestCase):
    def setUp(self):
        self.abi = json.loads((BUILD / 'abi.json').read_text())

    def test_shared_uapi_fields_and_constants(self):
        for userspace, kernel in HEADERS:
            with self.subTest(header=userspace.name):
                ours, theirs = declarations(userspace), declarations(kernel)
                fields, constants = abi_fields(ours), abi_constants(ours)
                if userspace.name == 'drm.h':
                    # Userspace exposes only the DRM calls needed by BigSurfXe.
                    self.assertGreaterEqual(len(fields), 15)
                    self.assertGreaterEqual(sum(k.startswith('DRM_IOCTL_') for k in constants), 20)
                    self.assertIn('DRM_COMMAND_BASE', constants)
                    self.assertIn('DRM_CAP_SYNCOBJ', constants)
                else:
                    self.assertEqual(fields.keys(), abi_fields(theirs).keys())
                    self.assertEqual(constants.keys(), abi_constants(theirs).keys())
                for actual, expected in ((fields, abi_fields(theirs)), (constants, abi_constants(theirs))):
                    for name, tokens in actual.items():
                        self.assertEqual(tokens, expected.get(name), name)

    def test_arches_agree_and_match_literals(self):
        tables = list(self.abi.values())
        self.assertIn(platform.machine(), self.abi)
        for table in tables[1:]:
            self.assertEqual(table['sizes'], tables[0]['sizes'])
            self.assertEqual(table['cmds'], tables[0]['cmds'])
        self.assertEqual(tables[0]['sizes'], SIZES)

    def test_command_words_are_bsd_encoded(self):
        """Encode the kext's command numbers and directions with LP64 sizes and compare the userspace probe."""
        headers = '\n'.join(declarations(kernel) for _, kernel in HEADERS)
        numbers = {'DRM_COMMAND_BASE': 0x40}
        numbers.update({m.group(1): int(m.group(2), 16) for m in re.finditer(
            r'^#define (DRM_XE_\w+)\s+(0x[0-9a-fA-F]+)$', headers, flags=re.M)})
        pattern = re.compile(r'^#define (\w+)\s+(DRM_IO\w*|_IO\w*)\s*\(\s*([^,)]+?)\s*(?:,\s*([^,)]+?)\s*)?'
                             r'(?:,\s*struct (\w+)\s*)?\)', flags=re.M)
        dirs = {'IO': 0x20000000, 'IOR': 0x40000000, 'IOW': 0x80000000, 'IOWR': 0xc0000000}
        checked = 0
        for m in pattern.finditer(headers):
            name, macro = m.group(1), m.group(2)
            if name not in self.abi[platform.machine()]['cmds']:
                continue
            kind = macro.replace('DRM_', '').lstrip('_')
            if macro.startswith('DRM_'):
                group, nr_text, struct = ord('d'), m.group(3), m.group(4)
            else:
                group, nr_text, struct = ord(m.group(3).strip("'")), m.group(4), m.group(5)
            if struct and struct.startswith('struct '):
                struct = struct[len('struct '):]
            nr = sum(numbers[t.strip()] if t.strip() in numbers else int(t, 16) for t in nr_text.split('+'))
            size = SIZES[struct] if struct else 0
            word = dirs[kind] | (size & 0x1fff) << 16 | group << 8 | nr
            self.assertEqual(self.abi[platform.machine()]['cmds'][name], word, name)
            checked += 1
        self.assertEqual(checked, len(self.abi[platform.machine()]['cmds']))


class ScenarioTests(unittest.TestCase):
    def test_named_scenarios(self):
        scenarios = json.loads((FIXTURES / 'scenarios.json').read_text())['scenarios']
        names = {s['name'] for s in scenarios}
        for required in ('fake-store-ccs0-wc', 'fake-ufence', 'fake-enomem-at-7', 'fake-erestart-relative'):
            self.assertIn(required, names)
        for scenario in scenarios:
            with self.subTest(scenario=scenario['name']):
                code, record, _ = run_tool(scenario['argv'])
                self.assertEqual(code, scenario['exit'], record)
                self.assertEqual(record['exit'], scenario['exit'])
                for key, value in scenario['expect'].items():
                    self.assertEqual(record.get(key), value, key)
                if record['result'] != 'usage' and record.get('failed_op') != 'open':
                    self.assertIn('stats_after', record)
                    if scenario['name'] not in ('mutate-leak', 'fake-pressure-teardown-never-settles'):
                        self.assertTrue(live_equal(record), record)

    def test_query_answers(self):
        code, record, _ = run_tool(['--fake', '', 'query'])
        self.assertEqual(code, 0)
        self.assertEqual([e['name'] for e in record['engines']], ['rcs0', 'bcs0', 'ccs0', 'vcs0', 'vcs1', 'vecs0'])
        self.assertEqual(record['pci'], {'bdf': '0000:00:02.0', 'id': '8086:64a0', 'subsystem': '1414:0093',
                                         'revision': 4})
        self.assertEqual(record['version']['name'], 'xe')
        self.assertEqual(record['config']['rev_and_device_id'], '0x464a0')
        self.assertEqual([g['type'] for g in record['gts']], ['main', 'media'])
        self.assertEqual(record['mem_regions'][0]['class'], 'sysmem')

    def test_refusal_table(self):
        code, record, _ = run_tool(['--fake', '', 'refusals'])
        self.assertEqual(code, 0)
        # MAP_USERPTR binds (xe's own path since D3), the D2 fork edits (E-D2-BINDFLAGS: PREFETCH only, E-D2-VMFLAGS)
        # then the gate's §5.2.3 rules
        expected = {'vm-bind-userptr': 0, 'vm-bind-prefetch': 102, 'vm-create-fault-mode': 102, 'observation': 13,
                    'prime-handle-to-fd': 102, 'prime-fd-to-handle': 102, 'syncobj-handle-to-fd': 102, 'syncobj-eventfd': 102,
                    'sysfs-get': 25, 'sysfs-put': 25, 'oversized': 25, 'direction-flipped': 25, 'size-plus-8': 25,
                    'unknown-xe': 25, 'unknown-n': 25}
        self.assertEqual({c['name']: c['errno'] for c in record['cases']}, expected)
        self.assertEqual({c['name']: c['expected'] for c in record['cases']}, expected)
        words = {c['name']: int(c['cmd'], 16) for c in record['cases']}
        self.assertEqual(words['sysfs-get'], 0xc0000000 | 4168 << 16 | ord('N') << 8 | 0x42)
        self.assertEqual(words['oversized'], 0xc0000000 | 4104 << 16 | ord('d') << 8 | 0x40)
        self.assertEqual(words['direction-flipped'], 0x40000000 | 40 << 16 | ord('d') << 8 | 0x40)
        self.assertEqual(words['size-plus-8'], 0xc0000000 | 48 << 16 | ord('d') << 8 | 0x40)
        after = record['stats_after']
        self.assertEqual(after['ioctl-refused'] - record['stats_before']['ioctl-refused'], 12)

    def test_corrupt_each_dword(self):
        for k in range(1, 17):
            with self.subTest(k=k):
                code, record, _ = run_tool(['--fake', f'corrupt-at={k}', 'store', '--engine', 'rcs0', '--caching',
                                            'wc'])
                self.assertEqual(code, 5)
                self.assertEqual(record['first_bad_index'], k - 1)
                self.assertEqual(int(record['first_bad_value'], 16) ^ int(record['first_bad_expected'], 16), 1)
        code, record, _ = run_tool(['--fake', 'corrupt-at=17', 'store', '--engine', 'rcs0', '--caching', 'wc'])
        self.assertEqual(code, 0)       # only 16 dwords are stored

    def test_repeat_values_change(self):
        code, record, _ = run_tool(['--fake', 'corrupt-at=20', 'store', '--engine', 'ccs0', '--caching', 'wb',
                                    '--repeat', '2'])
        self.assertEqual(code, 5)
        self.assertEqual(record['runs'], 2)
        self.assertEqual(record['first_bad_index'], 3)
        self.assertEqual(record['first_bad_expected'], hex(0xb5e00000 | 4 << 16 | 1 << 4 | 3))


class FaultSweepTests(unittest.TestCase):
    """Every injection point of a command: the documented exit code and no live object left behind."""

    def sweep(self, fault, argv, expect_exit, expect_errno, limit=400):
        failures = 0
        for n in range(1, limit):
            code, record, _ = run_tool(['--fake', f'{fault}={n}', *argv])
            self.assertTrue(live_equal(record), (n, record))
            self.assertEqual(record['cleanup_errors'], 0, (n, record))
            if code == 0:
                return failures
            failures += 1
            self.assertEqual(code, expect_exit, (n, record))
            if expect_errno is not None:
                self.assertEqual(record['errno'], expect_errno, (n, record))
        self.fail(f'{fault} never stopped failing for {argv}')

    def test_enomem_everywhere(self):
        for argv in (['store', '--engine', 'ccs0', '--caching', 'wc'],
                     ['store', '--engine', 'ccs0', '--caching', 'wb', '--fence', 'ufence', '--repeat', '2'],
                     ['store-all'], ['refusals'], ['pressure', '--mib', '9', '--rounds', '2'], ['timeout']):
            with self.subTest(argv=argv):
                self.assertGreater(self.sweep('enomem-at', argv, 3, 12), 0)

    def test_efault_everywhere(self):
        for argv in (['store', '--engine', 'vecs0', '--caching', 'wc'],
                     ['store', '--engine', 'rcs0', '--caching', 'wb', '--fence', 'ufence'],
                     ['query'], ['refusals'], ['pressure', '--mib', '5', '--rounds', '1']):
            with self.subTest(argv=argv):
                self.assertGreater(self.sweep('efault-at', argv, 3, 14), 0)

    def test_etime_on_each_wait(self):
        for argv in (['store', '--engine', 'ccs0', '--caching', 'wc'],
                     ['store', '--engine', 'ccs0', '--caching', 'wc', '--fence', 'ufence', '--repeat', '3']):
            with self.subTest(argv=argv):
                waits = self.sweep('etime-at', argv, 4, 101)
                self.assertEqual(waits, 2 if '--repeat' not in argv else 4)

    def test_restarts_are_transparent_with_absolute_deadlines(self):
        for n in range(1, 4):
            for fence in ('syncobj', 'ufence'):
                code, record, _ = run_tool(['--fake', f'erestart-at={n}', 'store', '--engine', 'bcs0', '--caching',
                                            'wb', '--fence', fence, '--repeat', '2'])
                self.assertEqual(code, 0, record)
                self.assertEqual(record['stats_after']['ioctl-restart'], 1)


class BinaryTests(unittest.TestCase):
    def test_production_binary_has_no_fake(self):
        archs = subprocess.check_output(['lipo', '-archs', str(BUILD / 'bsxe-xe')], text=True).split()
        self.assertEqual(sorted(archs), ['arm64', 'x86_64'])
        self.assertNotIn(b'fake_xe', (BUILD / 'bsxe-xe').read_bytes())
        native = 'bsxe-xe-arm64' if platform.machine() == 'arm64' else 'bsxe-xe-x86_64'
        code, record, _ = run_tool(['--fake', '', 'query'], binary=native)
        self.assertEqual((code, record['reason']), (2, 'unknown global option'))
        code, record, _ = run_tool(['--device', str(BUILD / 'no-such-node'), 'query'], binary=native)
        self.assertEqual((code, record['failed_op'], record['errno']), (3, 'open', 2))
        manifest = json.loads((BUILD / 'build.json').read_text())
        self.assertEqual(set(manifest['slices']), {'x86_64', 'arm64'})
        self.assertTrue(all(t['passed'] for t in manifest['tests']))

    def test_deployment_target_is_the_lock_minimum(self):
        """A-V1-6/A-V1-7: bsxe-xe shares sources.lock's `target macos-min` with B1's dylibs, bsxe-vk and the bundle."""
        lock = [line.split('\t') for line in (SOURCE / 'sources.lock').read_text().splitlines()]
        minimum = next(f[2] for f in lock if f[:2] == ['target', 'macos-min'])
        self.assertEqual(minimum, '14.4')
        manifest = json.loads((BUILD / 'build.json').read_text())
        self.assertEqual(manifest['macos_min'], minimum)
        for arch, slice_ in manifest['slices'].items():
            with self.subTest(arch=arch):
                self.assertEqual(slice_['target'], f'{arch}-apple-macos{minimum}')
                self.assertEqual(slice_['minos'], minimum)
                self.assertIn(f'minos {minimum}', [line.strip() for line in slice_['build_version']])
                build = subprocess.check_output(['xcrun', 'vtool', '-show-build', str(BUILD / slice_['binary'])],
                                                text=True)
                self.assertIn(f'minos {minimum}', [line.strip() for line in build.splitlines()])
        universal = subprocess.check_output(['xcrun', 'vtool', '-show-build', str(BUILD / 'bsxe-xe')], text=True)
        self.assertEqual([l.split()[1] for l in universal.splitlines() if l.split()[:1] == ['minos']],
                         [minimum, minimum])

    def test_iokit_transport_errno_map_and_eintr_repeat(self):
        """The host transport test injects permission and resource failures and interrupted IOKit calls."""
        binaries = sorted(p for p in BUILD.glob('io_iokit_tests*') if p.is_file() and p.suffix != '.dSYM')
        self.assertTrue(binaries, 'io_iokit_tests not built')
        for binary in binaries:
            with self.subTest(binary=binary.name):
                prefix = ('arch', '-x86_64') if binary.name.endswith('-x86_64') and platform.machine() == 'arm64' else ()
                result = subprocess.run([*prefix, str(binary)], capture_output=True, text=True, timeout=60,
                                        env=dict(os.environ, ASAN_OPTIONS='detect_leaks=0:halt_on_error=1'))
                self.assertEqual(result.returncode, 0, result.stderr)
                counts = json.loads(result.stdout.strip().splitlines()[-1])
                self.assertEqual(counts['FAIL'], 0)
                self.assertGreaterEqual(counts['PASS'], 33)
        names = {t['name'] for t in json.loads((BUILD / 'build.json').read_text())['tests']}
        self.assertIn('io_iokit_tests', names)

    def test_fd_uapi_stats_v1_v2_v3(self):
        """The production io_fd.c parser accepts every installed append-only stats layout and all current names."""
        binaries = sorted(p for p in BUILD.glob('io_fd_tests*') if p.is_file() and p.suffix != '.dSYM')
        self.assertTrue(binaries, 'io_fd_tests not built')
        for binary in binaries:
            with self.subTest(binary=binary.name):
                prefix = ('arch', '-x86_64') if binary.name.endswith('-x86_64') and platform.machine() == 'arm64' else ()
                result = subprocess.run([*prefix, str(binary)], capture_output=True, text=True, timeout=60,
                                        env=dict(os.environ, ASAN_OPTIONS='detect_leaks=0:halt_on_error=1'))
                self.assertEqual(result.returncode, 0, result.stderr)
                counts = json.loads(result.stdout.strip().splitlines()[-1])
                self.assertEqual(counts['FAIL'], 0)
                self.assertGreaterEqual(counts['PASS'], 123)
        names = {t['name'] for t in json.loads((BUILD / 'build.json').read_text())['tests']}
        self.assertIn('io_fd_tests', names)

    @unittest.skipUnless((Path('/usr/libexec/rosetta').exists() or platform.machine() == 'x86_64'),
                         'no x86_64 execution on this host')
    def test_x86_64_fake_build(self):
        binary = 'bsxe-xe-fake-x86_64' if (BUILD / 'bsxe-xe-fake-x86_64').exists() else 'bsxe-xe-fake'
        prefix = ('arch', '-x86_64') if platform.machine() == 'arm64' else ()
        for argv, want in ((['store', '--engine', 'ccs0', '--caching', 'wc'], 0), (['refusals'], 0),
                           (['timeout', '--fence', 'ufence'], 0), (['store-all', '--sdi', 'qword'], 0),
                           (['--mutate', 'addr'], None)):
            if want is None:
                argv = ['store', '--engine', 'rcs0', '--caching', 'wb', '--mutate', 'addr']
                want = 5
            code, record, _ = run_tool(['--fake', '', *argv], binary=binary, prefix=prefix)
            self.assertEqual(code, want, record)


if __name__ == '__main__':
    unittest.main()
