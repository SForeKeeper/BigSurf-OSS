"""tools/kext_vtable_alias.py on a fixture kext built with the Type Cover kit's flags (python3 -I).

The fixture holds one IOHIDDevice subclass and one IOService subclass. Against MacKernelSDK's
IOHIDDevice.h the HID class's vtable names IOService::willTerminate, didTerminate, configureReport
and updateReport, which OpenCore repoints for the IOService class too (#288): the guard must name
all four and the IOService class. Against drivers/LPSS/build/hid_sdk.py's overlay it must pass, with
the HID class's slots naming IOHIDDevice's own methods. Needs Xcode, the KDK and
build/typecover-deps (skipped without them).
"""
import os
from pathlib import Path
import plistlib
import runpy
import subprocess
import tempfile
import unittest

ROOT = Path(__file__).resolve().parents[2]
GUARD = runpy.run_path(str(ROOT / 'tools/kext_vtable_alias.py'))
HID_SDK = runpy.run_path(str(ROOT / 'drivers/LPSS/build/hid_sdk.py'))
SDK = ROOT / 'build/typecover-deps/MacKernelSDK'
KDK = GUARD['DEFAULT_KDK']
DEVELOPER_DIR = os.environ.get('DEVELOPER_DIR', '/Applications/Xcode.app/Contents/Developer')

SOURCE = r'''
#include <IOKit/IOService.h>
#include <IOKit/hid/IOHIDDevice.h>

class FixtureHID : public IOHIDDevice {
    OSDeclareDefaultStructors(FixtureHID);
public:
    IOReturn newReportDescriptor(IOMemoryDescriptor **descriptor) const override;
};
OSDefineMetaClassAndStructors(FixtureHID, IOHIDDevice);
IOReturn FixtureHID::newReportDescriptor(IOMemoryDescriptor **descriptor) const { return kIOReturnUnsupported; }

class FixtureService : public IOService {
    OSDeclareDefaultStructors(FixtureService);
public:
    bool start(IOService *provider) override;
};
OSDefineMetaClassAndStructors(FixtureService, IOService);
bool FixtureService::start(IOService *provider) { return IOService::start(provider); }
'''

FOUR = {
    '__ZN9IOService13willTerminateEPS_j',
    '__ZN9IOService12didTerminateEPS_jPb',
    '__ZN9IOService15configureReportEP19IOReportChannelListjPvS2_',
    '__ZN9IOService12updateReportEP19IOReportChannelListjPvS2_',
}


def build(work, overlay):
    """Compile and link the fixture as tools/build-typecover.py does; return the .kext."""
    env = dict(os.environ, DEVELOPER_DIR=DEVELOPER_DIR)
    sdk = subprocess.check_output(['/usr/bin/xcrun', '--sdk', 'macosx', '--show-sdk-path'], env=env, text=True).strip()
    source = work / 'Fixture.cpp'
    source.write_text(SOURCE)
    obj = work / 'Fixture.o'
    flags = ['/usr/bin/xcrun', 'clang++', '-target', 'x86_64-apple-macos11.0', '-isysroot', sdk,
             '-std=gnu++14', '-fno-rtti', '-mkernel', '-fapple-kext', '-mno-red-zone', '-mcmodel=kernel',
             '-mno-sse', '-mno-sse2', '-mno-mmx', '-msoft-float', '-fno-vectorize', '-fno-slp-vectorize',
             '-O2', '-fvisibility=hidden', '-fno-common', '-fno-exceptions', '-fno-builtin',
             '-fno-asynchronous-unwind-tables', '-fno-stack-protector', '-nostdlib', '-nostdinc',
             '-Wno-deprecated-declarations', '-Wno-deprecated-register', '-Wno-stdlibcxx-not-found',
             '-DKERNEL', '-D_KERNEL']
    if overlay:
        flags += ['-I', str(HID_SDK['prepare'](SDK, work, reserved_slots=False))]
    subprocess.run(flags + ['-I', str(SDK / 'Headers'), '-c', str(source), '-o', str(obj)], check=True, env=env)
    kext = work / 'Fixture.kext'
    binary = kext / 'Contents/MacOS/Fixture'
    binary.parent.mkdir(parents=True)
    (kext / 'Contents/Info.plist').write_bytes(plistlib.dumps({
        'CFBundleIdentifier': 'org.bigsurf.test.VtableAliasFixture', 'CFBundleExecutable': 'Fixture',
        'OSBundleLibraries': {'com.apple.iokit.IOHIDFamily': '2.0', 'com.apple.kpi.iokit': '20.0'}}))
    subprocess.run(['/usr/bin/xcrun', 'clang++', '-target', 'x86_64-apple-macos11.0', '-isysroot', sdk,
                    '-nostdlib', '-Wl,-kext', '-Wl,-static', '-Wl,-undefined,dynamic_lookup', str(obj),
                    str(SDK / 'Library/x86_64/libkmod.a'), '-o', str(binary)], check=True, env=env)
    return kext


@unittest.skipUnless((KDK / 'System/Library/Kernels/kernel').is_file() and (SDK / 'Headers').is_dir()
                     and Path(DEVELOPER_DIR).is_dir(), 'KDK, MacKernelSDK or Xcode missing')
class VtableAliasGuard(unittest.TestCase):
    def analyse(self, overlay):
        with tempfile.TemporaryDirectory() as tmp:
            kext = build(Path(tmp), overlay)
            binary = kext / 'Contents/MacOS/Fixture'
            lines = []
            ok = GUARD['check']([kext], KDK, out=lines.append)
            imports = subprocess.check_output(['/usr/bin/nm', '-u', str(binary)], text=True).split()
            with tempfile.TemporaryDirectory() as tmp2:
                runtime = GUARD['Runtime'](KDK, (), tmp2)
                report = GUARD['analyse'](binary, ['com.apple.iokit.IOHIDFamily'], runtime)
        return ok, lines, imports, report

    def test_sdk_header_aliases_the_four_family_overrides(self):
        ok, lines, _, report = self.analyse(overlay=False)
        self.assertFalse(ok)
        self.assertEqual(set(report['aliased']), FOUR)
        for symbol in FOUR:
            target, by, _ = report['aliased'][symbol]
            self.assertEqual(by, 'FixtureHID')
            self.assertTrue(target.startswith('__ZN11IOHIDDevice'), target)
            self.assertTrue(any(w.startswith('FixtureService+') for w in report['wrong'][symbol]), report['wrong'])
        self.assertFalse(any('unknown parent' in line for line in lines), lines)
        self.assertTrue(any('4 aliased' in line and 'FAIL' in line for line in lines), lines)

    def test_overlay_declarations_leave_nothing_aliased(self):
        ok, lines, imports, report = self.analyse(overlay=True)
        self.assertTrue(ok, '\n'.join(lines))
        self.assertEqual(report['aliased'], {})
        self.assertEqual(report['wrong'], {})
        for symbol in FOUR:   # the HID class's slots now name the family's overrides
            self.assertIn(symbol.replace('__ZN9IOService', '__ZN11IOHIDDevice').replace('EPS_', 'EP9IOService'), imports)


if __name__ == '__main__':
    unittest.main()
