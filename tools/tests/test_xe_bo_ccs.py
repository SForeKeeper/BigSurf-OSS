"""#880 E-BO-WB-NO-CCS: a write-back cached user BO costs no GPU job and no fence sleep in its whole life.
Run: python3 -I tools/tests/test_xe_bo_ccs.py

xe_bo.c's xe_bo_move and xe_bo_needs_ccs_pages (edited and pristine) and TTM's ttm_bo_vm_fault_idle are compiled
with the doubles in kexts/BigSurfXe/tests/bo/BoCcsTests.c: an integrated GPU of graphics version 20 with flat CCS.
The budget is in migrate jobs and in sleeps on a fence the GPU has not signalled: create, map (the first CPU fault,
which NMX_DRM_IOCTL_MMAP takes inside the ioctl), evict, restore. The pristine sources are the control: there the
create of a WB BO queues a CCS clear and the map sleeps on it.

#880 E-BO-WAIT: glue/xe/bsxe_wait.c is compiled in too. The map's sleep on a kernel fence is in its
map-kernel-fence row with the time slept, and each xe_migrate_clear is counted by the BO's caching.
"""
import importlib.util
import subprocess
import tempfile
import unittest
from pathlib import Path

ROOT = Path(__file__).resolve().parents[2]
KEXT = ROOT / 'kexts/BigSurfXe'
BO_C = 'vendor/linux-6.14/drivers/gpu/drm/xe/xe_bo.c'
VM_C = 'vendor/drm-kmod/drivers/gpu/drm/ttm/ttm_bo_vm.c'
STEPS = ('create', 'map', 'evict', 'restore')
CCS_DATA = 2   # XE_MIGRATE_CLEAR_FLAG_CCS_DATA

spec = importlib.util.spec_from_file_location('fork_xe', ROOT / 'tools/fork-xe.py')
fx = importlib.util.module_from_spec(spec)
spec.loader.exec_module(fx)


def source(rel, edited):
    text = (KEXT / rel).read_text()
    if edited:
        for e in fx.load(KEXT / 'fork_edits.py'):
            if e.path == rel:
                text, _ = fx._apply_one(text, e)
    return text


def function(text, start):
    a = text.index(start)
    return text[a:text.index('\n}\n', a) + 3]


def pt_layout():
    header = source('vendor/drm-kmod/linuxkpi/bsd/include/linux/dma-resv.h', True)
    start = header.index('enum bsxe_pt_path {')
    stop = header.index('struct bsxe_fault_fence {', start)
    return header[start:stop]


def rows(out):
    return {l.split(' ', 1)[0]: dict(t.split('=') for t in l.split(' ')[1:]) for l in out.strip().split('\n')}


class BoCcs(unittest.TestCase):
    runs = {}

    def test_placement_before_mmap_pin(self):
        hooks = source('glue/xe/bsxe_xe_hooks.c', False)
        shim = source('shim/nullmoth/override/src/nmx_drm_os.c', True)
        body = (KEXT / 'tests/bo/MmapPinTests.c').read_text().replace(
            '/* Production mmap placement and pin callbacks */',
            function(hooks, 'int bsxe_mmap_validate_placement(') + function(shim, 'static int nmx_ttm_pin('))
        with tempfile.TemporaryDirectory() as tmp:
            path = Path(tmp) / 'mmap.c'
            path.write_text(body)
            exe = path.with_suffix('')
            subprocess.run(['xcrun', 'clang', '-std=gnu11', '-Wall', '-Werror', str(path), '-o', str(exe)], check=True)
            subprocess.run([str(exe)], check=True)

    def test_pt_parent_lifetime_and_dispatch(self):
        pt = source('vendor/linux-6.14/drivers/gpu/drm/xe/xe_pt.c', True)
        gt = source('vendor/linux-6.14/drivers/gpu/drm/xe/xe_gt_tlb_invalidation.c', True)
        body = (KEXT / 'tests/bo/PtFenceTests.c').read_text().replace('/* PT trace layout */', pt_layout())
        starts = ('static void bsxe_pt_parent_ready(', 'static void invalidation_fence_cb(',
                  'static void invalidation_fence_work_func(', 'static void invalidation_fence_init(')
        body = body.replace('/* PT producer functions */', '\n'.join(function(pt, s) for s in starts))
        body = body.replace('/* Held TLB reader */', function(gt, 'int bsxe_fault_tlb_object('))
        with tempfile.TemporaryDirectory() as tmp:
            source_path = Path(tmp) / 'pt.c'
            source_path.write_text(body)
            exe = Path(tmp) / 'pt'
            subprocess.run(['xcrun', 'clang', '-std=gnu11', '-Wall', '-Werror', '-Wno-unused-variable',
                            '-fsanitize=address,undefined', '-fno-sanitize-recover=all', str(source_path), '-o', str(exe)], check=True)
            subprocess.run([str(exe)], check=True)

    @classmethod
    def setUpClass(cls):
        test = (KEXT / 'tests/bo/BoCcsTests.c').read_text().replace('/* PT trace layout */', pt_layout())
        for tag in ('// ACTUAL_XE_BO', '// ACTUAL_TTM_VM', '// ACTUAL_BSXE_WAIT'):
            assert tag in test, tag
        hooks = (KEXT / 'glue/include/bsxe_hooks.h').read_text()
        a = hooks.index('enum { BSXE_WT_CREATE,')
        wait = hooks[a:hooks.index('\n', hooks.index('int  bsxe_wt_format(', a)) + 1] + '\n'.join(
            l for l in (KEXT / 'glue/xe/bsxe_wait.c').read_text().split('\n') if not l.startswith('#include'))
        resv = source('vendor/drm-kmod/drivers/dma-buf/dma-resv.c', True)
        resv_types = source('vendor/drm-kmod/linuxkpi/bsd/include/linux/dma-resv.h', True)
        start = resv_types.index('struct bsxe_fault_fence {')
        fault_layout = resv_types[start:resv_types.index('};', start) + 2]
        gt = source('vendor/linux-6.14/drivers/gpu/drm/xe/xe_gt_tlb_invalidation.c', True)
        test = (test.replace('// ACTUAL_BSXE_WAIT', wait)
                    .replace('// ACTUAL_FAULT_LAYOUT', fault_layout)
                    .replace('// ACTUAL_FAULT_OBJECT', function(gt, 'int bsxe_fault_tlb_object('))
                    .replace('// ACTUAL_RESV_WAIT', function(resv, 'long bsxe_dma_resv_wait('))
                    .replace('// ACTUAL_BO_CACHING', function(source(BO_C, True), 'int bsxe_wt_cpu_caching(')))
        with tempfile.TemporaryDirectory() as d:
            for edited in (True, False):
                bo = source(BO_C, edited)
                src = (test.replace('// ACTUAL_XE_BO', function(bo, 'static int xe_bo_move(') +
                                    function(bo, 'bool xe_bo_needs_ccs_pages('))
                       .replace('// ACTUAL_TTM_VM',
                                function(source(VM_C, edited), 'static vm_fault_t ttm_bo_vm_fault_idle(')))
                path = Path(d) / ('bo%d.c' % edited)
                path.write_text(src)
                exe = path.with_suffix('')
                r = subprocess.run(['xcrun', 'clang', '-std=gnu11', '-g', '-Wall', '-Werror', '-Wno-unused-function',
                                    '-Wno-unused-variable', '-fsanitize=address,undefined',
                                    '-fno-sanitize-recover=all', '-I', str(KEXT / 'glue/include'), str(path), '-o', str(exe)],
                                   capture_output=True, text=True)
                if r.returncode:
                    raise AssertionError(r.stderr[-4000:])
                for case in ('wb', 'wc', 'pages', 'origin', 'off'):
                    p = subprocess.run([str(exe), case], capture_output=True, text=True, timeout=60)
                    if p.returncode:
                        raise AssertionError(case + p.stdout[-2000:] + p.stderr[-2000:])
                    cls.runs[(edited, case)] = rows(p.stdout)

    def test_wb_bo_budget_no_job_no_sleep(self):
        r = self.runs[(True, 'wb')]
        for s in STEPS:
            with self.subTest(s):
                self.assertEqual(r[s], {'rc': '0', 'clears': '0', 'clear-flags': '0', 'copies': '0',
                                        'kernel-fences': '0', 'sleeps': '0', 'pm': '0'})

    def test_pristine_wb_create_queues_a_clear_and_the_map_sleeps_on_it(self):
        r = self.runs[(False, 'wb')]
        self.assertEqual((r['create']['clears'], r['create']['clear-flags'], r['create']['kernel-fences']),
                         ('1', str(CCS_DATA), '1'))
        self.assertEqual(r['create']['sleeps'], '0')    # the create ioctl returns with the job queued
        self.assertEqual(r['map']['sleeps'], '1')       # the map waits for the GPU
        self.assertEqual(r['map']['rc'], '0')

    def test_wc_bo_keeps_its_ccs_work(self):
        e, p = self.runs[(True, 'wc')], self.runs[(False, 'wc')]
        self.assertEqual({s: e[s] for s in STEPS}, {s: p[s] for s in STEPS})
        self.assertEqual((e['create']['clears'], e['create']['clear-flags'], e['create']['kernel-fences']),
                         ('1', str(CCS_DATA), '1'))
        self.assertEqual(e['map']['sleeps'], '1')
        self.assertEqual((e['evict']['copies'], e['restore']['copies']), ('1', '1'))   # CCS state out and back
        for s in STEPS:
            self.assertEqual((e[s]['rc'], e[s]['pm']), ('0', '0'), s)

    def test_only_the_wb_bo_on_flat_ccs_integrated_changes(self):
        e, p = self.runs[(True, 'pages')], self.runs[(False, 'pages')]
        self.assertEqual({k for k in e if e[k] != p[k]}, {'lnl-user-wb'})
        self.assertEqual(e['lnl-user-wb']['ccs-pages'], '0')
        self.assertEqual(e['lnl-user-wc']['ccs-pages'], '1')
        self.assertEqual(e['dg2-vram-wc']['ccs-pages'], '1')
        for k in ('lnl-kernel', 'mtl-user-wb', 'dg2-system-wb', 'bmg-vram-wc'):
            self.assertEqual(e[k]['ccs-pages'], '0', k)

    def test_waits_table_names_the_fence_sleep_and_counts_clears_by_caching(self):
        wc, wb = self.runs[(True, 'wc')]['waits'], self.runs[(True, 'wb')]['waits']
        # WC: the create's clear, then the map sleeps once for the harness's 23.4 ms; the restore's copy is no clear
        self.assertEqual(wc, {'clears-wb': '0', 'clears-other': '1', 'kfence-count': '1',
                              'kfence-ns': '23400000', 'kfence-over-8ms': '1'})
        self.assertEqual(wb, {'clears-wb': '0', 'clears-other': '0', 'kfence-count': '0', 'kfence-ns': '0',
                              'kfence-over-8ms': '0'})
        # without the edits nothing reaches the table
        self.assertEqual(self.runs[(False, 'wc')]['waits']['kfence-count'], '0')
        self.assertEqual(self.runs[(False, 'wb')]['waits']['clears-wb'], '0')


if __name__ == '__main__':
    unittest.main(verbosity=2)
