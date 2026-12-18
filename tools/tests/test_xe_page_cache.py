"""#416 E-NMX-PAGECACHE: one-page mallocs reuse freed blocks instead of a kernel_map allocation per pair.
Run: python3 -I tools/tests/test_xe_page_cache.py

nmx_malloc.c (malloc through malloc_aligned and nmx_malloc_fini, with the fork edits applied) is compiled with the
xnu doubles in kexts/BigSurfXe/tests/kmem/PageCacheTests.c, which count IOMallocAligned (kernel_memory_allocate for a
page) and IOFreeAligned (kmem_free). The pristine source is the control: one kernel_map allocation per pair.
"""
import importlib.util
import os
import subprocess
import tempfile
import unittest
from pathlib import Path

ROOT = Path(__file__).resolve().parents[2]
KEXT = ROOT / 'kexts/BigSurfXe'
MALLOC_C = 'shim/nullmoth/bsdcompat/src/nmx_malloc.c'
SECTIONS = (('#define NMX_MAGIC', 'char *strdup_flags('), ('void nmx_malloc_fini(void)', None))

spec = importlib.util.spec_from_file_location('fork_xe', ROOT / 'tools/fork-xe.py')
fx = importlib.util.module_from_spec(spec)
spec.loader.exec_module(fx)


def sources(edited):
    text = (KEXT / MALLOC_C).read_text()
    if edited:
        for e in fx.load(KEXT / 'fork_edits.py'):
            if e.path == MALLOC_C:
                text, _ = fx._apply_one(text, e)
    out = []
    for a, b in SECTIONS:
        i = text.index(a)
        out.append(text[i:text.index(b, i)] if b else text[i:])
    return '\n'.join(out)


def pairs(line):
    return dict(t.split('=', 1) for t in line.split()[2:])


class PageCache(unittest.TestCase):
    runs = {}

    @classmethod
    def setUpClass(cls):
        with tempfile.TemporaryDirectory() as d:
            for edited in (True, False):
                src = (KEXT / 'tests/kmem/PageCacheTests.c').read_text()
                assert '// ACTUAL_SHIM_SOURCES' in src
                path = Path(d) / ('pc%d.c' % edited)
                path.write_text(src.replace('// ACTUAL_SHIM_SOURCES', sources(edited)))
                exe = path.with_suffix('')
                r = subprocess.run(['xcrun', 'clang', '-std=gnu11', '-g', '-Wall', '-Werror', '-Wno-unused-function',
                                    '-fsanitize=address,undefined', '-fno-sanitize-recover=all', str(path), '-o',
                                    str(exe)], capture_output=True, text=True)
                if r.returncode:
                    raise AssertionError(r.stderr[-4000:])
                for case in ('exec-pair', 'bound', 'sizes', 'fini'):
                    p = subprocess.run([str(exe), case], capture_output=True, text=True, timeout=60,
                                       env=dict(os.environ, ASAN_OPTIONS='detect_leaks=0'))
                    lines = {l.split()[1]: pairs(l) for l in p.stdout.split('\n') if l.startswith('page-cache ')}
                    cls.runs[(edited, case)] = (p.returncode, lines, p.stderr[-2000:])

    def get(self, edited, case):
        rc, lines, err = self.runs[(edited, case)]
        self.assertEqual(rc, 0, err)
        return lines

    def test_exec_pair_takes_one_page_from_kernel_map(self):
        self.assertEqual(self.get(True, 'exec-pair')['exec-pair']['aligned'], '1')
        self.assertEqual(self.get(False, 'exec-pair')['exec-pair']['aligned'], '1000')

    def test_cache_is_bounded(self):
        e = self.get(True, 'bound')
        self.assertEqual(e['bound-freed']['freed'], '36')      # 100 freed, 64 kept
        self.assertEqual(e['bound']['aligned'], '136')         # second round: 64 reused, 36 new
        p = self.get(False, 'bound')
        self.assertEqual(p['bound-freed']['freed'], '100')
        self.assertEqual(p['bound']['aligned'], '200')

    def test_sizes_alignment_zero_and_accounting(self):
        for edited in (True, False):
            self.assertEqual(self.get(edited, 'sizes')['sizes']['inuse'], '0')
        self.assertEqual(self.get(True, 'sizes')['sizes']['aligned'], '7')   # 1 page once, 2 pages each of 6
        self.assertEqual(self.get(False, 'sizes')['sizes']['aligned'], '12')

    def test_fini_returns_cached_blocks(self):
        f = self.get(True, 'fini')['fini']
        self.assertEqual(f['aligned'], '8')
        self.assertEqual(f['freed'], '8')
        self.assertEqual(f['irq-off'], '0')


if __name__ == '__main__':
    unittest.main(verbosity=2)
