"""kmem_free on NullMoth's page pool with the actual allocator text. Run: python3 -I tools/tests/test_xe_kmem_free.py

nmx_page.c's registry, backings, nmx_phys_to_page and kmem functions (with the fork edits applied) are compiled with
the host doubles in kexts/BigSurfXe/tests/kmem. The pristine source is the control: a block freed twice, an address
the pool never allocated and a free longer than its block all walk past a page-record allocation (#676,
E-NMX-KMEM-FOREIGN).
"""
import importlib.util
import os
import subprocess
import tempfile
import unittest
from pathlib import Path

ROOT = Path(__file__).resolve().parents[2]
KEXT = ROOT / 'kexts/BigSurfXe'
BASE = KEXT / 'tests/kmem'
PAGE_C = 'shim/nullmoth/bsdcompat/src/nmx_page.c'
SECTIONS = (('enum backing_kind {', 'int nmx_page_init(void)\n'),
            ('static void page_record_init(', 'void vm_page_wire(vm_page_t m)\n'),
            ('/* ---- physical <-> page <-> kernel address', '/* the page record for a kernel address'),
            ('void *kmem_alloc_contig(', 'void *contigmalloc('))
DEFECTS = ('double-free', 'foreign-free', 'overlong-free')

spec = importlib.util.spec_from_file_location('fork_xe', ROOT / 'tools/fork-xe.py')
fx = importlib.util.module_from_spec(spec)
spec.loader.exec_module(fx)


def sources(edited):
    page = (KEXT / PAGE_C).read_text()
    if edited:
        for e in fx.load(KEXT / 'fork_edits.py'):
            if e.path == PAGE_C:
                page, _ = fx._apply_one(page, e)
    return '\n'.join(page[page.index(a):page.index(b, page.index(a))] for a, b in SECTIONS)


class KmemFree(unittest.TestCase):
    def build(self, d, edited):
        src = (BASE / 'KmemFreeTests.c').read_text().replace('// ACTUAL_SHIM_SOURCES', sources(edited))
        fixture = Path(d) / ('KmemFree%s.c' % ('' if edited else 'Pristine'))
        fixture.write_text(src)
        exe = fixture.with_suffix('')
        subprocess.run(['clang', '-std=gnu11', '-g', '-fsanitize=address,undefined', '-fno-sanitize-recover=all',
                        '-Wall', '-Werror', '-Wno-unused-function', '-Wno-unused-variable', '-I%s' % BASE] +
                       (['-DEDITED'] if edited else []) +
                       [str(fixture), '-o', str(exe)], check=True)
        return exe

    def run_case(self, exe, case):
        return subprocess.run([str(exe), case], capture_output=True, text=True,
                              env=dict(os.environ, ASAN_OPTIONS='detect_leaks=0'))

    def test_frees_and_refusals(self):
        with tempfile.TemporaryDirectory() as d:
            exe = self.build(d, True)
            for case in ('run-free', 'chunk-free') + DEFECTS:
                with self.subTest(case):
                    r = self.run_case(exe, case)
                    self.assertEqual(r.returncode, 0, r.stdout + r.stderr)
                    self.assertIn('kmem free %s PASS' % case, r.stdout)

    def test_two_page_runs_are_kept(self):
        # #702 E-NMX-RUNCACHE: a flip's CRTC state (a 5560-byte kmemdup) reuses a kept run; the pristine pool makes
        # and frees one per flip (flip-cycle asserts each build's counts)
        with tempfile.TemporaryDirectory() as d:
            for edited, cases in ((True, ('flip-cycle', 'run-bound', 'run-placed', 'run-reuse')),
                                  (False, ('flip-cycle',))):
                exe = self.build(d, edited)
                for case in cases:
                    with self.subTest(case, edited=edited):
                        r = self.run_case(exe, case)
                        self.assertEqual(r.returncode, 0, r.stdout + r.stderr)
                        self.assertIn('kmem free %s PASS' % case, r.stdout)

    def test_pristine_frees_walk_past_the_record(self):
        with tempfile.TemporaryDirectory() as d:
            exe = self.build(d, False)
            for case in ('run-free', 'chunk-free'):
                with self.subTest(case):
                    self.assertEqual(self.run_case(exe, case).returncode, 0)
            for case in DEFECTS:
                with self.subTest(case):
                    self.assertNotEqual(self.run_case(exe, case).returncode, 0)


if __name__ == '__main__':
    unittest.main(verbosity=2)
