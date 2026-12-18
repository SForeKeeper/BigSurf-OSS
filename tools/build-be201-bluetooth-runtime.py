#!/usr/bin/env python3
"""Build the persistent BE201 PCIe Bluetooth backend; never install or load it.

Takes any developer directory (full Xcode or the Command Line Tools) meeting config/toolchain.json
(tools/toolchain.py; #864 Repo R5b); the facts go under "toolchain" in build.json and in toolchain.json.
"""
import argparse
import hashlib
import importlib.util
import json
from pathlib import Path
import plistlib
import shutil
import subprocess

ROOT = Path(__file__).resolve().parent.parent
SOURCE = ROOT / 'kexts/BigSurfBluetooth'


def digest(path):
    return hashlib.sha256(path.read_bytes()).hexdigest()


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--output', type=Path, required=True)
    parser.add_argument('--native', action='store_true', help='Also build the separate exact-Tahoe native adapter kext')
    parser.add_argument('--developer-dir',
                        help='developer directory, full Xcode or the Command Line Tools (default: xcode-select -p); it must meet config/toolchain.json')
    parser.add_argument('--sdk', default='macosx',
                        help='xcrun SDK name or path (default: macosx, e.g. macosx26.5); must meet config/toolchain.json')
    args = parser.parse_args()
    # Reuse the repository's verified staging reader, never reference code.
    spec = importlib.util.spec_from_file_location('bigsurf_diag_build', ROOT / 'tools/build-be201.py')
    helper = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(helper)
    helper.verify_sdk()
    if (ROOT / 'refs').resolve() in args.output.resolve().parents:
        raise SystemExit('Output must not be inside refs/')
    toolchain = helper.load_toolchain()
    env, sdkroot, found = toolchain.require(parser, args.developer_dir, sdk=args.sdk)
    args.output.mkdir(parents=True, exist_ok=False)
    env['TMPDIR'] = str(args.output.resolve())
    objects = args.output / 'objects'
    objects.mkdir()
    flags = ['xcrun', 'clang++', '-target', 'x86_64-apple-macos11.0', '-isysroot', sdkroot,
             '-std=gnu++14', '-mkernel', '-fapple-kext', '-fno-rtti', '-fno-exceptions',
             '-mno-red-zone', '-mcmodel=kernel', '-mno-sse', '-mno-sse2', '-mno-mmx',
             '-msoft-float', '-fno-vectorize', '-fno-slp-vectorize', '-fno-builtin',
             '-fno-stack-protector', '-fno-asynchronous-unwind-tables', '-nostdlib',
             '-O2', '-gline-tables-only', '-Wall', '-Wextra', '-Wno-unused-parameter',
             '-Wno-deprecated-register', '-DKERNEL', '-D_KERNEL', '-D__APPLE__', '-D__MACH__',
             '-I', str(helper.SDK / 'Headers'), '-I', str(SOURCE)]
    def build_bundle(source,name):
        object_dir=objects/name;object_dir.mkdir()
        built=[]
        for path in sorted(source.glob('*.cpp')):
            obj=object_dir/(path.stem+'.o')
            subprocess.run(flags+['-I',str(source),'-c',str(path),'-o',str(obj)],env=env,check=True)
            built.append(str(obj))
        contents=args.output/(name+'.kext/Contents');(contents/'MacOS').mkdir(parents=True)
        (contents/'Resources').mkdir()
        binary=contents/'MacOS'/name
        subprocess.run(['xcrun','clang++','-target','x86_64-apple-macos11.0','-isysroot',sdkroot,
                        '-nostdlib','-Wl,-kext','-Wl,-static','-Wl,-undefined,dynamic_lookup',
                        *built,str(helper.SDK/'Library/x86_64/libkmod.a'),'-o',str(binary)],env=env,check=True)
        return contents,binary
    bundle,binary=build_bundle(SOURCE,'BigSurfBluetooth')
    resources=bundle/'Resources'
    info = plistlib.loads((SOURCE / 'Info.plist').read_bytes())
    personality = info['IOKitPersonalities']['BigSurfBluetooth']
    firmware = {}
    for key, relative in helper.FIRMWARE['Bluetooth'].items():
        data = helper.pinned_firmware_file(relative)
        personality[key] = data
        firmware[key] = {'path': relative, 'sha256': hashlib.sha256(data).hexdigest(), 'size': len(data)}
    personality['DSBREnable'] = 1
    personality['DSBRValue'] = 15
    personality['DSBRSource'] = 'surface-01 Linux capture; exact subsystem/revision guarded'
    (resources / 'LICENCE.ibt_firmware').write_bytes(helper.pinned_firmware_file('LICENSES/LICENCE.ibt_firmware'))
    shutil.copyfile(SOURCE / 'COPYING', resources / 'COPYING')
    (resources / 'firmware-provenance.json').write_text(json.dumps({'commit': helper.FIRMWARE_COMMIT, 'files': firmware}, indent=2) + '\n')
    (bundle / 'Info.plist').write_bytes(plistlib.dumps(info))
    subprocess.run(['plutil', '-lint', str(bundle / 'Info.plist')], check=True)
    subprocess.run(['lipo', str(binary), '-verify_arch', 'x86_64'], check=True)
    def symbols(binary,defined=False):
        command=['xcrun','nm','-gU' if defined else '-u',str(binary)]
        return {line.split()[-1] for line in subprocess.check_output(command,text=True).splitlines() if line.split()}
    imports=symbols(binary)
    forbidden=sorted(symbol for symbol in imports if 'AppleConverged' in symbol or 'BigSurfBTNative' in symbol)
    if forbidden or 'com.apple.driver.AppleConvergedPCI' in info['OSBundleLibraries']:
        raise SystemExit('Transport must not depend on native adapter: '+str(forbidden))
    bundled={'BigSurfBluetooth':{'binary_sha256':digest(binary),'dependencies':info['OSBundleLibraries'],
                               'imports':sorted(imports)}}
    inputs=list(SOURCE.rglob('*'))+[ROOT/'kexts/CNViTopReset.hpp',Path(__file__).resolve()]
    if args.native:
        native_source=ROOT/'kexts/BigSurfBluetoothNative'
        native,native_binary=build_bundle(native_source,'BigSurfBluetoothNative')
        native_info=plistlib.loads((native_source/'Info.plist').read_bytes())
        (native/'Info.plist').write_bytes(plistlib.dumps(native_info))
        shutil.copyfile(SOURCE/'COPYING',native/'Resources/COPYING')
        subprocess.run(['plutil','-lint',str(native/'Info.plist')],check=True)
        subprocess.run(['lipo',str(native_binary),'-verify_arch','x86_64'],check=True)
        native_imports=symbols(native_binary)
        backend_imports={symbol for symbol in native_imports if 'BigSurfBluetooth' in symbol}
        missing=sorted(backend_imports-symbols(binary,True))
        if missing:raise SystemExit('Unresolved backend contract: '+str(missing))
        if native_info['OSBundleLibraries'].get('org.bigsurf.BigSurfBluetooth')!=info['CFBundleVersion']:
            raise SystemExit('Native/backend bundle ABI versions must match')
        bundled['BigSurfBluetoothNative']={'binary_sha256':digest(native_binary),'dependencies':native_info['OSBundleLibraries'],
                                          'imports':sorted(native_imports),'backend_imports':sorted(backend_imports)}
        inputs+=list(native_source.rglob('*'))
    manifest={'toolchain':found,'sdk':sdkroot,'sdk_archive_sha256':helper.SDK_HASH,
              'firmware_commit':helper.FIRMWARE_COMMIT,'firmware':firmware,
              'binary_sha256':digest(binary),'hardware_tested':False,
              'native_adapter_built':args.native,'native_adapter_bound':False,'desktop_bluetooth_verified':False,
              'bundles':bundled,
              'inputs':{str(path.relative_to(ROOT)):digest(path) for path in sorted(inputs) if path.is_file()}}
    (args.output / 'build.json').write_text(json.dumps(manifest, indent=2) + '\n')
    toolchain.record(args.output, found)
    print(bundle.parent)


if __name__ == '__main__':
    main()
