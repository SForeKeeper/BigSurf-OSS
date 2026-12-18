#!/usr/bin/env python3
"""Build the owned modern Surface buttons driver without running reference code.

The developer directory (Xcode or the Command Line Tools) must meet config/toolchain.json (tools/toolchain.py);
its facts go to toolchain.json beside the build. The helpers run through runpy (hid_sdk.py, kext_vtable_alias.py)
take the same developer directory through DEVELOPER_DIR."""
import argparse
import hashlib
import json
import os
from pathlib import Path
import plistlib
import runpy
import subprocess
ROOT = Path(__file__).resolve().parents[1]
def load_toolchain():
    """tools/toolchain.py, the shared kext toolchain profile (Repo R2, #828; config/toolchain.json)."""
    import importlib.util
    spec = importlib.util.spec_from_file_location('bigsurf_toolchain', ROOT/'tools/toolchain.py')
    module = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(module)
    return module
def digest(path):
    return hashlib.sha256(path.read_bytes()).hexdigest()
def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--deps', type=Path, default=ROOT/'build/typecover-deps')
    parser.add_argument('--gpio-binary', type=Path, required=True)
    parser.add_argument('--kernel-collection',type=Path,default=ROOT/'private/cpus2-analysis/kernel-capture/BootKernelExtensions.kc')
    parser.add_argument('--output', type=Path, required=True)
    parser.add_argument('--developer-dir', help='developer directory, full Xcode or the Command Line Tools (default: xcode-select -p); it must meet config/toolchain.json')
    parser.add_argument('--kdk',type=Path,default=ROOT/'build/kdk-25G241-expanded/KDK.pkg/Payload',help='KDK payload for the vtable alias guard')
    parser.add_argument('--enable-input', action='store_true', help='production input personality; default counts only')
    parser.add_argument('--enable-power-key', action='store_true', help='also report the power button (System Power Down); off keeps it counter-only')
    args = parser.parse_args()
    if args.enable_power_key and not args.enable_input: parser.error('--enable-power-key needs --enable-input')
    output, deps = args.output.resolve(), args.deps.resolve()
    if output.exists(): parser.error('output must not exist')
    source = ROOT/'drivers/LPSS/Buttons'
    sdkpin = next(x for x in json.loads((ROOT/'drivers/TypeCover/dependencies.json').read_text()) if x['name']=='MacKernelSDK')
    archive = deps/'MacKernelSDK.tar.gz'
    if digest(archive) != sdkpin['sha256']: parser.error('SDK archive mismatch')
    verify = runpy.run_path(str(ROOT/'drivers/TypeCover/build/validation.py'))['verify_tree']
    verify(archive, deps/'MacKernelSDK')
    inputs = [args.kernel_collection.resolve()] + [p for p in source.rglob('*') if p.is_file()] + [ROOT/'drivers/LPSS/build/hid_sdk.py',ROOT/'drivers/LPSS/GPIO/VoodooGPIO.hpp', ROOT/'drivers/LPSS/GPIO/linuxirq.h', ROOT/'drivers/LPSS/GPIO/SurfaceWakeRoute.hpp', Path(__file__).resolve(),args.gpio_binary.resolve(),ROOT/'drivers/TypeCover/dependencies.json']
    def snapshot(): return {str(p):digest(p) for p in inputs}
    before = snapshot()
    toolchain_module = load_toolchain()
    env, sdk, toolchain = toolchain_module.require(parser, args.developer_dir)
    env['TMPDIR'] = '/tmp'
    os.environ['DEVELOPER_DIR'] = env['DEVELOPER_DIR']   # for the runpy helpers' nm and lipo
    output.mkdir(parents=True)
    overlay=runpy.run_path(str(ROOT/'drivers/LPSS/build/hid_sdk.py'))['prepare'](deps/'MacKernelSDK',output)
    flags = ['xcrun','clang++','-target','x86_64-apple-macos11.0','-isysroot',sdk,
        '-std=gnu++14','-mkernel','-fapple-kext','-fno-rtti','-mno-red-zone','-mcmodel=kernel',
        '-mno-sse','-mno-sse2','-mno-mmx','-msoft-float','-fno-vectorize','-fno-slp-vectorize',
        '-O2','-fstack-usage','-Wframe-larger-than=4096','-fvisibility=hidden','-fno-common','-fno-exceptions','-fno-builtin',
        '-fno-asynchronous-unwind-tables','-fno-stack-protector','-nostdlib','-nostdinc',
        '-Wno-deprecated-declarations','-Wno-deprecated-register','-Wno-stdlibcxx-not-found',
        '-DKERNEL','-D_KERNEL','-I',str(overlay),'-I',str(deps/'MacKernelSDK/Headers')]
    commands=[]
    def run(command):
        commands.append(list(map(str,command)));subprocess.run(command,check=True,env=env)
    objects=[]
    for name in ('PlatformButtons','Module'):
        obj=output/(name+'.o');run(flags+['-c',str(source/(name+'.cpp')),'-o',str(obj)]);objects.append(str(obj))
    contents=output/'PlatformButtons.kext/Contents';(contents/'MacOS').mkdir(parents=True)
    binary=contents/'MacOS/PlatformButtons'
    run(['xcrun','clang++','-target','x86_64-apple-macos11.0','-nostdlib','-Wl,-kext','-Wl,-static',
         '-Wl,-undefined,dynamic_lookup',*objects,str(deps/'MacKernelSDK/Library/x86_64/libkmod.a'),'-o',str(binary)])
    info=plistlib.loads((source/'Info.plist').read_bytes())
    info['IOKitPersonalities']['Surface platform buttons']['EnableButtonInput']=args.enable_input
    info['IOKitPersonalities']['Surface platform buttons']['EnablePowerKeyInput']=args.enable_power_key
    (contents/'Info.plist').write_bytes(plistlib.dumps(info))
    run(['lipo',str(binary),'-verify_arch','x86_64'])
    run(['plutil','-lint',str(contents/'Info.plist')])
    imports=subprocess.check_output(['nm','-u',str(binary)],text=True,env=env)
    (output/'imports.txt').write_text(imports)
    exports={line.split()[-1] for line in subprocess.check_output(['nm','-gU',str(args.gpio_binary)],text=True,env=env).splitlines() if line.split()}
    needed={line.split()[-1] for line in imports.splitlines() if 'VoodooGPIO' in line}
    if needed-exports:raise SystemExit('GPIO symbols missing: '+repr(sorted(needed-exports)))
    checked=runpy.run_path(str(ROOT/'drivers/LPSS/build/hid_sdk.py'))['imports'](binary,args.kernel_collection,[args.gpio_binary])
    (output/'target-imports.json').write_text(json.dumps(checked,indent=2)+'\n')
    # OpenCore repoints a vtable symbol for the whole kext (#288): refuse any.
    if not runpy.run_path(str(ROOT/'tools/kext_vtable_alias.py'))['check']([contents.parent],args.kdk,[args.gpio_binary]):
        raise SystemExit('vtable alias guard failed (tools/kext_vtable_alias.py)')
    verify(archive,deps/'MacKernelSDK')
    if before!=snapshot():raise SystemExit('inputs changed during build')
    (output/'manifest.json').write_text(json.dumps(dict(inputs=before,commands=commands,sdk=sdkpin,
        binary_sha256=digest(binary),plist_sha256=digest(contents/'Info.plist'),input_enabled=args.enable_input),indent=2)+'\n')
    toolchain_module.record(output, toolchain)
    print(binary)
if __name__=='__main__': main()
