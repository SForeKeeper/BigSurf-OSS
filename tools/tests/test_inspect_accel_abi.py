"""Tests for tools/inspect-accel-abi.py on the locked 25G241 KDK (python3 -I; offline, nothing loaded).

1. extract reproduces the facts of the ABI specification and the committed contract.
2. A probe kext (`BigSurfABIProbe : IOGraphicsAccelerator2`) passes audit. Its base header is
   generated here from the contract the way the predecessors wrote theirs (refs/wtlintelgfx
   re/IOGraphicsAccelerator2.h, read as data): only the slots IOGraphicsAccelerator2 adds after
   IOAccelerator's are declared, in slot order; inherited overrides are left to the loader's vtable
   patching. Built with MacKernelSDK headers and libkmod (build/typecover-deps).
3. Four injected faults each fail audit: an added virtual, a changed parameter type, a 3536-byte
   base, and an import no declared library exports (a call to a private family method).

Skips when the KDK, MacKernelSDK or Homebrew llvm 20 is absent.
"""
import importlib.util
import json
from pathlib import Path
import plistlib
import re
import shutil
import subprocess
import tempfile
import unittest

TOOLS = Path(__file__).resolve().parents[1]
ROOT = TOOLS.parent
spec = importlib.util.spec_from_file_location('inspect_accel_abi', TOOLS / 'inspect-accel-abi.py')
tool = importlib.util.module_from_spec(spec)
spec.loader.exec_module(tool)
macho = tool.macho

SDK = ROOT / 'build/typecover-deps/MacKernelSDK'
ABI_HEADER = ROOT / 'kexts/BigSurfAccel/abi'
HAVE_INPUTS = (tool.DEFAULT_KDK / tool.IMAGES['IOAcceleratorFamily2'][0]).is_file() and \
    (SDK / 'Library/x86_64/libkmod.a').is_file() and (macho.LLVM / 'llvm-objdump').is_file()

# PLAN §2.2: class: (size, words, pure, private)
FACTS = {
    'IOGraphicsAccelerator2': (3544, 351, 17, 3), 'IOAccelLegacyDisplayMachine': (504, 299, 2, 0),
    'IOAccelLegacyDisplayPipe': (896, 319, 0, 0), 'IOAccelLegacySurface': (5040, 335, 7, 2),
    'IOAccelEventMachineFast2': (3376, 96, 4, 1), 'IOAccelTask': (600, 52, 0, 0),
    'IOAccelMemoryMap': (280, 58, 3, 2), 'IOAccelResource2': (384, 80, 7, 6),
    'IOAccelSysMemory': (408, 67, 0, 3), 'IOAccelVidMemory': (272, 70, 3, 3),
    'IOAccelGLContext2': (4664, 374, 4, 11), 'IOAccel2DContext2': (4352, 369, 2, 11),
    'IOAccelCLContext2': (4328, 367, 0, 11), 'IOAccelVideoContext2': (4328, 367, 0, 11),
}
LIBRARIES = ['com.apple.iokit.IOAcceleratorFamily2', 'com.apple.iokit.IOGraphicsFamily',
             'com.apple.iokit.IOPCIFamily', 'com.apple.kpi.iokit', 'com.apple.kpi.libkern',
             'com.apple.kpi.mach', 'com.apple.kpi.unsupported']
KEYWORDS = {'const', 'volatile', 'unsigned', 'signed', 'char', 'short', 'int', 'long', 'bool', 'void',
            'float', 'double', 'wchar_t', '__int128'}


def generated_base(contract, cls, *, size=None, change=None, private_call=False):
    """A reconstructed `cls` header: new slots only, return type void (mangling has none).

    change=(old, new) rewrites one declaration's parameter text, the 'wrong signature' fault."""
    entry = contract['classes'][cls]
    parent = contract['classes'][entry['super']]
    first = 16 + 8 * (parent['words'] - 1)          # the parent's trailing null word
    declarations, names = [], set()
    for slot in entry['vtable']:
        if slot['offset'] < first or slot['kind'] == 'null':
            continue
        key = slot.get('pure_key') if slot['kind'] == 'pure' else slot['key']
        if key is None:
            raise ValueError(f'{cls}+{slot["offset"]}: unnamed pure slot')
        if change and key == change[0]:
            key = change[1]
        names.update(w for w in re.findall(r'[A-Za-z_]\w*', key[key.index('('):]) if w not in KEYWORDS)
        declarations.append(f'    virtual void {key}{" = 0" if slot["kind"] == "pure" else ""};')
    forward = ''.join(f'class {n};\n' for n in sorted(names))
    return (f'#pragma once\n#include <IOKit/graphics/IOAccelerator.h>\n{forward}'
            f'class {cls} : public {entry["super"]} {{\n    OSDeclareAbstractStructors({cls})\npublic:\n'
            + '\n'.join(declarations) + ('\n    void acceleratorLock();' if private_call else '') +
            f'\nprotected:\n    unsigned char bs_opaque[{size or entry["size"]} - sizeof({entry["super"]})];\n}};\n')


def probe_source(contract, cls, *, change=None, extra_virtual=False, private_call=False):
    """BigSurfABIProbe: every pure and every private new slot of cls overridden (the trampolines)."""
    entry = contract['classes'][cls]
    parent = contract['classes'][entry['super']]
    first = 16 + 8 * (parent['words'] - 1)
    overrides = [slot.get('pure_key') or slot['key'] for slot in entry['vtable']
                 if slot['offset'] >= first and slot['kind'] in ('pure', 'private')]
    if change:                           # the subclass is written against the (wrong) header
        overrides = [change[1] if key == change[0] else key for key in overrides]
    body = ''.join(f'    void {key} override {{}}\n' for key in overrides)
    if extra_virtual:
        body += '    virtual void bigsurfExtra();\n'
    call = ('extern "C" __attribute__((used)) void bigsurf_probe_call(BigSurfABIProbe *probe)\n'
            '{ probe->acceleratorLock(); }\n') if private_call else ''
    return f'''#include <mach/kmod.h>
#include "Base.h"
#include "AccelABI.h"
class BigSurfABIProbe : public {cls} {{
    OSDeclareDefaultStructors(BigSurfABIProbe)
public:
{body}    unsigned long long own;
}};
{call}OSDefineMetaClassAndStructors(BigSurfABIProbe, {cls})
{"void BigSurfABIProbe::bigsurfExtra() {}" if extra_virtual else ""}
BIGSURF_ACCEL_ABI(BigSurfABIProbe, {cls});
extern "C" {{
extern kern_return_t _start(kmod_info_t *, void *);
extern kern_return_t _stop(kmod_info_t *, void *);
#pragma GCC visibility push(default)
KMOD_EXPLICIT_DECL(org.bigsurf.ABIProbe, "1.0.0", _start, _stop)
#pragma GCC visibility pop
__attribute__((visibility("hidden"))) kmod_start_func_t *_realmain = nullptr;
__attribute__((visibility("hidden"))) kmod_stop_func_t *_antimain = nullptr;
__attribute__((visibility("hidden"))) int _kext_apple_cc = __APPLE_CC__;
}}
'''


def build_probe(directory, contract, cls='IOGraphicsAccelerator2', *, size=None, change=None,
                extra_virtual=False, private_call=False):
    directory = Path(directory)
    directory.mkdir(parents=True)
    (directory / 'Base.h').write_text(generated_base(contract, cls, size=size, change=change,
                                                     private_call=private_call))
    (directory / 'Probe.cpp').write_text(probe_source(contract, cls, change=change, extra_virtual=extra_virtual,
                                                      private_call=private_call))
    flags = ['-target', 'x86_64-apple-macos11.0', '-std=gnu++17', '-fno-rtti', '-mkernel', '-fapple-kext',
             '-mno-red-zone', '-mcmodel=kernel', '-mno-sse', '-mno-sse2', '-mno-mmx', '-msoft-float',
             '-O2', '-fvisibility=hidden', '-fno-common', '-fno-exceptions', '-fno-builtin',
             '-fno-asynchronous-unwind-tables', '-fno-stack-protector', '-nostdlib', '-nostdinc',
             '-Wno-deprecated-declarations', '-Wno-overloaded-virtual', '-Wno-mismatched-tags',
             '-Wno-inconsistent-missing-override', '-Wno-stdlibcxx-not-found',
             '-DKERNEL', '-D_KERNEL', '-I', SDK / 'Headers', '-I', ABI_HEADER, '-I', directory]
    obj = directory / 'Probe.o'
    macho.run(['xcrun', 'clang++', *flags, '-c', directory / 'Probe.cpp', '-o', obj])
    bundle = directory / 'BigSurfABIProbe.kext'
    (bundle / 'Contents/MacOS').mkdir(parents=True)
    binary = bundle / 'Contents/MacOS/BigSurfABIProbe'
    macho.run(['xcrun', 'clang++', '-target', 'x86_64-apple-macos11.0', '-nostdlib', '-Wl,-kext', '-Wl,-static',
               '-Wl,-undefined,dynamic_lookup', obj, SDK / 'Library/x86_64/libkmod.a', '-o', binary])
    (bundle / 'Contents/Info.plist').write_bytes(plistlib.dumps({
        'CFBundleExecutable': 'BigSurfABIProbe', 'CFBundleIdentifier': 'org.bigsurf.ABIProbe',
        'CFBundlePackageType': 'KEXT', 'CFBundleVersion': '1.0.0',
        'OSBundleLibraries': {name: '1.0' for name in LIBRARIES}}))
    return bundle


@unittest.skipUnless(HAVE_INPUTS, '25G241 KDK, MacKernelSDK or Homebrew llvm@20 missing')
class InspectAccelABITest(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        cls.work = Path(tempfile.mkdtemp(prefix='accel-abi-'))
        cls.contract_path = cls.work / 'contract.json'
        cls.contract = tool.extract(tool.DEFAULT_KDK, cls.contract_path)

    @classmethod
    def tearDownClass(cls):
        shutil.rmtree(cls.work, ignore_errors=True)

    def audit(self, name, **faults):
        bundle = self.work / name / 'BigSurfABIProbe.kext'
        if not bundle.is_dir():
            build_probe(self.work / name, self.contract, **faults)
        return tool.audit(bundle, self.contract_path)

    # ------------------------------------------------------------ extract
    def test_extract_reproduces_plan_facts(self):
        classes = self.contract['classes']
        for cls, (size, words, pure, private) in FACTS.items():
            with self.subTest(cls=cls):
                entry = classes[cls]
                self.assertEqual((entry['size'], entry['words'], entry['counts']['pure'],
                                  entry['counts']['private']), (size, words, pure, private))
                self.assertEqual(entry['vtable'][-1], {'offset': 16 + 8 * (words - 1), 'symbol': None,
                                                       'kind': 'null'})
                self.assertEqual([s['offset'] for s in entry['vtable']], list(range(16, 16 + 8 * words, 8)))
        self.assertEqual(classes['IOGraphicsAccelerator2']['super'], 'IOAccelerator')   # via a GOT slot
        self.assertEqual(classes['IOAccelerator']['image'], 'IOGraphicsFamily')
        self.assertEqual(classes['AppleGraphicsDeviceControl']['super'], 'IOService')
        self.assertIn('IOFramebuffer', classes)

    def test_extract_slot_conventions(self):
        slots = {s['offset']: s for s in self.contract['classes']['IOGraphicsAccelerator2']['vtable']}
        # tahoe_fwd.h's 2160 for tmpTotalVRAM is a byte offset into __ZTV22IOGraphicsAccelerator2.
        self.assertEqual((slots[2160]['kind'], slots[2160]['key']), ('private', 'tmpTotalVRAM()'))
        self.assertEqual(slots[2168]['key'], 'totalTextureMemory()')
        pures = [s for s in slots.values() if s['kind'] == 'pure']
        self.assertTrue(all(s['pure_symbol'].startswith('__ZN16IntelAccelerator') for s in pures))
        self.assertIn('newGLContext()', {s['pure_key'] for s in pures})
        self.assertEqual(slots[16]['key'], '~D1')

    def test_extract_libraries_and_determinism(self):
        libraries = self.contract['libraries']
        self.assertIn('__ZN22IOGraphicsAccelerator25startEP9IOService',
                      libraries['com.apple.iokit.IOAcceleratorFamily2']['exports'])
        self.assertNotIn('__ZN22IOGraphicsAccelerator212tmpTotalVRAMEv',
                         libraries['com.apple.iokit.IOAcceleratorFamily2']['exports'])
        self.assertIn('___cxa_pure_virtual', libraries['com.apple.kpi.libkern']['exports'])
        self.assertIn('com.apple.AppleGraphicsDeviceControl', libraries)
        committed = tool.DEFAULT_CONTRACT
        if committed.is_file():
            self.assertEqual(committed.read_text(), self.contract_path.read_text())

    # ------------------------------------------------------------ audit
    def test_probe_passes(self):
        report = self.audit('good')
        self.assertTrue(report['pass'], report['problems'])
        probe = report['classes']['BigSurfABIProbe']
        self.assertEqual((probe['base'], probe['base_size'], probe['words']), ('IOGraphicsAccelerator2', 3544, 351))
        # 17 pures + tmpTotalVRAM/totalTextureMemory + getMetaClass and the D1/D0 destructors.
        self.assertEqual(probe['overridden'], 22)
        # The 14 IOService/OSObject overrides of IOGraphicsAccelerator2 (getWorkLoop, private, among them)
        # stay IOService symbols in the probe and are patched by the loader.
        self.assertEqual((probe['patched'], probe['inherited']), (14, 314))
        self.assertEqual(report['unresolved'], [])

    def test_fault_added_virtual(self):
        report = self.audit('extra', extra_virtual=True)
        self.assertFalse(report['pass'])
        self.assertTrue(any('new virtual' in p for p in report['problems']), report['problems'])

    def test_fault_changed_parameter_type(self):
        report = self.audit('signature', change=('configureDevice(IOPCIDevice*)', 'configureDevice(IOService*)'))
        self.assertFalse(report['pass'])
        self.assertTrue(any('overrides configureDevice(IOPCIDevice*) with configureDevice(IOService*)' in p
                            for p in report['problems']), report['problems'])

    def test_fault_base_size(self):
        report = self.audit('size', size=3536)
        self.assertFalse(report['pass'])
        self.assertTrue(any('sizeof(IOGraphicsAccelerator2) is 3536' in p for p in report['problems']),
                        report['problems'])

    def test_fault_unexported_import(self):
        # A qualified virtual call goes through the base vtable under -fapple-kext; a non-virtual
        # family helper is a direct import, and acceleratorLock() is not exported on 25G241.
        report = self.audit('import', private_call=True)
        self.assertFalse(report['pass'])
        self.assertEqual(report['unresolved'], ['__ZN22IOGraphicsAccelerator215acceleratorLockEv'])

    def test_allow_file(self):
        allow = self.work / 'allow.json'
        allow.write_text(json.dumps({'trampolines': {'BigSurfABIProbe': {'2160': '__ZN15BigSurfABIProbe12tmpTotalVRAMEv'}},
                                     'new_virtuals': {'BigSurfABIProbe': ['__ZN15BigSurfABIProbe12bigsurfExtraEv']}}))
        self.audit('extra', extra_virtual=True)
        report = tool.audit(self.work / 'extra/BigSurfABIProbe.kext', self.contract_path, allow)
        self.assertTrue(report['pass'], report['problems'])
        self.assertEqual(report['classes']['BigSurfABIProbe']['trampoline'], 1)
        allow.write_text(json.dumps({'trampolines': {'BigSurfABIProbe': {'2184': '__ZN15BigSurfABIProbe14getStampMemoryEPj'}}}))
        report = tool.audit(self.work / 'extra/BigSurfABIProbe.kext', self.contract_path, allow)
        self.assertIn('BigSurfABIProbe: listed trampoline at +2184 is not on a private IOGraphicsAccelerator2 slot',
                      report['problems'])

    def test_cli_exit_status(self):
        good = self.work / 'good' / 'BigSurfABIProbe.kext'
        self.audit('good')
        argv = ['python3', '-I', TOOLS / 'inspect-accel-abi.py', 'audit', good, '--contract', self.contract_path]
        self.assertEqual(subprocess.run([str(a) for a in argv], capture_output=True).returncode, 0)
        bad = build_probe(self.work / 'cli-size', self.contract, size=3536)
        argv[4] = bad
        result = subprocess.run([str(a) for a in argv], capture_output=True, text=True)
        self.assertEqual(result.returncode, 1)
        self.assertIn('MISMATCH', result.stderr)
        self.assertFalse(json.loads(result.stdout)['pass'])


if __name__ == '__main__':
    unittest.main()
