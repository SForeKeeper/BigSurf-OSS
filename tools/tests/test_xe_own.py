"""#676 ownership instruments with the actual sources. Run: python3 -I tools/tests/test_xe_own.py

nmx_page.c's registry, allocation and user-pin sections with the E-NMX-OWN block (fork edits applied) are compiled
with the host doubles in kexts/BigSurfXe/tests/own and linked with glue/xe/bsxe_own.c, which is compiled against
tests/own/stubs. Each case drives the page-table write hooks as xe's bind, unbind, VM close and GGTT paths call
them. xe_vm_populate_pgtable is pasted in edited and pristine: the pristine one writes the first entry's page into
the last entry of a 511-entry GPU-path update (E-PT-POPULATE-CHUNK). The reg-* cases, unpin-batch and threads run the
page registry (E-NMX-REGTABLE): its table and hash, stripe-batched pin and unpin, and two threads on its locks.
The bound-* cases run the pool's release of wholly free chunks to xnu and its tick (pool_release, nmx_page_tick):
watermarks, the reserve floor, pages still in use, refill/release stability and a random run with release passes.
"""
import importlib.util
import os
import subprocess
import tempfile
import unittest
from pathlib import Path

ROOT = Path(__file__).resolve().parents[2]
KEXT = ROOT / 'kexts/BigSurfXe'
BASE = KEXT / 'tests/own'
PAGE_C = 'shim/nullmoth/bsdcompat/src/nmx_page.c'
LINUX_PAGE_C = 'shim/nullmoth/override/src/linux_page.c'
PT_C = 'vendor/linux-6.14/drivers/gpu/drm/xe/xe_pt.c'
SECTIONS = (('enum backing_kind {', 'int nmx_page_init(void)\n'),
            ('static void page_record_init(', '/*\n * ---- VM objects'),
            ('/* ---- physical <-> page <-> kernel address', 'bool nmx_phys_in_dmap('))
CASES = ('bind-unbind', 'foreign', 'leave-mapped', 'leave-before-tlb', 'table-retire', 'vm-closed', 'pool-poison',
         'ggtt', 'leave-ggtt', 'ext', 'pin-lifetime', 'pin-repin', 'pin-ack-race', 'managed-pin', 'iommu', 'default-off', 'populate-chunk',
         'vmap-foreign', 'reg-lookup', 'reg-release', 'reg-retire', 'unpin-batch', 'threads', 'buddy-orders',
         'buddy-partial', 'buddy-no-cross', 'buddy-fallback', 'buddy-refill', 'buddy-random', 'buddy-noretry',
         'buddy-own-2m', 'bound-release', 'bound-busy', 'bound-reserve', 'bound-tick', 'bound-oscillate',
         'bound-random', 'bound-fallback')
CFLAGS = ['clang', '-std=gnu11', '-g', '-fsanitize=address,undefined', '-fno-sanitize-recover=all', '-Wall',
          '-Werror', '-Wno-unused-function']

spec = importlib.util.spec_from_file_location('fork_xe', ROOT / 'tools/fork-xe.py')
fx = importlib.util.module_from_spec(spec)
spec.loader.exec_module(fx)


def edited_text(rel):
    text = (KEXT / rel).read_text()
    for e in fx.load(KEXT / 'fork_edits.py'):
        if e.path == rel:
            text, _ = fx._apply_one(text, e)
    return text


def populate(text, name):
    a = text.index('xe_vm_populate_pgtable(struct xe_migrate_pt_update')
    body = text[a:text.index('\n}\n', a) + 3]
    return 'void\n' + body.replace('xe_vm_populate_pgtable', name, 1)


class Own(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        cls.tmp = tempfile.TemporaryDirectory()
        d = Path(cls.tmp.name)
        page = edited_text(PAGE_C)
        shim = '\n'.join(page[page.index(a):page.index(b, page.index(a))] for a, b in SECTIONS)
        pops = populate(edited_text(PT_C), 'xe_vm_populate_pgtable') + '\n' + \
            populate((KEXT / PT_C).read_text(), 'pristine_populate_pgtable')
        lp = edited_text(LINUX_PAGE_C)
        a = lp.index('vm_page_t nmx_page_alloc_block(unsigned int order, int req);')
        alloc_pages = lp[a:lp.index('\n}\n', lp.index('linux_alloc_pages(gfp_t flags', a)) + 3]
        src = (BASE / 'OwnTests.c').read_text().replace('// ACTUAL_SHIM_SOURCES', shim) \
            .replace('// ACTUAL_POPULATE', pops).replace('// ACTUAL_LINUX_ALLOC_PAGES', alloc_pages)
        fixture = d / 'OwnTests.c'
        fixture.write_text(src)
        inc = ['-I%s' % (BASE / 'stubs'), '-I%s' % (KEXT / 'glue/include')]
        subprocess.run(CFLAGS + inc + ['-c', str(fixture), '-o', str(d / 'tests.o')], check=True)
        subprocess.run(CFLAGS + inc + ['-c', str(KEXT / 'glue/xe/bsxe_own.c'), '-o', str(d / 'own.o')], check=True)
        cls.exe = d / 'own'
        subprocess.run(CFLAGS + [str(d / 'tests.o'), str(d / 'own.o'), '-o', str(cls.exe)], check=True)

    @classmethod
    def tearDownClass(cls):
        cls.tmp.cleanup()

    def test_cases(self):
        for case in CASES:
            with self.subTest(case):
                r = subprocess.run([str(self.exe), case], capture_output=True, text=True,
                                   env=dict(os.environ, ASAN_OPTIONS='detect_leaks=0'))
                self.assertEqual(r.returncode, 0, r.stdout + r.stderr)
                self.assertIn('own %s PASS' % case, r.stdout)


if __name__ == '__main__':
    unittest.main(verbosity=2)
