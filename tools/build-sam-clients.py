#!/usr/bin/env python3
"""Build the optional read-only SAM telemetry kext using local pinned headers.

The developer directory (Xcode or the Command Line Tools) must meet config/toolchain.json (tools/toolchain.py);
its facts go to toolchain.json beside the build."""
import argparse
import hashlib
import json
import os
from pathlib import Path
import plistlib
import subprocess
import runpy
import shutil
ROOT = Path(__file__).resolve().parent.parent
LILU = ROOT/'build/package-diag-deps/Lilu'
VSMC = ROOT/'build/package-diag-deps/VirtualSMC'
VSMC_ARCHIVES = {
    ROOT/'downloads/package-diag-lilu-archive/Lilu.tar.gz': '7aac97e65bb61067f14b97a8744f8abfbb761d0345949394c6979fa3ec97ddd9',
    ROOT/'downloads/package-diag-virtualsmc-archive/VirtualSMC.tar.gz': '791a6221bdb8c2c8a0af3d8998d3fe6285277328357f7c7739f30350b901302e',
}

def load_toolchain():
    """tools/toolchain.py, the shared kext toolchain profile (Repo R2, #828; config/toolchain.json)."""
    import importlib.util
    spec = importlib.util.spec_from_file_location('bigsurf_toolchain', ROOT/'tools/toolchain.py')
    module = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(module)
    return module

def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--deps', type=Path, default=ROOT/'build/typecover-deps')
    parser.add_argument('--transport-source', type=Path, help='reviewed TypeCover tree whose shared ABI headers are compiled (copied into staging)')
    parser.add_argument('--transport-binary', type=Path, help='optional built TypeCoverSAM binary for exported-symbol compatibility check')
    parser.add_argument('--output', type=Path, default=ROOT/'build/sam-clients-output')
    parser.add_argument('--developer-dir', help='developer directory, full Xcode or the Command Line Tools (default: xcode-select -p); it must meet config/toolchain.json')
    args = parser.parse_args()
    output = args.output.resolve()
    if output.exists(): parser.error('output must not exist')
    deps = args.deps.resolve()
    lock_path = ROOT/'drivers/TypeCover/dependencies.json'
    validation_path = ROOT/'drivers/TypeCover/build/validation.py'
    sdk_pin = next(d for d in json.loads(lock_path.read_text()) if d['name'] == 'MacKernelSDK')
    archive = deps/'MacKernelSDK.tar.gz'
    if hashlib.sha256(archive.read_bytes()).hexdigest() != sdk_pin['sha256']:
        parser.error('MacKernelSDK archive does not match dependency pin')
    runpy.run_path(str(validation_path))['verify_tree'](archive, deps/'MacKernelSDK')
    toolchain_module = load_toolchain()
    env, sdk, toolchain = toolchain_module.require(parser, args.developer_dir)
    # -sam-smc (#220): VirtualSMC 1.3.8 SDK and Lilu headers only, from the archives BigSurfPower
    # pins (tools/build-power.py LOCKED); SMCPlugin.cpp alone sees them and nothing of them is linked.
    for archive, expected in VSMC_ARCHIVES.items():
        if not archive.is_file() or hashlib.sha256(archive.read_bytes()).hexdigest() != expected:
            parser.error(f'dependency archive missing or hash mismatch: {archive}')
    if not (LILU/'Lilu/Headers/kern_util.hpp').is_file() or not (VSMC/'VirtualSMCSDK/kern_vsmcapi.hpp').is_file():
        parser.error('pinned Lilu/VirtualSMC headers are missing under build/package-diag-deps')
    source = ROOT/'drivers/SAMClients'
    inputs = [lock_path, validation_path, source/'SAMTelemetry.cpp', source/'SAMTelemetry.hpp', source/'TelemetryCore.hpp', source/'CallbackHandoff.hpp', source/'Module.cpp', source/'PowerCore.hpp', source/'SAMPowerSource.hpp', source/'SAMPowerSource.cpp',
        source/'SMCKeys.hpp', source/'SMCPlugin.hpp', source/'SMCPlugin.cpp', Path(__file__).resolve()]
    inputs += sorted((VSMC/'VirtualSMCSDK').rglob('*')) + sorted((LILU/'Lilu/Headers').rglob('*'))
    transport_source = (args.transport_source or ROOT/'drivers/TypeCover').resolve()
    inputs += sorted(transport_source.rglob('*.hpp'))
    inputs += sorted(transport_source.rglob('*.h'))
    inputs += sorted((deps/'MacKernelSDK').rglob('*'))
    def snapshot():
        return {str(p): hashlib.sha256(p.read_bytes()).hexdigest() for p in inputs if p.is_file()}
    frozen = snapshot()
    output.mkdir(parents=True)
    staged = output/'sources/drivers'
    shutil.copytree(source, staged/'SAMClients')
    shutil.copytree(transport_source, staged/'TypeCover', ignore=shutil.ignore_patterns('.git', 'build'))
    # VoodooUARTController.hpp includes LPSS/StandbyContext.hpp, which includes
    # kexts/BigSurfPower/StandbyPeer.hpp (#1052); stage both at their relative paths.
    (staged/'LPSS').mkdir()
    shutil.copy2(ROOT/'drivers/LPSS/StandbyContext.hpp', staged/'LPSS')
    (staged.parent/'kexts/BigSurfPower').mkdir(parents=True)
    shutil.copy2(ROOT/'kexts/BigSurfPower/StandbyPeer.hpp', staged.parent/'kexts/BigSurfPower')
    source = staged/'SAMClients'
    objects = []
    common = ['/usr/bin/xcrun','clang++','-target','x86_64-apple-macos11.0','-isysroot',sdk,
        '-std=gnu++14','-fno-rtti','-mkernel','-fapple-kext','-mno-red-zone','-mcmodel=kernel',
        '-mno-sse','-mno-sse2','-mno-mmx','-msoft-float','-fno-vectorize','-fno-slp-vectorize',
        '-O2','-fvisibility=hidden','-fno-common','-fno-exceptions','-fno-builtin',
        '-fno-asynchronous-unwind-tables','-fno-stack-protector','-nostdlib','-nostdinc',
        '-Wno-deprecated-declarations','-Wno-deprecated-register','-Wno-stdlibcxx-not-found',
        '-DKERNEL','-D_KERNEL','-DBIGSURF_TYPECOVER_CANDIDATE=1','-I',str(deps/'MacKernelSDK/Headers')]
    def run(command):
        subprocess.run(list(map(str, command)), check=True, env=env)
    for name in ('SAMTelemetry','SAMPowerSource','Module','SMCPlugin'):
        obj = output/(name+'.o')
        extra = ['-I',str(LILU/'Lilu'),'-I',str(VSMC),'-DPRODUCT_NAME=SAMTelemetry','-DMODULE_VERSION=0.1.0'] if name == 'SMCPlugin' else []
        run(common+extra+['-c', source/(name+'.cpp'), '-o', obj]); objects.append(obj)
    contents = output/'SAMTelemetry.kext/Contents'
    binary = contents/'MacOS/SAMTelemetry'
    binary.parent.mkdir(parents=True)
    run(['/usr/bin/xcrun','clang++','-target','x86_64-apple-macos11.0','-isysroot',sdk,
        '-nostdlib','-Wl,-kext','-Wl,-static','-Wl,-undefined,dynamic_lookup',*objects,
        deps/'MacKernelSDK/Library/x86_64/libkmod.a','-o',binary])
    identifier = 'org.bigsurf.SAMTelemetry'
    info = dict(CFBundleIdentifier=identifier, CFBundleName='SAMTelemetry', CFBundleExecutable='SAMTelemetry',
        CFBundlePackageType='KEXT', CFBundleInfoDictionaryVersion='6.0', OSBundleCompatibleVersion='0.1.0', CFBundleVersion='0.1.0', CFBundleShortVersionString='0.1.0',
        OSBundleLibraries={'org.bigsurf.TypeCoverSAM':'0.2.0','com.apple.kpi.iokit':'16.7',
            'com.apple.kpi.libkern':'16.7','com.apple.kpi.mach':'16.7','com.apple.kpi.bsd':'16.7'},
        IOKitPersonalities={'Optional SAM telemetry':dict(CFBundleIdentifier=identifier,
            IOClass='SAMTelemetry', IOMatchCategory=identifier, IOProviderClass='SurfaceSerialHubDriver', BigSurfPollFanRPM=True, BigSurfPollPosture=True, BigSurfPollThermalLabels=True)})
    (contents/'Info.plist').write_bytes(plistlib.dumps(info))
    run(['/usr/bin/lipo',binary,'-verify_arch','x86_64'])
    run(['/usr/bin/plutil','-lint',contents/'Info.plist'])
    imports = subprocess.check_output(['/usr/bin/nm','-u',str(binary)], text=True, env=env)
    (output/'imports.txt').write_text(imports)
    # Loads without VirtualSMC and is no Lilu plugin: no symbol of either may be imported.
    foreign = [s for s in imports.split() if any(m in s for m in ('VirtualSMC', 'kern_os_', 'lilu', 'Lilu', 'ADDPR'))]
    if foreign: raise SystemExit('imports VirtualSMC/Lilu symbols: '+repr(foreign))
    transport_hash = None
    if args.transport_binary:
        transport = args.transport_binary.resolve()
        definitions = {line.split()[-1] for line in subprocess.check_output(['/usr/bin/nm','-gU',str(transport)],text=True,env=env).splitlines() if line.split()}
        needed = {line.split()[-1] for line in imports.splitlines() if 'SurfaceSerialHub' in line}
        missing = sorted(needed - definitions)
        if missing: raise SystemExit('transport exports missing: '+repr(missing))
        transport_hash = hashlib.sha256(transport.read_bytes()).hexdigest()
        print('PASS: imported SAM symbols exported by supplied transport')
    if snapshot() != frozen: raise SystemExit('inputs changed during build')
    (output/'manifest.json').write_text(json.dumps(dict(inputs=frozen, sdk=sdk, sdk_pin=sdk_pin, transport_sha256=transport_hash, plist_sha256=hashlib.sha256((contents/'Info.plist').read_bytes()).hexdigest(),
        binary_sha256=hashlib.sha256(binary.read_bytes()).hexdigest()), indent=2)+'\n')
    toolchain_module.record(output, toolchain)
    print(binary)
if __name__ == '__main__': main()
