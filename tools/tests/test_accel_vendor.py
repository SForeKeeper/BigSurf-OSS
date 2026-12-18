"""D3.2 tests: vendored WTL headers + BigSurfAccel classes against the 25G241 contract (python3 -I, offline).

1. kexts/BigSurfAccel/BigSurfAccelClasses.hpp compiles -fsyntax-only (MacKernelSDK + vendor/wtl).
2. The generated trampoline table equals the narrowed private-slot list, computed here independently
   from the contract and the library exports, and (when build/src-cache holds WTL ff64f83) equals WTL
   tahoe_fwd.h's private-slot forwarders (IOAccelResource2::pageoff(..., unsigned long long) is in
   neither: WTL's NVResource and, since D3.3, BigSurfResource implement it). tahoe_fwd.h is parsed as
   text, never built.
3. A probe kext defining all 17 classes (trampolines generated, pure slots stubbed) passes
   `inspect-accel-abi.py audit` with no problem and no note.
4. generated/ and the contract are what the tool produces now.
"""
import importlib.util
import json
from pathlib import Path
import plistlib
import re
import shutil
import tempfile
import unittest

TOOLS = Path(__file__).resolve().parents[1]
ROOT = TOOLS.parent
spec = importlib.util.spec_from_file_location('inspect_accel_abi', TOOLS / 'inspect-accel-abi.py')
tool = importlib.util.module_from_spec(spec)
spec.loader.exec_module(tool)
macho = tool.macho

ACCEL = ROOT / 'kexts/BigSurfAccel'
VENDOR = ACCEL / 'vendor/wtl'
SDK = ROOT / 'build/typecover-deps/MacKernelSDK'
WTL_FWD = ROOT / 'build/src-cache/wtlintelgfx/kexts/XeGfxAccel/accel/tahoe_fwd.h'
HAVE_INPUTS = tool.DEFAULT_CONTRACT.is_file() and (SDK / 'Library/x86_64/libkmod.a').is_file() and \
    (macho.LLVM / 'llvm-objdump').is_file()
FLAGS = ['-target', 'x86_64-apple-macos11.0', '-std=gnu++17', '-fno-rtti', '-mkernel', '-fapple-kext',
         '-mno-red-zone', '-mcmodel=kernel', '-mno-sse', '-mno-sse2', '-mno-mmx', '-msoft-float', '-O2',
         '-fvisibility=hidden', '-fno-common', '-fno-exceptions', '-fno-builtin',
         '-fno-asynchronous-unwind-tables', '-fno-stack-protector', '-nostdlib', '-nostdinc', '-Wall',
         '-Wno-deprecated-declarations', '-Wno-stdlibcxx-not-found', '-Wno-overloaded-virtual',
         '-Wno-inconsistent-missing-override', '-DKERNEL', '-D_KERNEL', '-I', SDK / 'Headers',
         '-I', VENDOR / 'iofam', '-I', VENDOR / 're', '-I', VENDOR / 'agdc', '-I', ACCEL / 'generated',
         '-I', ACCEL / 'abi', '-I', ACCEL]
LIBRARIES = ['com.apple.AppleGraphicsDeviceControl', 'com.apple.iokit.IOAcceleratorFamily2',
             'com.apple.iokit.IOGraphicsFamily', 'com.apple.iokit.IOPCIFamily', 'com.apple.iokit.IOSurface',
             'com.apple.kpi.iokit', 'com.apple.kpi.libkern', 'com.apple.kpi.mach', 'com.apple.kpi.unsupported']


def probe_source(contract):
    stubs = []
    for ours, base in tool.OURS.items():
        for slot in contract['classes'][base]['vtable']:
            if slot['kind'] == 'pure':
                stubs.append(tool.declaration(base, slot['pure_key'], ours, '{ __builtin_trap(); }'))
            elif slot['kind'] == 'private' and (ours, slot['key']) in tool.IMPLEMENTED:
                stubs.append(tool.declaration(base, slot['key'], ours, '{ __builtin_trap(); }'))
    return '\n'.join([
        '#include <mach/kmod.h>', '#include "BigSurfAccelClasses.hpp"',
        '#define BS_DEFINE(Class, Base) OSDefineMetaClassAndStructors(Class, Base) BIGSURF_ACCEL_ABI(Class, Base);',
        'BIGSURF_ACCEL_CLASSES(BS_DEFINE)', 'BIGSURF_TAHOE_FWD_DEFS',
        '// Probe only: every pure slot and every IMPLEMENTED private slot traps.', *stubs,
        'extern "C" {', 'extern kern_return_t _start(kmod_info_t *, void *);',
        'extern kern_return_t _stop(kmod_info_t *, void *);', '#pragma GCC visibility push(default)',
        'KMOD_EXPLICIT_DECL(org.bigsurf.AccelProbe, "1.0.0", _start, _stop)', '#pragma GCC visibility pop',
        '__attribute__((visibility("hidden"))) kmod_start_func_t *_realmain = nullptr;',
        '__attribute__((visibility("hidden"))) kmod_stop_func_t *_antimain = nullptr;',
        '__attribute__((visibility("hidden"))) int _kext_apple_cc = __APPLE_CC__;', '}', ''])


def build_probe(directory, contract):
    directory = Path(directory)
    directory.mkdir(parents=True, exist_ok=True)
    source, obj = directory / 'AccelProbe.cpp', directory / 'AccelProbe.o'
    source.write_text(probe_source(contract))
    macho.run(['xcrun', 'clang++', *FLAGS, '-c', source, '-o', obj])
    bundle = directory / 'BigSurfAccelProbe.kext'
    (bundle / 'Contents/MacOS').mkdir(parents=True, exist_ok=True)
    macho.run(['xcrun', 'clang++', '-target', 'x86_64-apple-macos11.0', '-nostdlib', '-Wl,-kext', '-Wl,-static',
               '-Wl,-undefined,dynamic_lookup', obj, SDK / 'Library/x86_64/libkmod.a', '-o',
               bundle / 'Contents/MacOS/BigSurfAccelProbe'])
    (bundle / 'Contents/Info.plist').write_bytes(plistlib.dumps({
        'CFBundleExecutable': 'BigSurfAccelProbe', 'CFBundleIdentifier': 'org.bigsurf.AccelProbe',
        'CFBundlePackageType': 'KEXT', 'CFBundleVersion': '1.0.0',
        'OSBundleLibraries': {name: '1.0' for name in LIBRARIES}}))
    return bundle


def oracle(contract):
    """Private slots minus those an exported ancestor method (same name and parameters) covers and
    those our class implements (tool.IMPLEMENTED)."""
    exported = set()
    names = macho.demangle({s for lib in contract['libraries'].values() for s in lib['exports']
                            if s.startswith('__ZN')})
    for text in names.values():
        match = re.fullmatch(r'(\w+)::(\w+)(\(.*)', text)
        if match:
            exported.add((match[1], match[2] + match[3]))
    rows = []
    for ours, base in tool.OURS.items():
        chain, up = [], contract['classes'][base]['super']
        while up in contract['classes']:
            chain.append(up)
            up = contract['classes'][up]['super']
        chain += {'OSObject': ['OSObject'], 'IOService': ['IOService', 'IORegistryEntry', 'OSObject'],
                  'IOUserClient': ['IOUserClient', 'IOService', 'IORegistryEntry', 'OSObject']}[up]
        for slot in contract['classes'][base]['vtable']:
            if slot['kind'] == 'private' and not any((a, slot['key']) in exported for a in chain) \
                    and (ours, slot['key']) not in tool.IMPLEMENTED:
                rows.append((ours, base, slot['offset'], slot['key']))
    return rows


@unittest.skipUnless(HAVE_INPUTS, 'contract, MacKernelSDK or Homebrew llvm@20 missing')
class AccelVendorTest(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        cls.work = Path(tempfile.mkdtemp(prefix='accel-vendor-'))
        cls.contract = json.loads(tool.DEFAULT_CONTRACT.read_text())
        cls.table = json.loads((ACCEL / 'generated/trampolines-25G241.json').read_text())['trampolines']

    @classmethod
    def tearDownClass(cls):
        shutil.rmtree(cls.work, ignore_errors=True)

    def test_syntax_only(self):
        source = self.work / 'syntax.cpp'
        source.write_text('#include "BigSurfAccelClasses.hpp"\n')
        macho.run(['xcrun', 'clang++', *FLAGS, '-Werror', '-fsyntax-only', source])

    def test_trampoline_table_is_narrowed_private_list(self):
        rows = [(r['class'], r['base'], r['offset'], r['key']) for r in self.table]
        self.assertEqual(rows, oracle(self.contract))
        private = sum(self.contract['classes'][b]['counts']['private'] for b in tool.OURS.values())
        left_out = {(b, s['key']) for b in tool.OURS.values() for s in self.contract['classes'][b]['vtable']
                    if s['kind'] == 'private'} - {(r[1], r[3]) for r in rows}
        self.assertEqual((private, len(rows)), (67, 64))
        self.assertEqual(left_out, {('IOGraphicsAccelerator2', 'getWorkLoop() const'),
                                    ('IOAccelResource2', 'getRetainCount() const'),
                                    ('IOAccelResource2', 'pageoff(IOAccelEvent*, bool, bool*, unsigned long long)')})

    @unittest.skipUnless(WTL_FWD.is_file(), 'WTL ff64f83 not in build/src-cache')
    def test_trampoline_table_against_wtl(self):
        text = WTL_FWD.read_text()
        theirs = set()
        for base, offset in re.findall(r'__ZTV\d+(\w+)@GOTPCREL\(%rip\), %r11\\n\\tjmpq \*(\d+)\(%r11\)', text):
            slot = next(s for s in self.contract['classes'][base]['vtable'] if s['offset'] == int(offset))
            if slot['kind'] == 'private':           # the other 7 were retyped exports: enums now
                theirs.add((base, int(offset)))
        # #1050: WTL has no direct IOAccelSubmitter2 subclass; the DRM client's three forwarders are ours alone.
        ours = {(r['base'], r['offset']) for r in self.table if r['class'] != 'IOAccelBigSurfDRMClient'}
        self.assertEqual(ours - theirs, set())
        self.assertEqual(theirs - ours, set())

    def test_probe_passes_audit(self):
        bundle = build_probe(self.work / 'probe', self.contract)
        report = tool.audit(bundle, tool.DEFAULT_CONTRACT)
        self.assertTrue(report['pass'], report['problems'])
        self.assertEqual(sorted(report['classes']), sorted(tool.OURS))
        for cls, result in report['classes'].items():
            with self.subTest(cls=cls):
                self.assertEqual(result['notes'], [])
                self.assertEqual(result['base'], tool.OURS[cls])
                self.assertEqual(result['base_size'], self.contract['classes'][tool.OURS[cls]]['size'])
        self.assertEqual(report['unresolved'], [])

    def test_generated_files_current(self):
        out = self.work / 'generated'
        tool.generate(tool.DEFAULT_CONTRACT, out)
        for name in ('BaseOverrides.hpp', 'trampolines-25G241.json'):
            self.assertEqual((out / name).read_text(), (ACCEL / 'generated' / name).read_text(), name)


if __name__ == '__main__':
    unittest.main()
