"""D3.3 tests: tools/build-accel.py builds the headless BigSurfAccel.kext (python3 -I, offline).

1. The build passes: every verdict, a zero-problem `inspect-accel-abi.py audit` (no note, 64 listed
   trampolines, all 17 classes), x86_64 only, the bundle inert without bigsurfxe-claimed, no Metal plugin key.
2. Injected faults each fail the build, on a copy of kexts/BigSurfAccel:
   - a wrong parameter type in one override, declared consistently in the vendored base headers, our
     members and our definition (so it compiles): the audit refuses it (BigSurfDisplayMachine::start at +2152);
   - a wrong return type in one override: the compiler refuses it against the vendored declaration;
   - a personality without the bigsurfxe-claimed property match: the plist step refuses it.
Nothing is loaded, signed or installed.
"""
import importlib.util
import json
from pathlib import Path
import plistlib
import shutil
import tempfile
import unittest

TOOLS = Path(__file__).resolve().parents[1]
ROOT = TOOLS.parent
SOURCE = ROOT / 'kexts/BigSurfAccel'
spec = importlib.util.spec_from_file_location('build_accel', TOOLS / 'build-accel.py')
build = importlib.util.module_from_spec(spec)
spec.loader.exec_module(build)
HAVE_INPUTS = (build.DEFAULT_DEPS / 'MacKernelSDK/Library/x86_64/libkmod.a').is_file() and \
    build.DEFAULT_KDK.is_dir() and (build.ABI.macho.LLVM / 'llvm-objdump').is_file()


def run_build(output, source=SOURCE):
    status = build.main(['--output', str(output), '--source', str(source)])
    work = output if status == 0 else output.with_name(output.name + '.work')
    return status, json.loads((work / 'build.json').read_text()), work


@unittest.skipUnless(HAVE_INPUTS, 'MacKernelSDK, 25G241 KDK or Homebrew llvm@20 missing')
class BuildAccelTest(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        cls.tmp = Path(tempfile.mkdtemp(prefix='build-accel-'))
        cls.status, cls.report, cls.out = run_build(cls.tmp / 'good')

    @classmethod
    def tearDownClass(cls):
        shutil.rmtree(cls.tmp, ignore_errors=True)

    def verdicts(self, report):
        return {v['check']: v for v in report['verdicts']}

    def mutated(self, name, edits):
        # Keep the kexts/ layout: src/Presentation.cpp includes ../../BigSurfPower/Link.hpp.
        copy = self.tmp / f'src-{name}' / SOURCE.name
        shutil.copytree(SOURCE, copy)
        shutil.copytree(ROOT / 'kexts/BigSurfPower', copy.parent / 'BigSurfPower')
        for relative, old, new in edits:
            path = copy / relative
            text = path.read_text()
            self.assertEqual(text.count(old), 1, (relative, old))
            path.write_text(text.replace(old, new))
        return run_build(self.tmp / f'out-{name}', copy)

    def test_build_passes(self):
        self.assertEqual(self.status, 0, self.report['verdicts'])
        self.assertTrue(self.report['pass'])
        checks = self.verdicts(self.report)
        self.assertEqual(list(checks), ['inputs', 'plist', 'headless', 'compile', 'link', 'arch', 'audit', 'kmutil'])
        self.assertTrue(all(v['pass'] for v in checks.values()))

    def test_audit_zero_problems(self):
        audit = json.loads((self.out / 'audit.json').read_text())
        self.assertTrue(audit['pass'])
        self.assertEqual(audit['problems'], [])
        self.assertEqual(audit['unresolved'], [])
        self.assertEqual(sorted(audit['classes']), sorted(build.ABI.OURS))
        table = json.loads((SOURCE / 'generated/trampolines-25G241.json').read_text())['trampolines']
        self.assertEqual(len(table), 64)
        self.assertEqual(sum(c['trampoline'] for c in audit['classes'].values()), 64)
        for cls, result in audit['classes'].items():
            with self.subTest(cls=cls):
                self.assertEqual(result['notes'], [])
                self.assertEqual(result['base'], build.ABI.OURS[cls])
        allow = json.loads((self.out / 'allow-25G241.json').read_text())['trampolines']
        self.assertNotIn('472', allow.get('BigSurfResource', {}))   # pageoff(..., ull) is ours now
        self.assertEqual(allow['BigSurfAccel'], {'2160': '__ZN12BigSurfAccel12tmpTotalVRAMEv',
                                                 '2168': '__ZN12BigSurfAccel18totalTextureMemoryEv'})

    def test_bundle_is_inert_and_headless(self):
        info = plistlib.loads((self.out / 'BigSurfAccel.kext/Contents/Info.plist').read_bytes())
        self.assertEqual(info['CFBundleIdentifier'], 'org.bigsurf.Accel')
        self.assertNotIn('MetalPlugin', json.dumps(info))
        personalities = info['IOKitPersonalities']
        self.assertEqual(personalities['BigSurfAccel']['IOPropertyMatch'], {'bigsurfxe-claimed': True})
        self.assertEqual(personalities['BigSurfAccel']['IOProviderClass'], 'BigSurfXeDrmNub')
        self.assertEqual(personalities['BigSurfAGDC']['IOProviderClass'], 'BigSurfAccel')

    def test_fault_parameter_type_fails_audit(self):
        # A pure slot's declaration is generated from the contract, so the compiler would catch it; an
        # override of an exported base method is declared by the vendored header and by us only.
        wrong = 'IOGraphicsAccelerator2 *'
        status, report, _ = self.mutated('param', [
            ('vendor/wtl/iofam/IOAccelDisplayMachine.h', 'virtual bool start(IOPCIDevice *);',
             f'virtual bool start({wrong});'),
            ('vendor/wtl/iofam/IOAccelLegacyDisplayMachine.h', 'virtual bool start(IOPCIDevice *) APPLE_KEXT_OVERRIDE;',
             f'virtual bool start({wrong}) APPLE_KEXT_OVERRIDE;'),
            ('BigSurfAccelMembers.hpp', 'bool start(IOPCIDevice *provider) override;', f'bool start({wrong}provider) override;'),
            ('src/Machines.cpp', 'bool BigSurfDisplayMachine::start(IOPCIDevice *)', f'bool BigSurfDisplayMachine::start({wrong})')])
        self.assertEqual(status, 1)
        checks = self.verdicts(report)
        self.assertTrue(checks['compile']['pass'])
        self.assertFalse(checks['audit']['pass'])
        self.assertIn('+2152: overrides start(IOPCIDevice*) with start(IOGraphicsAccelerator2*)',
                      json.dumps(checks['audit']['details']))

    def test_fault_return_type_fails_compile(self):
        status, report, _ = self.mutated('return', [
            ('src/Memory.cpp', 'bool BigSurfMemoryMap::releaseFromGPUPageTable() { return true; }',
             'void BigSurfMemoryMap::releaseFromGPUPageTable() {}')])
        self.assertEqual(status, 1)
        checks = self.verdicts(report)
        self.assertFalse(checks['compile']['pass'])
        self.assertIn('releaseFromGPUPageTable', json.dumps(checks['compile']['details']))
        self.assertNotIn('audit', checks)

    def test_fault_unclaimed_personality_fails_plist(self):
        source = self.tmp / 'plist-src'
        shutil.copytree(SOURCE, source)
        info = plistlib.loads((source / 'Info.plist').read_bytes())
        del info['IOKitPersonalities']['BigSurfAccel']['IOPropertyMatch']
        (source / 'Info.plist').write_bytes(plistlib.dumps(info))
        status, report, _ = run_build(self.tmp / 'out-plist', source)
        self.assertEqual(status, 1)
        self.assertFalse(self.verdicts(report)['plist']['pass'])


if __name__ == '__main__':
    unittest.main()
