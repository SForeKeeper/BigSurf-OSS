"""Exercise xe's userptr pin and release on NullMoth with the actual shim sources. Run: python3 -I tools/tests/test_xe_userptr_pin.py

nmx_page.c's user-page pin section (with the fork edits applied), linux_page.c's get_user_pages_remote, the
override linux/mmu_notifier.h and override/xe/nmx_xe_hmm.c are compiled with the host doubles in
kexts/BigSurfXe/tests/userptr, and linked with nmx_mm.cpp's wiring compiled as C++ over an IOMemoryDescriptor
double. The pristine sources are the control: the record-failure unwind crashes, a VM closed with a job running
unwires its userptr pages at once (close-busy), also those of an unbind still queued at the close (close-unbound),
and a writable VMA over a range the process maps read-only is wired for reading and bound (read-only-mapping).
"""
import importlib.util
import os
import subprocess
import tempfile
import unittest
from pathlib import Path

ROOT = Path(__file__).resolve().parents[2]
KEXT = ROOT / 'kexts/BigSurfXe'
BASE = KEXT / 'tests/userptr'
PAGE_C = 'shim/nullmoth/bsdcompat/src/nmx_page.c'
HMM_C = 'shim/nullmoth/override/xe/nmx_xe_hmm.c'
MM_CPP = 'shim/nullmoth/xnu/nmx_mm.cpp'

spec = importlib.util.spec_from_file_location('fork_xe', ROOT / 'tools/fork-xe.py')
fx = importlib.util.module_from_spec(spec)
spec.loader.exec_module(fx)


def between(text, start, end):
    a = text.index(start)
    return text[a:text.index(end, a) + len(end)]


def edited_text(rel, edited):
    text = (KEXT / rel).read_text()
    if edited:
        for e in fx.load(KEXT / 'fork_edits.py'):
            if e.path == rel:
                text, _ = fx._apply_one(text, e)
    return text


def wire_source(edited):
    """nmx_mm.cpp from the user-wire record through nmx_xnu_user_unwire"""
    mm = edited_text(MM_CPP, edited)
    return '#include "iomd_double.hpp"\n' + between(mm, 'namespace {\n/* a wired user range',
                                                     'extern "C" void nmx_xnu_user_unwire(void *handle)\n{\n') + \
        between(mm, 'extern "C" void nmx_xnu_user_unwire(void *handle)\n{\n', '\n}\n')[len(
            'extern "C" void nmx_xnu_user_unwire(void *handle)\n{\n'):]


def sources(edited):
    page = edited_text(PAGE_C, edited)
    hmm = edited_text(HMM_C, edited)
    if edited:
        registry = between(page, 'enum backing_kind {', 'int nmx_page_init(void)\n')
        records = between(page, 'static void page_record_init(', '/* registers every page of a new backing;')
        pin_start = 'void vm_page_wire(vm_page_t m)\n'
        prelude = registry.removesuffix('int nmx_page_init(void)\n') + \
            records.removesuffix('/* registers every page of a new backing;')
    else:
        pin_start = 'struct user_pin {\n'
        prelude = ''
    pin = between(page, pin_start, 'void vm_page_unwire(vm_page_t m, uint8_t queue)\n{\n')
    pin += between(page[page.index(pin) + len(pin):], '', '\n}\n')
    lp = (KEXT / 'shim/nullmoth/override/src/linux_page.c').read_text()
    gup = between(lp, 'long\nget_user_pages_remote(', '\n}\n')
    return '\n'.join(['#include "%s"' % (KEXT / 'shim/nullmoth/override/include/linux/mmu_notifier.h'), prelude, pin, gup,
                      hmm])


class UserptrPin(unittest.TestCase):
    def build(self, d, edited):
        src = (BASE / 'UserptrPinTests.c').read_text().replace('// ACTUAL_SHIM_SOURCES', sources(edited))
        fixture = Path(d) / ('UserptrPin%s.c' % ('' if edited else 'Pristine'))
        fixture.write_text(src)
        wire = fixture.with_name(fixture.stem + 'Wire.cpp')
        wire.write_text(wire_source(edited))
        exe = fixture.with_suffix('')
        san = ['-g', '-fsanitize=address,undefined', '-fno-sanitize-recover=all', '-Wall', '-Werror',
               '-Wno-unused-function', '-Wno-unused-variable', '-I' + str(BASE / 'stubs'),
               '-I' + str(KEXT / 'shim/nullmoth/override/xe')]
        if edited:
            san.append('-DEDITED')
        subprocess.run(['clang', '-std=gnu11', *san, '-c', str(fixture), '-o', str(fixture.with_suffix('.o'))],
                       check=True)
        subprocess.run(['clang++', '-std=gnu++17', *san, '-c', str(wire), '-o', str(wire.with_suffix('.o'))],
                       check=True)
        subprocess.run(['clang++', '-fsanitize=address,undefined', str(fixture.with_suffix('.o')),
                        str(wire.with_suffix('.o')), '-o', str(exe)], check=True)
        return exe

    def run_case(self, exe, case):
        return subprocess.run([str(exe), case], capture_output=True, text=True,
                              env=dict(os.environ, ASAN_OPTIONS='detect_leaks=0'))

    def test_busdma_segment_ownership(self):
        with tempfile.TemporaryDirectory() as d:
            for edited in (False, True):
                src = edited_text('shim/nullmoth/bsdcompat/src/nmx_busdma.c', edited)
                sections = [src[src.index('struct bus_dma_tag {'):src.index('/* the root tag')],
                            src[src.index('int bus_dmamap_create('):src.index('/*\n * A kernel virtual buffer')],
                            between(src, 'void bus_dmamap_unload(', '\n}\n')]
                (Path(d) / 'busdma.inc').write_text('\n'.join(sections))
                exe = Path(d) / 'busdma'
                cmd = ['clang', '-std=c11', '-Wall', '-Werror', '-fsanitize=address,undefined',
                       '-I' + d, str(BASE / 'BusDmaHandles.c'), '-o', str(exe)]
                subprocess.run(cmd + (['-DEDITED'] if edited else []), check=True)
                subprocess.run([str(exe)], check=True)

    def test_bind_unbind_and_faults(self):
        with tempfile.TemporaryDirectory() as d:
            r = self.run_case(self.build(d, True), 'all')
            self.assertEqual(r.returncode, 0, r.stdout + r.stderr)
            self.assertIn('userptr pin all PASS', r.stdout)

    def test_pristine_record_failure_unwind_is_the_defect(self):
        with tempfile.TemporaryDirectory() as d:
            exe = self.build(d, False)
            for case in ('record-fault-alone', 'record-fault-shared', 'close-busy', 'close-unbound',
                         'read-only-mapping'):
                with self.subTest(case):
                    self.assertNotEqual(self.run_case(exe, case).returncode, 0)


if __name__ == '__main__':
    unittest.main(verbosity=2)
