"""Tests for bsxe-vk (PLAN §5.8, chunk V1): the CPU and analytic oracles against independent Python references,
the program against the host mock ICD (all paths, fault injection, teardown), the SPIR-V provenance, and the
Linux-oracle script's host-test and compare modes.

Builds with userspace/BigSurfXe/vk/build.py into a temporary directory (or reuses BSXE_VK_BUILD, a finished build
directory). Nothing touches a GPU: the mock ICD executes the known shaders with C stand-ins and is no oracle for
GPU behaviour; the references here are Python reimplementations from the contract, not from the C code.
"""

from fractions import Fraction
import hashlib
import importlib.util
import json
import os
from pathlib import Path
import platform
import struct
import subprocess
import sys
import tempfile
import unittest
import zlib

HERE = Path(__file__).resolve().parent
ROOT = HERE.parents[1]
SOURCE = ROOT / 'userspace/BigSurfXe/vk'
ORACLE_TOOL = ROOT / 'tools/xe-linux-oracle.py'
BUILD = None
_TEMP = None

W = H = 256
COH_N = 65536
BIG_N = 1 << 20
BIG_SEED = 0x2545F491
BIG_MUL = 2654435761
M32 = 0xFFFFFFFF
# The scene of PLAN §5.8 in pixels: two flat triangles, then one rectangle, colours 0/255, drawn in this order.
TRIANGLES = [
    (((Fraction('232.75'), Fraction('110.75')), (Fraction('11.75'), Fraction('195.75')),
      (Fraction('34.75'), Fraction('11.75'))), (255, 0, 0, 255)),
    (((Fraction('21.75'), Fraction('24.25')), (Fraction('251.75'), Fraction('116.25')),
      (Fraction('67.75'), Fraction('185.25'))), (0, 255, 0, 255)),
]
RECT = ((Fraction('96.25'), Fraction('136.75')), (Fraction('199.75'), Fraction('240.25')), (255, 255, 0, 255))
CLEAR = (0, 0, 0, 255)
# Pinned results: a change to a shader contract, the seed or the scene must change these on purpose.
GOLDEN = {
    'coh': '6baa50de313d45f921767472ceace6cbd2c42eeb21fed0dc9df522f105690c42',
    'big': 'e87e1319ff5a7be294bda1b11554ad3ca2880f71f34ed995a42d07b19273ccdb',
    'big_sum': '0x9e417d9d',
    'render': '4c61662778d0697b9b3978e256e9ae7511c24b5e2b538ecac49c9aa7f19243e2',
}
VK_TIMEOUT = 2
VK_ERROR_DEVICE_LOST = -4


def latest_userland():
    """The newest passing B1 build, build/xe-userland-NNN with build.json "pass": true (build/xe-userland-002 if
    none passed). BigSurf Mesa patches land as new builds, so the default follows them."""
    builds = []
    for path in (ROOT / 'build').glob('xe-userland-[0-9][0-9][0-9]'):
        try:
            if json.loads((path / 'build.json').read_text()).get('pass') is True:
                builds.append(path)
        except (OSError, ValueError):
            continue
    return max(builds, key=lambda p: p.name) if builds else ROOT / 'build/xe-userland-002'


def sha(data):
    return hashlib.sha256(data).hexdigest()


def setUpModule():
    global BUILD, _TEMP
    reuse = os.environ.get('BSXE_VK_BUILD')
    if reuse:
        BUILD = Path(reuse)
        return
    _TEMP = tempfile.TemporaryDirectory(prefix='bsxe-vk-test-')
    BUILD = Path(_TEMP.name) / 'build'
    subprocess.run([sys.executable, '-I', str(SOURCE / 'build.py'), '--output', str(BUILD)], check=True,
                   stdout=subprocess.DEVNULL)


def tearDownModule():
    if _TEMP:
        _TEMP.cleanup()


def rosetta():
    return platform.machine() == 'arm64' and subprocess.run(['arch', '-x86_64', '/usr/bin/true'],
                                                            capture_output=True).returncode == 0


def variants():
    """(binary, manifest): sanitized natively and under Rosetta, then both production slices."""
    out = [('bsxe-vk-san', 'mock_icd-san.json')]
    if rosetta():
        out.append(('bsxe-vk-san-x86_64', 'mock_icd-san.json'))
        out += [('bsxe-vk-arm64', 'mock_icd.json'), ('bsxe-vk-x86_64', 'mock_icd.json')]
    else:
        out.append((f'bsxe-vk-{platform.machine()}', 'mock_icd.json'))
    return out


def run_vk(args, binary='bsxe-vk-san', manifest='mock_icd-san.json', mock=None, icd=True):
    env = {k: v for k, v in os.environ.items() if k not in ('BSXE_VK_MOCK', 'BSXE_VK_ICD')}
    env.update(ASAN_OPTIONS='detect_leaks=0:halt_on_error=1:abort_on_error=1',
               UBSAN_OPTIONS='halt_on_error=1:print_stacktrace=1')
    if mock:
        env['BSXE_VK_MOCK'] = mock
    argv = [str(BUILD / binary)] + (['--icd', str(BUILD / manifest)] if icd else []) + list(args)
    result = subprocess.run(argv, capture_output=True, text=True, env=env, timeout=300)
    records = [json.loads(line) for line in result.stdout.splitlines()]
    return result.returncode, {r['test']: r for r in records}, records, result.stderr


# ---- independent Python references ------------------------------------------------------------------------

def coh_reference():
    return struct.pack(f'<{COH_N}I', *[(3 * i + 7) & M32 for i in range(COH_N)])


def big_reference():
    x = BIG_SEED
    a, b = [], []
    for _ in range(BIG_N):
        for dest in (a, b):
            x ^= (x << 13) & M32
            x ^= x >> 17
            x ^= (x << 5) & M32
            dest.append(x)
    out = [((ai * BIG_MUL) & M32) ^ bi for ai, bi in zip(a, b)]
    return (struct.pack(f'<{BIG_N}I', *a), struct.pack(f'<{BIG_N}I', *b), struct.pack(f'<{BIG_N}I', *out),
            sum(out) & M32)


def span(tri, cy):
    """Open x-interval where the horizontal line y = cy is strictly inside the triangle (scanline form)."""
    (ax, ay), (bx, by), (cx, cyv) = tri
    area = (bx - ax) * (cyv - ay) - (by - ay) * (cx - ax)
    sign = 1 if area > 0 else -1
    lo, hi = Fraction(-10 ** 9), Fraction(10 ** 9)
    for (px, py), (qx, qy) in (((ax, ay), (bx, by)), ((bx, by), (cx, cyv)), ((cx, cyv), (ax, ay))):
        dx, dy = qx - px, qy - py
        # sign * (dx * (cy - py) - dy * (x - px)) > 0
        const = sign * dx * (cy - py)
        slope = -sign * dy
        if slope == 0:
            if const <= 0:
                return None
            continue
        bound = px - const / slope
        if slope > 0:
            lo = max(lo, bound)
        else:
            hi = min(hi, bound)
    return (lo, hi) if lo < hi else None


def render_reference():
    image = bytearray(bytes(CLEAR) * (W * H))
    for y in range(H):
        cy = y + Fraction(1, 2)
        for tri, color in TRIANGLES:
            s = span(tri, cy)
            if not s:
                continue
            for x in range(W):
                if s[0] < x + Fraction(1, 2) < s[1]:
                    image[4 * (y * W + x):4 * (y * W + x) + 4] = bytes(color)
        (x0, y0), (x1, y1), color = RECT
        if y0 < cy < y1:
            for x in range(W):
                if x0 < x + Fraction(1, 2) < x1:
                    image[4 * (y * W + x):4 * (y * W + x) + 4] = bytes(color)
    return bytes(image)


def margin_ok(a, b, minimum=Fraction(1, 64)):
    """No pixel centre of the target lies within `minimum` px of the line through a and b (exact)."""
    (ax, ay), (bx, by) = a, b
    dx, dy = bx - ax, by - ay
    for y in range(H):
        cy = y + Fraction(1, 2)
        if dy == 0:
            if abs(cy - ay) < minimum:
                return False
            continue
        x0 = ax + dx * (cy - ay) / dy
        k = min(max(int(x0 - Fraction(1, 2)), 0), W - 1)
        hd = min(abs(c + Fraction(1, 2) - x0) for c in {max(k - 1, 0), k, min(k + 1, W - 1)})
        if hd * hd * dy * dy * (1 / (minimum * minimum)) < dx * dx + dy * dy:
            return False
    return True


class Oracles(unittest.TestCase):
    """bsxe-vk --oracle (the C CPU and analytic oracles) against the Python references."""

    @classmethod
    def setUpClass(cls):
        cls.dir = tempfile.TemporaryDirectory(prefix='bsxe-vk-oracle-')
        cls.out = Path(cls.dir.name)
        code, tests, _, cls.stderr = run_vk(['--oracle', str(cls.out)], icd=False)
        assert code == 0, cls.stderr
        cls.record = tests['oracle']

    @classmethod
    def tearDownClass(cls):
        cls.dir.cleanup()

    def test_scene_meets_margin_rule_and_quarter_offsets(self):
        self.assertTrue(self.record['scene_check'])
        for tri, color in TRIANGLES:
            for i in range(3):
                self.assertTrue(margin_ok(tri[i], tri[(i + 1) % 3]), (tri, i))
            for x, y in tri:
                self.assertIn(x % 1, (Fraction(1, 4), Fraction(3, 4)))
                self.assertIn(y % 1, (Fraction(1, 4), Fraction(3, 4)))
            self.assertTrue(all(c in (0, 255) for c in color))
        (x0, y0), (x1, y1), _ = RECT
        for v in (x0, y0, x1, y1):
            self.assertIn(v % 1, (Fraction(1, 4), Fraction(3, 4)))

    def test_c_vertices_are_the_specified_scene(self):
        floats = struct.unpack('<72f', (self.out / 'vertices.f32').read_bytes())
        verts = [floats[i:i + 6] for i in range(0, 72, 6)]
        (x0, y0), (x1, y1), rc = RECT
        want = [(p, c) for tri, c in TRIANGLES for p in tri]
        want += [((x, y), rc) for x, y in ((x0, y0), (x1, y0), (x1, y1), (x0, y0), (x1, y1), (x0, y1))]
        self.assertEqual(len(verts), len(want))
        for got, (pos, color) in zip(verts, want):
            self.assertEqual((Fraction(got[0]), Fraction(got[1])), pos)
            self.assertEqual(tuple(round(c * 255) for c in got[2:]), color)

    def test_coh_reference(self):
        data = coh_reference()
        self.assertEqual((self.out / 'coh-expected.bin').read_bytes(), data)
        self.assertEqual(self.record['coh']['sha256'], sha(data))
        self.assertEqual(sha(data), GOLDEN['coh'])

    def test_big_reference(self):
        a, b, out, total = big_reference()
        self.assertEqual((self.out / 'big-a.bin').read_bytes(), a)
        self.assertEqual((self.out / 'big-b.bin').read_bytes(), b)
        self.assertEqual((self.out / 'big-out.bin').read_bytes(), out)
        self.assertEqual(self.record['big']['sum'], f'0x{total:08x}')
        self.assertEqual(self.record['big']['sha256'], sha(out))
        self.assertEqual((sha(out), f'0x{total:08x}'), (GOLDEN['big'], GOLDEN['big_sum']))

    def test_analytic_render_equals_scanline_reference(self):
        image = render_reference()
        got = (self.out / 'render.rgba').read_bytes()
        self.assertEqual(len(got), W * H * 4)
        diff = [i // 4 for i in range(0, len(got), 4) if got[i:i + 4] != image[i:i + 4]]
        self.assertEqual(diff[:5], [])
        self.assertEqual(self.record['render']['sha256'], sha(image))
        self.assertEqual(sha(image), GOLDEN['render'])
        colours = {image[i:i + 4] for i in range(0, len(image), 4)}
        self.assertEqual(colours, {bytes(CLEAR), bytes((255, 0, 0, 255)), bytes((0, 255, 0, 255)),
                                   bytes((255, 255, 0, 255))})

    def test_oracle_mode_refuses_tests_and_icd(self):
        code, tests, _, _ = run_vk(['--oracle', str(self.out), 'coh'], icd=False)
        self.assertEqual((code, tests['usage']['exit']), (2, 2))


class MockRuns(unittest.TestCase):
    """bsxe-vk end to end on the host mock ICD."""

    def check_teardown(self, stderr):
        self.assertIn('mock-icd: device-destroyed live-device-objects=0', stderr)
        self.assertIn('live-instance=0 live-device-objects=0', stderr)
        self.assertIn('missing-host-barrier=0 misuse=0', stderr)

    def test_all_pass_on_every_variant(self):
        for binary, manifest in variants():
            with self.subTest(binary=binary):
                code, tests, records, stderr = run_vk(['info', 'all'], binary, manifest)
                self.assertEqual(code, 0, stderr)
                self.assertEqual([r['test'] for r in records], ['info', 'coh', 'big', 'render'])
                self.assertTrue(all(r['pass'] and r['exit'] == 0 for r in records))
                self.check_teardown(stderr)
                self.assertEqual(tests['info']['icd']['entry'], 'vk_icdGetInstanceProcAddr')
                self.assertEqual(tests['info']['icd']['interface'], 7)
                types = tests['coh']['types']
                self.assertEqual([t.get('skipped') for t in types],
                                 ['not-host-visible', None, None, 'not-allowed-for-storage-buffer'])
                self.assertEqual(tests['coh']['tested_types'], 2)
                for t in types[1:3]:
                    self.assertEqual((t['wrong'], t['stale_lines'], t['lines'], t['sha256']),
                                     (0, 0, 4096, GOLDEN['coh']))
                self.assertFalse(types[2]['host_coherent'])  # flush/invalidate path exercised
                self.assertEqual((tests['big']['sha256'], tests['big']['sum']), (GOLDEN['big'], GOLDEN['big_sum']))
                self.assertEqual(tests['render']['sha256'], GOLDEN['render'])
                self.assertEqual(tests['render']['wrong_pixels'], 0)

    def test_dump_matches_reported_hashes_and_references(self):
        with tempfile.TemporaryDirectory() as tmp:
            code, tests, _, stderr = run_vk(['--dump', tmp, 'all'])
            self.assertEqual(code, 0, stderr)
            for t in tests['coh']['types'][1:3]:
                self.assertEqual(Path(tmp, f"coh-type{t['type']}.bin").read_bytes(), coh_reference())
            self.assertEqual(sha(Path(tmp, 'big-out.bin').read_bytes()), tests['big']['sha256'])
            rgba = Path(tmp, 'render.rgba').read_bytes()
            self.assertEqual(rgba, render_reference())

    def test_noop_fails_checked_and_passes_unchecked(self):
        code, tests, _, stderr = run_vk(['all'], mock='noop')
        self.assertEqual(code, 3)
        self.assertEqual([tests[t]['exit'] for t in ('coh', 'big', 'render')], [3, 3, 3])
        self.assertEqual(tests['coh']['types'][1]['stale_lines'], 4096)
        self.assertEqual(tests['big']['wrong'], BIG_N)
        self.assertEqual(tests['big']['first_wrong']['got'], 0xDEADBEEF)
        self.assertEqual(tests['render']['wrong_pixels'], W * H)
        self.check_teardown(stderr)
        code, tests, records, stderr = run_vk(['--no-check', 'all'], mock='noop')
        self.assertEqual(code, 0, stderr)
        self.assertTrue(all(r['pass'] and r['checked'] is False for r in records))
        self.assertTrue(all(r['submit'] == 0 and r['wait'] == 0 for r in (tests['big'], tests['render'])))

    def test_stale_lines_counted_per_type(self):
        code, tests, _, _ = run_vk(['coh'], mock='stale=2:17')
        self.assertEqual(code, 3)
        t1, t2 = tests['coh']['types'][1], tests['coh']['types'][2]
        self.assertEqual((t1['stale_lines'], t1['wrong'], t1['exit']), (0, 0, 0))
        self.assertEqual((t2['stale_lines'], t2['wrong'], t2['exit']), (17, 17 * 16, 3))
        self.assertEqual(t2['first_wrong'], {'index': 0, 'got': 0, 'want': 7})

    def test_big_single_word_and_sum(self):
        code, tests, _, _ = run_vk(['big'], mock='bigflip=12345')
        self.assertEqual(code, 3)
        self.assertEqual((tests['big']['wrong'], tests['big']['first_wrong']['index']), (1, 12345))
        self.assertEqual(tests['big']['sum'], GOLDEN['big_sum'])  # the sum is reduced before the flip
        self.assertNotEqual(tests['big']['sha256'], GOLDEN['big'])

    def test_render_single_pixel(self):
        code, tests, _, _ = run_vk(['render'], mock='pixel=10:20')
        self.assertEqual(code, 3)
        self.assertEqual(tests['render']['wrong_pixels'], 1)
        self.assertEqual((tests['render']['first_wrong']['x'], tests['render']['first_wrong']['y']), (10, 20))

    def test_timeout_is_a_gpu_failure(self):
        code, tests, _, stderr = run_vk(['big', 'render'], mock='timeout')
        self.assertEqual(code, 4)
        self.assertEqual((tests['big']['wait'], tests['big']['exit']), (VK_TIMEOUT, 4))
        self.assertEqual(tests['render']['exit'], 4)
        self.check_teardown(stderr)

    def test_device_lost_skips_the_rest(self):
        code, tests, _, stderr = run_vk(['all'], mock='lost')
        self.assertEqual(code, 4)
        types = tests['coh']['types']
        self.assertEqual((types[1]['wait'], types[1]['exit']), (VK_ERROR_DEVICE_LOST, 4))
        self.assertEqual(types[2]['skipped'], 'device-lost')
        self.assertEqual((tests['big']['skipped'], tests['render']['skipped']), ('device-lost', 'device-lost'))
        self.check_teardown(stderr)

    def test_setup_failures(self):
        code, tests, _, _ = run_vk(['coh'], mock='nodevice')
        self.assertEqual((code, tests['setup']['step']), (5, 'physical-device'))
        code, tests, _, _ = run_vk(['--icd', '/nonexistent/icd.json', 'coh'], icd=False)
        self.assertEqual((code, tests['setup']['step']), (5, 'icd'))
        code, tests, _, _ = run_vk(['--icd', str(BUILD / 'build.json'), 'coh'], icd=False)
        self.assertEqual((code, tests['setup']['step']), (5, 'icd'))
        code, tests, _, _ = run_vk(['coh'], icd=False)
        self.assertEqual((code, tests['usage']['exit']), (2, 2))
        code, _, _, _ = run_vk(['bogus'])
        self.assertEqual(code, 2)
        code, _, _, _ = run_vk([])
        self.assertEqual(code, 2)

    def test_icd_from_environment_and_library_path(self):
        env_icd = str(BUILD / 'libbsxe_vk_mock_icd-san.dylib')
        result = subprocess.run([str(BUILD / 'bsxe-vk-san'), 'info'], capture_output=True, text=True,
                                env=dict(os.environ, BSXE_VK_ICD=env_icd, ASAN_OPTIONS='detect_leaks=0'))
        self.assertEqual(result.returncode, 0, result.stderr)
        self.assertEqual(json.loads(result.stdout)['icd']['library'], env_icd)


class BuildRecord(unittest.TestCase):
    def setUp(self):
        self.record = json.loads((BUILD / 'build.json').read_text())

    def test_production_links_only_libsystem(self):
        self.assertEqual(sorted(self.record['slices']), ['arm64', 'x86_64'])
        for arch, s in self.record['slices'].items():
            self.assertEqual(s['linked_libraries'], ['/usr/lib/libSystem.B.dylib'], arch)
            self.assertEqual(s['rpaths'], ['@executable_path/../lib', '@executable_path/../Frameworks'])
            self.assertFalse([sym for sym in s['imports'] if sym.startswith('_vk')])
            self.assertIn('_dlopen', s['imports'])
        self.assertFalse(self.record['hardware_tested'])

    def test_shaders_validated_with_locked_tools(self):
        self.assertEqual(sorted(self.record['shaders']), ['big.comp', 'fill.comp', 'render.frag', 'render.vert'])
        for name, s in self.record['shaders'].items():
            self.assertEqual(s['spirv_val'], 'clean', name)
            self.assertEqual(s['target_env'], 'vulkan1.0')
            self.assertEqual(Path(BUILD / 'spv' / f'{name}.spv.h').read_text(),
                             (SOURCE / 'shaders' / f'{name}.spv.h').read_text())
        self.assertEqual(self.record['shader_tools']['glslangValidator']['version'], '16.6.0')

    def test_vulkan_headers_not_from_refs(self):
        self.assertNotIn('/refs/', self.record['vulkan_headers']['include'])


USERLAND = Path(os.environ.get('BSXE_XE_USERLAND', latest_userland())) / 'stage'


@unittest.skipUnless((USERLAND / 'lib/libvulkan_intel.dylib').is_file() and rosetta(),
                     'needs a finished B1 build (BSXE_XE_USERLAND) and Rosetta')
class AnvHost(unittest.TestCase):
    """The production x86_64 binary against B1's ANV under Rosetta. Without a shim ANV finds no device; with Mesa's
    i915 noop drm-shim (B2 adds the xe one) it builds an LNL device and every submit completes while nothing
    executes, so results are reported but not checked (--no-check)."""

    def anv(self, args, shim=False):
        # No Mesa disk cache: every run compiles the SPIR-V afresh and nothing is written under ~/.cache.
        env = dict(os.environ, DYLD_LIBRARY_PATH=str(USERLAND / 'lib'), MESA_SHADER_CACHE_DISABLE='true')
        env.pop('BSXE_VK_ICD', None)
        if shim:
            env.update(DYLD_INSERT_LIBRARIES=str(USERLAND / 'lib/libintel_noop_drm_shim.dylib'),
                       INTEL_STUB_GPU_PLATFORM='lnl')
        result = subprocess.run([str(BUILD / 'bsxe-vk-x86_64'), '--icd',
                                 str(USERLAND / 'share/vulkan/icd.d/intel_icd.x86_64.json'), *args],
                                capture_output=True, text=True, env=env, timeout=300)
        return result.returncode, {r['test']: r for r in map(json.loads, result.stdout.splitlines())}, result.stderr

    def test_icd_loads_and_finds_no_device_without_a_node(self):
        code, tests, stderr = self.anv(['info'])
        self.assertEqual(code, 5, stderr)
        setup = tests['setup']
        self.assertEqual((setup['step'], setup['vk_result']), ('physical-device', 0))
        self.assertEqual((setup['icd']['entry'], setup['icd']['interface']), ('vk_icdGetInstanceProcAddr', 7))

    def test_noop_shim_lnl_runs_every_test_end_to_end(self):
        code, tests, stderr = self.anv(['--no-check', 'info', 'all'], shim=True)
        self.assertEqual(code, 0, stderr)
        device = tests['info']['device']
        self.assertEqual((device['vendor_id'], device['device_id']), ('0x8086', '0x64a0'))
        self.assertEqual(device['driver_name'], 'Intel open-source Mesa driver')
        tested = [t for t in tests['coh']['types'] if 'submit' in t]
        self.assertGreaterEqual(len(tested), 1)
        self.assertTrue(any(not t['host_coherent'] for t in tested))
        for record in [*tested, tests['big'], tests['render']]:
            self.assertEqual((record['submit'], record['wait']), (0, 0))
        for name in ('coh', 'big', 'render'):
            self.assertIs(tests[name]['checked'], False)
            self.assertTrue(tests[name]['pass'])


def load_oracle_tool():
    spec = importlib.util.spec_from_file_location('xe_linux_oracle', ORACLE_TOOL)
    module = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(module)
    return module


class LinuxOracleScript(unittest.TestCase):
    def oracle(self, *args):
        return subprocess.run([sys.executable, '-I', str(ORACLE_TOOL), *args], capture_output=True, text=True,
                              env=dict(os.environ, ASAN_OPTIONS='detect_leaks=0'), timeout=600)

    def test_committed_spirv_matches_sources(self):
        report = load_oracle_tool().check_spirv(SOURCE)
        self.assertTrue(all(r['ok'] for r in report.values()), report)

    def test_spirv_tamper_detected(self):
        with tempfile.TemporaryDirectory() as tmp:
            copy = Path(tmp)
            (copy / 'shaders').mkdir()
            for f in (SOURCE / 'shaders').iterdir():
                (copy / 'shaders' / f.name).write_bytes(f.read_bytes())
            header = copy / 'shaders/fill.comp.spv.h'
            text = header.read_text()
            index = text.index('0x', text.index('] = {') + 40)  # one SPIR-V word past the magic
            header.write_text(text[:index] + '0xffffffff' + text[index + 10:])
            report = load_oracle_tool().check_spirv(copy)
            self.assertFalse(report['fill.comp']['ok'])
            self.assertTrue(report['big.comp']['ok'])

    def test_png_writer_round_trip(self):
        tool = load_oracle_tool()
        rgba = bytes(range(256)) * (2 * 3 * 4 // 256 + 1)
        rgba = rgba[:2 * 3 * 4]
        data = tool.png(rgba, 2, 3)
        self.assertEqual(data[:8], b'\x89PNG\r\n\x1a\n')
        idat = data[data.index(b'IDAT') + 4:data.index(b'IEND') - 8]
        raw = zlib.decompress(idat)
        self.assertEqual(b''.join(raw[r * 9 + 1:(r + 1) * 9] for r in range(3)), rgba)

    def test_host_run_and_compare(self):
        with tempfile.TemporaryDirectory() as tmp:
            out = Path(tmp) / 'oracle'
            result = self.oracle('run', '--host-test', '--output', str(out), '--icd', str(BUILD / 'mock_icd.json'),
                                 '--bsxe-vk', str(BUILD / 'bsxe-vk'))
            self.assertEqual(result.returncode, 0, result.stdout + result.stderr)
            record = json.loads((out / 'oracle.json').read_text())
            self.assertTrue(record['host_test'])
            self.assertFalse(record['oracle_valid'])
            self.assertEqual(record['agree_with_cpu_and_analytic'], {'coh': True, 'big': True, 'render': True})
            self.assertEqual(record['tests']['render']['sha256'], GOLDEN['render'])
            png = (out / 'render.png').read_bytes()
            idat = png[png.index(b'IDAT') + 4:png.index(b'IEND') - 8]
            raw = zlib.decompress(idat)
            pixels = b''.join(raw[y * (W * 4 + 1) + 1:(y + 1) * (W * 4 + 1)] for y in range(H))
            self.assertEqual(pixels, render_reference())

            # Surface-style candidates: bsxe-vk JSON lines, one clean and one with a corrupted pixel.
            good, bad = Path(tmp) / 'good.jsonl', Path(tmp) / 'bad.jsonl'
            for path, mock in ((good, None), (bad, 'pixel=3:4')):
                _, _, records, _ = run_vk(['all'], mock=mock)
                path.write_text(''.join(json.dumps(r) + '\n' for r in records))
            result = self.oracle('compare', str(out / 'oracle.json'), str(good))
            self.assertEqual(result.returncode, 2, result.stdout)  # host-test record refused as an oracle
            result = self.oracle('compare', '--allow-host-test', str(out / 'oracle.json'), str(good))
            self.assertEqual(result.returncode, 0, result.stdout)
            self.assertTrue(json.loads(result.stdout)['equal'])
            result = self.oracle('compare', '--allow-host-test', str(out / 'oracle.json'), str(bad))
            self.assertEqual(result.returncode, 1, result.stdout)
            verdict = json.loads(result.stdout)
            self.assertEqual({k: v['equal'] for k, v in verdict['tests'].items()},
                             {'coh': True, 'big': True, 'render': False})
            result = self.oracle('compare', str(good), str(BUILD / 'build.json'))
            self.assertEqual(result.returncode, 2)

    def test_script_compile_path(self):
        include = json.loads((BUILD / 'build.json').read_text())['vulkan_headers']['include']
        with tempfile.TemporaryDirectory() as tmp:
            result = self.oracle('run', '--host-test', '--output', str(Path(tmp) / 'o'), '--icd',
                                 str(BUILD / 'mock_icd.json'))
            self.assertIn('--host-test needs --bsxe-vk', result.stderr)
            # The compile step the Linux run uses, here with the host clang and the pinned Mesa headers.
            tool = load_oracle_tool()
            exe, compiled = tool.compile_program(SOURCE, Path(tmp), 'xcrun clang', [f'-I{include}'])
            self.assertTrue(exe.is_file(), compiled)
            self.assertEqual(compiled['warnings'], '')
            code = subprocess.run([str(exe), '--oracle', tmp], capture_output=True, text=True)
            self.assertEqual(code.returncode, 0)
            self.assertEqual(json.loads(code.stdout)['render']['sha256'], GOLDEN['render'])

    def test_run_refuses_non_linux_without_host_test(self):
        if platform.system() == 'Linux':
            self.skipTest('Linux host')
        with tempfile.TemporaryDirectory() as tmp:
            result = self.oracle('run', '--output', str(Path(tmp) / 'o'))
            self.assertNotEqual(result.returncode, 0)
            self.assertIn('Linux oracle install', result.stderr)


if __name__ == '__main__':
    unittest.main()
