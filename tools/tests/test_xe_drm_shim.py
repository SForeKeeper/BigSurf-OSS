"""PLAN §5.7 B2: the noop drm-shim chip matrix, ANV (B1's x86_64 libvulkan_intel.dylib, under Rosetta, dlopened by
bsxe-vkprobe without the Khronos loader) on the pinned Mesa's i915 noop shim and on the BigSurfXe xe shim
(userspace/BigSurfXe/shim, T1's fake xe behind Mesa's Darwin drm-shim front end).

Builds the shim with userspace/BigSurfXe/shim/build.py into a temporary directory (or reuses BSXE_XE_SHIM_BUILD) against
the B1 build in BSXE_XE_USERLAND (default: the newest passing build/xe-userland-NNN); skips when that build or
Rosetta is missing. Every scenario is compared with its fixture in tools/tests/fixtures/xe/shim/ after removing what
depends on the clock (deadlines); BSXE_XE_SHIM_UPDATE_FIXTURES=1 rewrites the fixtures instead. Nothing runs on a GPU:
under a noop shim the dispatch completes without executing, so every scenario expects "executed": false.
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


SHIM_SOURCE = ROOT / 'userspace/BigSurfXe/shim'
FIXTURES = HERE / 'fixtures/xe/shim'
USERLAND = Path(os.environ.get('BSXE_XE_USERLAND', latest_userland()))
UPDATE = os.environ.get('BSXE_XE_SHIM_UPDATE_FIXTURES') == '1'
LNL = 0x64a0
# NullMoth's Intel list (refs/nullmoth-gpuport gpu-port/tools/vk_chip_matrix.sh), Gen9 to Xe3
CHIPS = ['skl', 'bxt', 'kbl', 'glk', 'cfl', 'whl', 'cml', 'icl', 'ehl', 'jsl', 'tgl', 'rkl', 'dg1', 'adl', 'rpl', 'dg2',
         'mtl', 'arl', 'lnl', 'bmg', 'ptl']
ECANCELED = 89                         # Darwin errno value
VK_ERROR_OUT_OF_DEVICE_MEMORY, VK_ERROR_INITIALIZATION_FAILED, VK_ERROR_DEVICE_LOST, VK_ERROR_MEMORY_MAP_FAILED = -2, -3, -4, -5
VK_SUBOPTIMAL_KHR = 1000001003
BUILD = None
_TEMP = None


def rosetta():
    return platform.system() == 'Darwin' and (platform.machine() == 'x86_64' or subprocess.run(
        ['arch', '-x86_64', '/usr/bin/true'], capture_output=True).returncode == 0)


def userland_arch():
    try:
        return json.loads((USERLAND / 'build.json').read_text()).get('identity', {}).get('target', {}).get('arch', 'x86_64')
    except (OSError, ValueError):
        return 'x86_64'


def setUpModule():
    global BUILD, _TEMP
    can_run = platform.system() == 'Darwin' and (userland_arch() == platform.machine() or rosetta())
    if not (USERLAND / 'stage/lib/libvulkan_intel.dylib').exists() or not can_run:
        raise unittest.SkipTest(f'needs a runnable B1 build at {USERLAND}')
    reuse = os.environ.get('BSXE_XE_SHIM_BUILD')
    if reuse:
        BUILD = Path(reuse)
        return
    _TEMP = tempfile.TemporaryDirectory(prefix='bsxe-xe-shim-test-')
    BUILD = Path(_TEMP.name) / 'build'
    subprocess.run([sys.executable, '-I', str(SHIM_SOURCE / 'build.py'), '--output', str(BUILD), '--userland',
                    str(USERLAND)], check=True, stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)


def tearDownModule():
    if _TEMP:
        _TEMP.cleanup()


def run_probe(shim, platform_name='lnl', extra_env=None, rpath=True, args=(), binary='bsxe-vkprobe', library=None):
    """Runs a probe of the shim build (bsxe-vkprobe, or bsxe-wsiprobe) in a clean environment; returns (exit code,
    probe JSON or None, stderr, shim report or None)."""
    lib = USERLAND / 'stage/lib'
    target_lib = Path(library) if library is not None else lib / 'libvulkan_intel.dylib'
    with tempfile.TemporaryDirectory(prefix='bsxe-vkprobe-') as tmp:
        report = Path(tmp) / 'report.json'
        env = {'PATH': '/usr/bin:/bin', 'HOME': tmp, 'TMPDIR': tmp, 'MESA_SHADER_CACHE_DISABLE': 'true'}
        if rpath:
            env['DYLD_LIBRARY_PATH'] = str(lib)     # the ICD has no LC_RPATH for @rpath/libdrm.2.dylib
        if platform_name:
            env['INTEL_STUB_GPU_PLATFORM'] = platform_name
        if shim == 'i915':
            env['DYLD_INSERT_LIBRARIES'] = str(lib / 'libintel_noop_drm_shim.dylib')
        elif shim == 'xe':
            env['DYLD_INSERT_LIBRARIES'] = str(BUILD / 'libbsxe_xe_noop_drm_shim.dylib')
            env['BSXE_XE_SHIM_REPORT'] = str(report)
        env.update(extra_env or {})
        result = subprocess.run([str(BUILD / binary), str(target_lib), *args], env=env,
                                cwd=tmp, capture_output=True, text=True, timeout=300)
        try:
            probe = json.loads(result.stdout.splitlines()[-1])
        except (IndexError, ValueError):
            probe = None                # no line, or cut short by an exit inside the shim
        shim_report = json.loads(report.read_text()) if report.exists() else None
    return result.returncode, probe, result.stderr, shim_report


def normalize_report(report):
    if report is None:
        return None
    report = dict(report)
    report.pop('deadlines', None)       # relative to the wall clock
    return report


def check_fixture(test, name, record, normalize=None):
    path = FIXTURES / f'{name}.json'
    text = json.dumps(record, indent=1, sort_keys=True) + '\n'
    if UPDATE:
        path.parent.mkdir(parents=True, exist_ok=True)
        path.write_text(text)
        return
    test.assertTrue(path.exists(), f'missing fixture {path}; run with BSXE_XE_SHIM_UPDATE_FIXTURES=1')
    want = json.loads(path.read_text())
    if normalize:
        want = normalize(want)
    if want != json.loads(text):
        for key in sorted(set(want) | set(record)):
            if want.get(key) != record.get(key):
                test.fail(f'{name}: {key} differs from the fixture:\n  got  {json.dumps(record.get(key))[:600]}\n'
                          f'  want {json.dumps(want.get(key))[:600]}')


def without_uuid(text):
    """dyld names the ICD by its LC_UUID, which every Mesa patch changes."""
    return re.sub(r'<[0-9A-F]{8}-[0-9A-F]{4}-[0-9A-F]{4}-[0-9A-F]{4}-[0-9A-F]{12}>', '<uuid>', text)


def device(probe):
    return probe['physical_devices'][0]


def command(report, name, route=None):
    hits = [c for c in report['commands'] if c['name'] == name and (route is None or c['route'] == route)]
    return hits[0] if hits else None


class LoaderlessIcd(unittest.TestCase):
    def test_dlopen_needs_libdrm_on_the_search_path(self):
        rc, probe, _, _ = run_probe(None, None, rpath=False)
        self.assertEqual(rc, 1)
        self.assertIn('@rpath/libdrm.2.dylib', probe['dlopen_error'])
        self.assertIn('no LC_RPATH', probe['dlopen_error'])
        probe['dlopen_error'] = without_uuid(probe['dlopen_error'].replace(str(USERLAND.resolve()), '<userland>'))

        def fixture_without_uuid(want):
            want['probe']['dlopen_error'] = without_uuid(want['probe']['dlopen_error'])
            return want
        check_fixture(self, 'no-rpath', {'exit_code': rc, 'probe': probe}, fixture_without_uuid)

    def test_no_shim_no_device(self):
        rc, probe, _, _ = run_probe(None, None)
        self.assertEqual(rc, 1)
        self.assertEqual(probe['icd_negotiate'], 0)
        self.assertEqual(probe['create_instance'], 0)
        self.assertEqual(probe['physical_device_count'], 0)
        self.assertEqual(probe['failed_result'], VK_ERROR_INITIALIZATION_FAILED)
        check_fixture(self, 'no-shim', {'exit_code': rc, 'probe': probe})


class LunarLake(unittest.TestCase):
    def assert_lnl_dispatch(self, probe):
        d = device(probe)
        self.assertEqual(d['device_id'], LNL)
        self.assertEqual(d['vendor_id'], 0x8086)
        self.assertEqual(d['name'], 'Intel(R) Graphics (LNL)')
        self.assertEqual(d['driver_name'], 'Intel open-source Mesa driver')
        self.assertTrue(any(t['flags'] & 0x6 == 0x6 for t in d['memory_types']), 'no host-visible coherent type')
        self.assertTrue(any(q['flags'] & 0x2 for q in d['queue_families']), 'no compute queue family')
        x = d['dispatch']
        for step in ('create_device', 'create_buffer', 'allocate_memory', 'map_memory', 'compute_pipeline',
                     'queue_submit', 'wait_fence', 'queue_wait_idle', 'device_wait_idle'):
            self.assertEqual(x[step], 0, step)
        self.assertFalse(x['executed'])
        self.assertEqual(x['untouched'], x['elements'])     # noop: the CPU's fill survives

    def assert_kernel_clock_deadlines(self, report):
        """A-K2-8: vkprobe's 5 s vkWaitForFences reaches SYNCOBJ_WAIT as an absolute deadline on the kernel clock
        (CLOCK_UPTIME_RAW), about 5 s ahead of it when the shim samples it (before Mesa 9001: 0.78 s on the build
        Mac, Darwin CLOCK_MONOTONIC being 4.2 s behind)."""
        waits = [d for d in report['deadlines'] if d['cmd'] == 'SYNCOBJ_WAIT']
        self.assertTrue(waits, report['deadlines'])
        for d in waits:
            self.assertGreater(d['ahead_of_uptime_raw_ns'], 4_500_000_000, d)
            self.assertLessEqual(d['ahead_of_uptime_raw_ns'], 5_000_000_000, d)

    def test_i915_shim(self):
        rc, probe, _, _ = run_probe('i915')
        self.assertEqual(rc, 0, probe)
        self.assert_lnl_dispatch(probe)
        self.assertEqual([q['flags'] for q in device(probe)['queue_families']], [31])   # i915 path: one family
        check_fixture(self, 'lnl-i915', {'exit_code': rc, 'probe': probe})

    def test_xe_shim_noexec(self):
        rc, probe, stderr, report = run_probe('xe')
        self.assertEqual(rc, 0, (probe, stderr))
        self.assert_lnl_dispatch(probe)
        d = device(probe)
        self.assertEqual([q['flags'] for q in d['queue_families']], [15, 14, 12])        # rcs, ccs, bcs + sparse
        self.assertEqual(d['dispatch']['family'], 1)          # the compute-only family: CCS plus companion RCS
        self.assertEqual(d['timestamp_period_ps'], 52083)    # the fake's 19.2 MHz reference clock
        # the xe KMD path, not i915: every command is a 6.14 xe or core word, none unknown
        names = {c['name'] for c in report['commands']}
        self.assertFalse([n for n in names if n.startswith('unknown')], names)
        for name in ('XE_DEVICE_QUERY', 'XE_VM_CREATE', 'XE_GEM_CREATE', 'NMX_MMAP', 'XE_VM_BIND',
                     'XE_EXEC_QUEUE_CREATE', 'XE_EXEC', 'SYNCOBJ_TIMELINE_WAIT', 'XE_EXEC_QUEUE_GET_PROPERTY'):
            self.assertIn(name, names)
        # what the fake had to be extended with: each is something the real kext must accept
        features = report['features']
        for feature in ('sync-timeline-out', 'sync-timeline-in', 'vm-bind-unmap-all', 'vm-bind-zero-ops',
                        'bind-queue-create', 'vm-bind-on-bind-queue', 'exec-queue-ext-priority', 'exec-no-batch',
                        'exec-queue-get-ban', 'query-gt-topology', 'query-uc-fw-guc', 'vm-bind-flag-dumpable'):
            self.assertGreater(features.get(feature, 0), 0, feature)
        self.assertEqual(features.get('vm-bind-strict-forward', 0), 0)
        # Mesa 9001 (A-K2-8): ENGINE_CYCLES asks for Linux clockid 1, the kernel clock, and xe answers it
        self.assertEqual(report['engine_cycles_clockids'], [1])
        self.assertEqual(report['queries']['6']['errnos'], {})
        self.assert_kernel_clock_deadlines(report)
        self.assertEqual(report['features'].get('mmap-syscall', 0), 0)   # BOs map through 'N' 0x40 only
        self.assertEqual(report['files_opened'], report['files_closed'])
        for close in report['fake_stats_at_close']:                    # ANV leaves nothing behind at close
            for counter in ('bo-live', 'vm-live', 'execq-live', 'umaps-live'):
                self.assertEqual(close[counter], 0, (close['file'], counter))
        self.assertTrue(all(b['first_unmodelled_dword'] == 0 for b in report['batches']))
        check_fixture(self, 'lnl-xe-noexec', {'exit_code': rc, 'probe': probe, 'shim': normalize_report(report)})

    def test_xe_shim_strict_bind_flags(self):
        """Every bind op as ANV issued it, judged by the fake's copy of the kext's rules (A-K2-2: E-D2-BINDFLAGS
        refuses only PREFETCH; MAP_USERPTR is xe's since D3): ANV uses no PREFETCH, so the dispatch passes with DUMPABLE and
        UNMAP_ALL reaching the fake untranslated."""
        rc, probe, stderr, report = run_probe('xe', extra_env={'BSXE_XE_SHIM_STRICT_BIND_FLAGS': '1'})
        self.assertEqual(rc, 0, (probe, stderr))
        self.assert_lnl_dispatch(probe)
        self.assertEqual(command(report, 'XE_VM_BIND')['errnos'], {})
        features = report['features']
        for feature in ('vm-bind-strict-forward', 'vm-bind-unmap-all', 'vm-bind-flag-dumpable'):
            self.assertGreater(features.get(feature, 0), 0, feature)
        self.assertEqual(features.get('vm-bind-unmap-all-ranges', 0), 0)   # nothing translated
        self.assert_kernel_clock_deadlines(report)
        for close in report['fake_stats_at_close']:
            for counter in ('bo-live', 'vm-live', 'execq-live', 'umaps-live'):
                self.assertEqual(close[counter], 0, (close['file'], counter))
        check_fixture(self, 'lnl-xe-strict-bind-flags', {'exit_code': rc, 'probe': probe,
                                                         'shim': normalize_report(report)})

    def test_further_batch_bos_cost_no_create_bind_or_map(self):
        """ANV's batch BO allocation in the patched Mesa (anv_batch_bo_create -> anv_bo_pool_alloc ->
        anv_device_alloc_bo): 48 command buffers recording at once make the same GEM_CREATE, VM_BIND and map calls
        as one, because their batch BOs are entries of one mapped slab parent. A batch BO of its own costs one of
        each, and its bind splits ANV's NULL-initialized heap: xe orders that bind behind all rendering in flight,
        and the next first map of a BO in the VM waits for it (#880)."""
        counts = {}
        for held in (1, 48):
            rc, probe, stderr, report = run_probe('xe', args=('--batch-bos', str(held)))
            self.assertEqual(rc, 0, (probe, stderr))
            self.assertEqual(device(probe)['dispatch']['batch_bos'], held)
            counts[held] = {name: command(report, name)['count']
                            for name in ('XE_GEM_CREATE', 'XE_VM_BIND', 'NMX_MMAP')}
            for close in report['fake_stats_at_close']:
                for counter in ('bo-live', 'vm-live', 'umaps-live'):
                    self.assertEqual(close[counter], 0, (close['file'], counter))
        self.assertEqual(counts[48], counts[1])

    def test_further_long_command_buffers_reuse_their_batch_slab_parents(self):
        """Mesa 9013 (#880), ANV's slab parents for batch BOs (anv_slab_alloc / anv_slab_free). bsxe-vkprobe
        --batch-rounds records and frees command buffers one after another, each long enough to chain batch BOs up to
        256 KiB. Freeing a buffer returns its batch BOs to their slabs, and pb_slabs frees a slab once all of its
        entries are free and have been handed out (after 8 buffers for the 256 KiB entries), then asks for a new one.
        40 buffers must make the same GEM_CREATE, VM_BIND, map and unmap calls as 2: without 9013 they make 10 more
        slab parents and release 10, each a create, a bind, a whole-parent map, an unmap, an unbind and a close."""
        counts = {}
        for rounds in (2, 40):
            rc, probe, stderr, report = run_probe('xe', args=('--batch-rounds', str(rounds)))
            self.assertEqual(rc, 0, (probe, stderr))
            self.assertEqual(device(probe)['dispatch']['batch_rounds'], rounds)
            self.assertEqual(device(probe)['dispatch']['batch_rounds_result'], 0)
            counts[rounds] = {name: command(report, name)['count']
                              for name in ('XE_GEM_CREATE', 'XE_VM_BIND', 'NMX_MMAP', 'NMX_MUNMAP', 'GEM_CLOSE')}
            for close in report['fake_stats_at_close']:
                for counter in ('bo-live', 'vm-live', 'umaps-live'):
                    self.assertEqual(close[counter], 0, (close['file'], counter))
        self.assertEqual(counts[40], counts[2])

    def private_image(self, kind, extra_env=None):
        """bsxe-vkprobe --private-image: the Metal plugin's image for a Private colour render target, 5120x2880
        R16G16B16A16_UNORM, on a memory type whose flags are exactly DEVICE_LOCAL, cleared whole by a render pass.
        Returns the probe's record of it, stderr and the shim's accepted binds as {(backing, PAT index): largest}."""
        rc, probe, stderr, report = run_probe('xe', args=('--family', 'any', '--private-image', kind),
                                              extra_env=extra_env)
        self.assertEqual(rc, 0, (probe, stderr[-2000:]))
        d = device(probe)
        image = d['private_image']
        self.assertEqual(image['clear_pass'], 0)
        self.assertEqual(d['memory_types'][image['large']['type']]['flags'], 0x1)       # DEVICE_LOCAL, nothing else
        self.assertEqual(command(report, 'XE_VM_BIND')['errnos'], {})                     # the fake's copy of xe's rules
        binds = {(b['backing'], b['pat']): b['largest'] for b in report['binds_by_pat']}
        return d, image, stderr, binds

    def test_memory_without_a_cpu_view_is_bound_unsnooped(self):
        """Mesa 9011 (#716), ANV's vkAllocateMemory and vm_bind on Xe2. Memory of a type without HOST_VISIBLE has no
        CPU view on Darwin, so its BO is created write-combined and bound with PAT index 0 (no snoop), as Linux binds
        it; before, PAT index 1 like every BO. Everything that has or can get a CPU view stays write-back on index 1:
        ANV's own BOs, and the 256x256 image, whose 512 KiB come from a slab shared with host-visible memory. The
        memory cannot be mapped, and a host-transfer image, which ANV maps at bind, is offered host-visible types
        only."""
        d, image, _, binds = self.private_image('plain')
        size = image['large']['size']
        self.assertGreaterEqual(binds.get(('wc', 0), 0), size, binds)
        self.assertEqual({key for key in binds if key[0] == 'wb'}, {('wb', 1)}, binds)
        self.assertLess(binds[('wb', 1)], size, binds)
        self.assertEqual({key for key in binds if key[0] == 'wc'}, {('wc', 0)}, binds)
        self.assertLess(image['small']['size'], 1 << 20)
        self.assertEqual(image['map_memory'], VK_ERROR_MEMORY_MAP_FAILED)
        host_bits = image['host_transfer_type_bits']
        self.assertTrue(host_bits)
        for index, memory_type in enumerate(d['memory_types']):
            if host_bits & (1 << index):
                self.assertTrue(memory_type['flags'] & 0x2, (index, memory_type))     # HOST_VISIBLE

    def test_sparse_bind_of_a_slab_entry_carries_its_parents_pat_index(self):
        """Mesa 9011 (#716), ANV's vkQueueBindSparse on Xe2 (anv_vm_bind_to_drm_xe_vm_bind). bsxe-vkprobe
        --sparse-bind binds a sparse buffer to 64 KiB of memory type 0, which has no CPU view. An allocation that small
        is a slab entry: a range of a BO that also holds host-visible memory, so that BO is created write-back and
        bound with PAT index 1. The sparse bind names that BO and has to carry its index. xe refuses index 0 (no
        snoop) for a write-back BO with EINVAL (xe_vm_bind_ioctl_validate_bo), and ANV answers a refused bind by
        declaring the device lost."""
        rc, probe, stderr, report = run_probe('xe', args=('--family', 'any', '--sparse-bind'))
        self.assertEqual(command(report, 'XE_VM_BIND')['errnos'], {}, stderr[-2000:])
        self.assertEqual(rc, 0, (probe, stderr[-2000:]))
        d = device(probe)
        sparse = d['sparse_bind']
        self.assertEqual((sparse['buffer']['type'], sparse['buffer']['size']), (0, 64 * 1024))
        self.assertEqual(d['memory_types'][0]['flags'], 0x1)                              # DEVICE_LOCAL, nothing else
        self.assertEqual((sparse['bind_sparse'], sparse['queue_idle']), (0, 0))
        self.assertEqual({(b['backing'], b['pat']) for b in report['binds_by_pat']}, {('wb', 1)})

    def test_compressed_type_keeps_ccs_and_fast_clears(self):
        """Mesa 9012 (#716). On Xe2 ANV on Darwin lists a second type whose flags are exactly DEVICE_LOCAL, after the
        plain one: memory of it is bound with the compressed PAT index 9, the image keeps CCS, and the render pass's
        CLEAR of the whole 5K target is a fast clear (3DSTATE_PS Render Target Fast Clear Enable in ANV's batch, read
        with Mesa's own decoder). The same image on the plain type loses CCS at bind and is cleared by a rectangle
        that writes all of it, which is what every image did before. A sampled depth attachment gets no aux surface
        although a compressed type exists (#124: bound to the plain type it would keep a HiZ that Xe2 cannot
        sample)."""
        fast, slow = 'Render Target Fast Clear Enable: true', 'Render Target Fast Clear Enable: false'
        d, image, stderr, binds = self.private_image('compressed', {'INTEL_DEBUG': 'bat,perf'})
        self.assertEqual([t['flags'] for t in d['memory_types']][:4], [0x1, 0x1, 0x7, 0xf])
        self.assertEqual(image['large']['type'], 1)
        size = image['large']['size']
        self.assertGreaterEqual(binds.get(('wc', 9), 0), size, binds)
        self.assertEqual({key for key in binds if key[0] != 'wc'}, {('wb', 1)}, binds)
        self.assertEqual({key for key in binds if key[0] == 'wc'}, {('wc', 9)}, binds)   # the small one: a compressed slab
        self.assertEqual(image['map_memory'], VK_ERROR_MEMORY_MAP_FAILED)
        self.assertNotIn('BO lacks CCS support', stderr)
        self.assertEqual((stderr.count(fast), stderr.count(slow)), (1, 0))
        self.assertIn('sampled depth without CCS on Xe2', stderr)
        d, image, stderr, binds = self.private_image('plain', {'INTEL_DEBUG': 'bat,perf'})
        self.assertEqual(image['large']['type'], 0)
        self.assertGreaterEqual(binds.get(('wc', 0), 0), size, binds)
        self.assertNotIn(('wc', 9), binds)
        self.assertIn('BO lacks CCS support', stderr)
        self.assertEqual((stderr.count(fast), stderr.count(slow)), (0, 1))

    def test_xe_shim_exec_on_fake(self):
        """The fake interprets MI_NOOP/MI_STORE_DATA_IMM/MI_BATCH_BUFFER_END only: ANV's first batch hangs it."""
        rc, probe, _, report = run_probe('xe', extra_env={'BSXE_XE_SHIM_EXEC': 'fake'})
        self.assertEqual(rc, 1)
        self.assertEqual(device(probe)['dispatch']['create_device'], VK_ERROR_DEVICE_LOST)
        self.assertEqual(report['features']['exec-on-fake-hang'], 1)
        self.assertEqual(report['fake_hang']['first_unmodelled_dword'], 0)
        self.assertEqual(report['fake_hang']['dwords'][0][:6], '0x6105')   # GFXPIPE STATE_SIP header
        self.assertIn(str(ECANCELED), command(report, 'XE_EXEC')['errnos'])
        check_fixture(self, 'lnl-xe-exec-fake', {'exit_code': rc, 'probe': probe, 'shim': normalize_report(report)})

    def test_xe_shim_queue_ban_recover(self):
        """#624 stage 2: xe bans the queue at the init batch (the shim's first batch exec), so the dispatch submit
        returns DEVICE_LOST; Mesa patch 9008's bigsurf_anv_replace_queues gives the queue a new exec queue on the same
        VM and the same command buffer then submits and completes. The render family has one exec queue per queue,
        the compute family also a companion RCS queue, which is replaced with it."""
        for family, queues in (('any', 1), ('compute-only', 2)):
            with self.subTest(family=family):
                rc, probe, stderr, report = run_probe('xe', extra_env={'BSXE_XE_SHIM_BAN_AT': '1'},
                                                      args=('--recover', '--family', family))
                self.assertEqual(rc, 0, stderr[-2000:])
                dispatch = device(probe)['dispatch']
                self.assertEqual(dispatch['queue_submit'], VK_ERROR_DEVICE_LOST)
                self.assertEqual(dispatch['replace_queues'], 0)
                self.assertEqual(dispatch['queue_submit_after_replace'], 0)
                self.assertEqual(dispatch['wait_fence'], 0)
                self.assertEqual(dispatch['device_wait_idle'], 0)
                features = report['features']
                self.assertEqual(features['exec-queue-banned'], 1)
                self.assertGreaterEqual(features['exec-on-banned-queue'], 1)
                self.assertEqual(features['exec-queue-create'], 2 * queues)   # vkCreateDevice's, the replacement's
                self.assertEqual(features['exec-queue-destroy'], 2 * queues)  # the replaced ones, vkDestroyDevice's
                self.assertIn(str(ECANCELED), command(report, 'XE_EXEC')['errnos'])

    def test_xe_exec_enomem_once(self):
        """#1055: xe refuses the dispatch's exec with ENOMEM, as xe_exec_ioctl does when validation cannot place the
        VM's BOs in TT. Without the opt-in ANV retries as upstream does and the submit goes in on the third attempt.
        With Mesa patch 9014's bigsurf_anv_exec_enomem_once the submit returns VK_ERROR_OUT_OF_DEVICE_MEMORY after one
        attempt, the device is not lost, and the same submit info and fence then go in and complete; refused twice,
        each submit makes exactly one attempt."""
        rc, _, stderr, report = run_probe('xe', args=('--family', 'any'))
        self.assertEqual(rc, 0, stderr[-2000:])
        dispatch_exec = report['jobs_with_batch']   # the dispatch's exec is the last one with a batch
        self.assertEqual(report['exec_attempts'], dispatch_exec)

        rc, probe, stderr, report = run_probe('xe', extra_env={'BSXE_XE_SHIM_ENOMEM_AT': f'{dispatch_exec}:2'},
                                              args=('--family', 'any'))
        self.assertEqual(rc, 0, stderr[-2000:])
        self.assertEqual(device(probe)['dispatch']['queue_submit'], 0)
        self.assertEqual(report['features']['exec-enomem'], 2)
        self.assertEqual(report['exec_attempts'], dispatch_exec + 2)

        rc, probe, stderr, report = run_probe('xe', extra_env={'BSXE_XE_SHIM_ENOMEM_AT': f'{dispatch_exec}:1'},
                                              args=('--family', 'any', '--enomem-once'))
        self.assertEqual(rc, 0, stderr[-2000:])
        dispatch = device(probe)['dispatch']
        self.assertEqual(dispatch['queue_submit'], VK_ERROR_OUT_OF_DEVICE_MEMORY)
        self.assertEqual(dispatch['queue_submit_again'], 0)
        self.assertEqual(dispatch['wait_fence'], 0)
        self.assertEqual(dispatch['queue_wait_idle'], 0)
        self.assertEqual(report['features']['exec-enomem'], 1)
        self.assertEqual(report['exec_attempts'], dispatch_exec + 1)
        self.assertNotIn('keeps returning ENOMEM', stderr)

        rc, probe, stderr, report = run_probe('xe', extra_env={'BSXE_XE_SHIM_ENOMEM_AT': f'{dispatch_exec}:2'},
                                              args=('--family', 'any', '--enomem-once'))
        self.assertEqual(rc, 1)
        dispatch = device(probe)['dispatch']
        self.assertEqual(dispatch['queue_submit'], VK_ERROR_OUT_OF_DEVICE_MEMORY)
        self.assertEqual(dispatch['queue_submit_again'], VK_ERROR_OUT_OF_DEVICE_MEMORY)
        self.assertEqual(report['features']['exec-enomem'], 2)
        self.assertEqual(report['exec_attempts'], dispatch_exec + 1)

    def test_xe_shim_models_only_lnl(self):
        rc, _, stderr, _ = run_probe('xe', 'tgl')
        self.assertEqual(rc, 78)
        self.assertIn('only lnl', stderr)


class ChipMatrix(unittest.TestCase):
    def test_i915_chip_list(self):
        results = {}
        for chip in CHIPS:
            rc, probe, _, _ = run_probe('i915', chip, args=('--family', 'any'))
            d = probe['physical_devices'][0] if probe and probe.get('physical_devices') else {}
            results[chip] = {'exit_code': rc, 'ok': bool(probe and probe.get('ok')), 'name': d.get('name'),
                             'device_id': d.get('device_id'), 'failed_step': probe.get('failed_step') if probe else
                             'no output', 'compute_pipeline': d.get('dispatch', {}).get('compute_pipeline')}
        passed = [c for c, r in results.items() if r['ok']]
        self.assertGreaterEqual(len(passed), 20, results)       # §5.7: >= 20/21, lnl required
        self.assertIn('lnl', passed)
        check_fixture(self, 'i915-chip-matrix', {'passed': len(passed), 'total': len(CHIPS), 'chips': results})


class WindowSurface(unittest.TestCase):
    """#1037: an application's window-surface calls on an ICD built with --platforms macos, made by bsxe-wsiprobe on
    a CAMetalLayer that is in no window. Runs Mesa's Metal WSI with patch 9010 and ANV on the xe shim: each drawable's
    IOSurface pages are imported as a userptr, the frame is copied into them by the present's submission, and the
    drawable is presented after that submission's fence. The shim completes a batch without executing it, so the
    pixels are not checked here."""

    @classmethod
    def setUpClass(cls):
        identity = json.loads((USERLAND / 'build.json').read_text()).get('identity', {})
        if identity.get('platforms') != 'macos':
            raise unittest.SkipTest(f'{USERLAND} is not a --platforms macos build: its ICD has no window surface')

    def assert_window_surface(self, *, library=None, extra_args=(), extra_env=None, rpath=True):
        counts = {}
        for frames in (4, 24):
            rc, probe, stderr, report = run_probe('xe', binary='bsxe-wsiprobe',
                                                  args=(*extra_args, '--frames', str(frames)),
                                                  extra_env=extra_env, rpath=rpath, library=library)
            self.assertEqual(rc, 0, (probe, stderr[-2000:]))
            self.assertEqual(probe['surface_supported'], 1)
            self.assertEqual(probe['min_image_count'], 3)
            self.assertEqual(probe['first'], {'width': 647, 'height': 481, 'presented': frames})
            self.assertEqual(probe['frame_after_resize'], VK_SUBOPTIMAL_KHR)
            self.assertEqual(probe['second'], {'width': 1024, 'height': 600, 'presented': frames})
            imports = report['features']['vm-bind-userptr-accepted']
            # an imported surface's pages are the task's, mapped write-back: bound snooped (PAT index 1), never unsnooped
            self.assertEqual({b['pat'] for b in report['binds_by_pat'] if b['backing'] == 'userptr'}, {1})
            self.assertGreaterEqual(imports, 2)
            self.assertLessEqual(imports, 6)
            counts[frames] = {name: command(report, name)['count']
                              for name in ('XE_GEM_CREATE', 'XE_VM_BIND', 'NMX_MMAP')}
            for close in report['fake_stats_at_close']:
                for counter in ('bo-live', 'vm-live', 'umaps-live'):
                    self.assertEqual(close[counter], 0, (close['file'], counter))
        self.assertEqual(counts[24], counts[4])

    def test_presents_resizes_and_returns_everything(self):
        """Two swapchains (647x481, then 1024x600 after the layer grows) present every frame, and the old one
        reports VK_SUBOPTIMAL_KHR once the layer's size differs. A layer cycles through at most 3 surfaces, and each
        is imported once per swapchain: 6 times as many frames cost no further buffer, bind or map. Teardown leaves
        no buffer, VM or mapping behind."""
        self.assert_window_surface()

    def test_khronos_loader_presents_resizes_and_returns_everything(self):
        """#1037: the same two-swapchain scenario driven through Khronos libvulkan.1.dylib and the staged ICD
        manifest rather than dlopening the ICD directly. Verifies that the loader exports and dispatches
        vkCreateMetalSurfaceEXT to ANV and resolves libdrm through the ICD's LC_RPATH without DYLD_LIBRARY_PATH."""
        loader = os.environ.get('BSXE_VULKAN_LOADER')
        if not loader:
            raise unittest.SkipTest('set BSXE_VULKAN_LOADER to a native libvulkan.1.dylib to test Khronos loader dispatch')
        manifests = sorted((USERLAND / 'stage/share/vulkan/icd.d').glob('*.json'))
        self.assertEqual(len(manifests), 1, manifests)
        manifest = str(manifests[0].resolve())
        self.assert_window_surface(
            library=Path(loader),
            extra_args=('--loader',),
            extra_env={'VK_DRIVER_FILES': manifest, 'VK_ICD_FILENAMES': manifest},
            rpath=False,
        )


if __name__ == '__main__':
    unittest.main()
