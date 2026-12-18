#!/usr/bin/env python3
"""Build pinned Type Cover candidate sources, without executing upstream scripts.

The developer directory (Xcode or the Command Line Tools) must meet config/toolchain.json (tools/toolchain.py);
its facts go to toolchain.json beside the build. The vtable alias guard (runpy) takes it through DEVELOPER_DIR."""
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
SOURCE = ROOT / 'drivers/TypeCover'
DEPS = ROOT / 'build/typecover-deps'
VALIDATION = runpy.run_path(str(SOURCE/'build/validation.py'))
HID_SDK = ROOT/'drivers/LPSS/build/hid_sdk.py'

def load_toolchain():
    """tools/toolchain.py, the shared kext toolchain profile (Repo R2, #828; config/toolchain.json)."""
    import importlib.util
    spec = importlib.util.spec_from_file_location('bigsurf_toolchain', ROOT/'tools/toolchain.py')
    module = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(module)
    return module

def digest(path):
    return hashlib.sha256(path.read_bytes()).hexdigest()

def run(args, env):
    print('+', ' '.join(map(str, args)), flush=True)
    subprocess.run(list(map(str, args)), check=True, env=env)

def prepare_voodoo_input(deps, output, env):
    """Patch a verified build copy, leaving the pinned dependency untouched."""
    tree = output/'sources/VoodooInput'
    tree.parent.mkdir(parents=True, exist_ok=True)
    shutil.copytree(deps/'VoodooInput', tree, symlinks=True)
    VALIDATION['verify_tree'](deps/'VoodooInput.tar.gz', tree)
    patch = SOURCE/'build/VoodooInput-optional-trackpoint.patch'
    run(['/usr/bin/patch', '-p1', '-F', '0', '--forward', '--batch',
         '-d', tree, '-i', patch], env)
    return tree/'VoodooInput'

def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--output', type=Path, default=ROOT/'build/typecover-output')
    parser.add_argument('--developer-dir', help='developer directory, full Xcode or the Command Line Tools (default: xcode-select -p); it must meet config/toolchain.json')
    parser.add_argument("--deps", type=Path, default=DEPS)
    parser.add_argument('--kdk', type=Path, default=ROOT/'build/kdk-25G241-expanded/KDK.pkg/Payload',
                        help='KDK payload whose kernel and IOHIDFamily vtables the alias guard reads')
    args = parser.parse_args()
    global_deps = args.deps.resolve()
    output = args.output.resolve()
    if output.exists(): parser.error('output must not exist')
    lock = json.loads((SOURCE/'dependencies.json').read_text())
    for dependency in lock:
        if 'sha256' in dependency:
            archive = global_deps/(dependency['name']+'.tar.gz')
            if not archive.is_file() or digest(archive) != dependency['sha256']:
                parser.error('dependency archive mismatch: '+str(archive))
            VALIDATION['verify_tree'](archive, global_deps/dependency['name'])
    toolchain_module = load_toolchain()
    env, sdk, toolchain = toolchain_module.require(parser, args.developer_dir)
    env['TMPDIR'] = '/tmp'
    os.environ['DEVELOPER_DIR'] = env['DEVELOPER_DIR']   # for the vtable alias guard's lipo
    headers = global_deps/'MacKernelSDK/Headers'
    libkmod = global_deps/'MacKernelSDK/Library/x86_64/libkmod.a'
    uart = SOURCE/'VoodooSerial/VoodooSerial'
    sam = SOURCE/'BigSurface/BigSurface/BigSurface'
    hid = SOURCE/'BigSurfaceHIDDriver/BigSurfaceHIDDriver'
    output.mkdir(parents=True)
    input_source = prepare_voodoo_input(global_deps, output, env)
    # IOHIDDevice.h with the family's willTerminate/didTerminate/configureReport/
    # updateReport overrides declared, for every bundle (#288; see hid_sdk.py).
    overlay = runpy.run_path(str(HID_SDK))['prepare'](global_deps/'MacKernelSDK', output, reserved_slots=True)
    event_alias = overlay/'IOKit/hidevent/IOHIDEventService.h'
    event_alias.parent.mkdir(parents=True, exist_ok=True)
    event_alias.write_text('#include <IOKit/hid/IOHIDEventService.h>\n')
    common = ['/usr/bin/xcrun','clang++','-target','x86_64-apple-macos11.0','-isysroot',sdk,
        '-std=gnu++14','-fno-rtti','-mkernel','-fapple-kext','-mno-red-zone','-mcmodel=kernel',
        '-mno-sse','-mno-sse2','-mno-mmx','-msoft-float','-fno-vectorize','-fno-slp-vectorize',
        '-O2','-fvisibility=hidden','-fno-common','-fno-exceptions','-fno-builtin',
        '-fno-asynchronous-unwind-tables','-fno-stack-protector','-nostdlib',
        '-nostdinc','-Wno-deprecated-declarations','-Wno-deprecated-register','-Wno-stdlibcxx-not-found',
        '-DKERNEL','-D_KERNEL','-DBIGSURF_TYPECOVER_CANDIDATE=1','-DMODULE_VERSION=0.1.0',
        '-I',overlay,'-I',headers,'-I',input_source/'VoodooInputMultitouch','-I',input_source,
        '-I',SOURCE/'build']
    jobs = [
      ('VoodooInput','as.acidanthera.voodoo.driver.VoodooInput', list(input_source.rglob('*.cpp')), input_source/'Info.plist'),
      ('VoodooSerial','com.xavier.VoodooSerial', [uart/'VoodooUART/VoodooUARTController.cpp',uart/'ACPIParser/VoodooACPIResourcesParser.cpp'], SOURCE/'build/UART-Info.plist'),
      ('TypeCoverSAM','org.bigsurf.TypeCoverSAM',[sam/'SurfaceSerialHub/SurfaceSerialHubDriver.cpp',sam/'SurfaceSerialHubDevices/SurfaceHIDNub.cpp'],SOURCE/'BigSurface/Candidate-Info.plist'),
      ('TypeCoverHID','org.bigsurf.TypeCoverHID', [],SOURCE/'BigSurfaceHIDDriver/Candidate-Info.plist')]
    hid_sources = SOURCE/'BigSurfaceHIDDriver/candidate-sources.json'
    if hid_sources.is_file():
        jobs[-1] = (*jobs[-1][:2],[SOURCE/'BigSurfaceHIDDriver'/path for path in json.loads(hid_sources.read_text())],jobs[-1][3])
    def source_snapshot():
        snapshot = {}
        for root in (SOURCE,global_deps/'MacKernelSDK',global_deps/'VoodooInput'):
            for path in sorted(root.rglob('*')):
                if path.is_file() and path.suffix in ('.cpp','.hpp','.h','.plist','.json','.a','.py','.patch'):
                    snapshot[(str(path.relative_to(ROOT)) if path.is_relative_to(ROOT) else 'external-deps/'+str(path.relative_to(global_deps)))] = digest(path)
        for tool in ('build-typecover.py','test-typecover.py','prepare-typecover.py','collect-typecover-linux.py','kext_vtable_alias.py'):
            snapshot['tools/'+tool] = digest(ROOT/'tools'/tool)
        snapshot[str(HID_SDK.relative_to(ROOT))] = digest(HID_SDK)
        return snapshot
    snapshot = source_snapshot()
    patched_snapshot = {str(path.relative_to(output)): digest(path)
                        for path in sorted((output/'sources').rglob('*')) if path.is_file()}
    provenance = {'dependencies':lock,'inputs':{},'bundles':{},
                  'patched_sources':patched_snapshot,
                  'sdk_overlay':{str(path.relative_to(output)): digest(path) for path in sorted(overlay.rglob('*')) if path.is_file()}}
    for name, identifier, sources, info_path in jobs:
        if not sources: raise SystemExit('HID source manifest missing: '+str(hid_sources))
        work = output/'objects'/name
        work.mkdir(parents=True)
        objects = []
        for index, path in enumerate([*sources,SOURCE/'build/Module.cpp']):
            obj = work/(str(index)+'-'+path.stem+'.o')
            run(common+['-DPRODUCT_NAME='+name,'-DMODULE_ID='+identifier,'-DMODULE_VERSION_STRING="'+('1.2' if name in ('VoodooSerial','VoodooInput') else ('0.2.0' if name == 'TypeCoverSAM' else '0.1.0'))+'"','-c',path,'-o',obj], env)
            objects.append(obj)
        contents = output/(name+'.kext')/'Contents'
        binary = contents/'MacOS'/name
        binary.parent.mkdir(parents=True)
        run(['/usr/bin/xcrun','clang++','-target','x86_64-apple-macos11.0','-isysroot',sdk,
             '-nostdlib','-Wl,-kext','-Wl,-static','-Wl,-undefined,dynamic_lookup',*objects,libkmod,'-o',binary],env)
        info = plistlib.loads(info_path.read_bytes())
        replacements = {'$(DEVELOPMENT_LANGUAGE)':'en','$(EXECUTABLE_NAME)':name,
            '$(PRODUCT_NAME)':name,'$(PRODUCT_BUNDLE_IDENTIFIER)':identifier,
            '$(MODULE_VERSION)':'1.2' if name in ('VoodooInput','VoodooSerial') else ('0.2.0' if name == 'TypeCoverSAM' else '0.1.0'),'$(CURRENT_PROJECT_VERSION)':'1.2' if name in ('VoodooInput','VoodooSerial') else ('0.2.0' if name == 'TypeCoverSAM' else '0.1.0')}
        def expand(value):
            if isinstance(value,str):
                for key,replacement in replacements.items(): value=value.replace(key,replacement)
                return value
            if isinstance(value,dict): return {k:expand(v) for k,v in value.items()}
            if isinstance(value,list): return [expand(v) for v in value]
            return value
        info = expand(info)
        if name == 'TypeCoverHID':
            personality_path = SOURCE/'BigSurfaceHIDDriver/BLE-Touchpad-Personality.plist'
            if not personality_path.is_file(): raise SystemExit('BLE touchpad personality missing: '+str(personality_path))
            for key, value in plistlib.loads(personality_path.read_bytes()).items():
                if key in info['IOKitPersonalities'] and info['IOKitPersonalities'][key] != value:
                    raise SystemExit('personality exists with different content: '+key)
                info['IOKitPersonalities'][key] = value
        (contents/'Info.plist').write_bytes(plistlib.dumps(info))
        run(['/usr/bin/lipo',binary,'-verify_arch','x86_64'],env)
        run(['/usr/bin/plutil','-lint',contents/'Info.plist'],env)
        imports = subprocess.check_output(['/usr/bin/nm','-u',str(binary)],text=True,env=env)
        (work/'imports.txt').write_text(imports)
        if 'VoodooGPIO' in imports: raise SystemExit('unexpected GPIO import in '+name)
        module_strings = subprocess.check_output(['/usr/bin/strings',str(binary)],text=True,env=env)
        if identifier not in module_strings.splitlines(): raise SystemExit('module identity missing: '+identifier)
        provenance['bundles'][name]={'executable_sha256':digest(binary),'plist_sha256':digest(contents/'Info.plist'),'identifier':info['CFBundleIdentifier'],'libraries':info['OSBundleLibraries']}
    definitions = set()
    unresolved = set()
    for name, *_ in jobs:
        binary = output/(name+'.kext')/'Contents/MacOS'/name
        for line in subprocess.check_output(['/usr/bin/nm','-gU',str(binary)],text=True,env=env).splitlines():
            if line.split(): definitions.add(line.split()[-1])
        for line in subprocess.check_output(['/usr/bin/nm','-u',str(binary)],text=True,env=env).splitlines():
            if line.split(): unresolved.add(line.split()[-1])
    missing = sorted(symbol for symbol in unresolved-definitions if 'Voodoo' in symbol or 'Surface' in symbol)
    if missing: raise SystemExit('unresolved candidate imports: '+repr(missing))
    infos = []
    for name, identifier, _, _ in jobs:
        info = plistlib.loads((output/(name+'.kext')/'Contents/Info.plist').read_bytes())
        if info['CFBundleIdentifier'] != identifier: raise SystemExit('plist identity mismatch: '+name)
        infos.append(info)
    VALIDATION['validate_versions'](infos)
    # OpenCore repoints a vtable symbol for the whole kext (#288): refuse any.
    guard = runpy.run_path(str(ROOT/'tools/kext_vtable_alias.py'))
    if not guard['check']([output/(name+'.kext') for name, *_ in jobs], args.kdk):
        raise SystemExit('vtable alias guard failed (tools/kext_vtable_alias.py)')
    provenance['vtable_alias_guard'] = '0 aliased'
    if source_snapshot() != snapshot: raise SystemExit('build inputs changed during build; rebuild a frozen snapshot')
    if {str(path.relative_to(output)): digest(path)
        for path in sorted((output/'sources').rglob('*')) if path.is_file()} != patched_snapshot:
        raise SystemExit('patched build sources changed during build')
    provenance['inputs'] = snapshot
    (output/'manifest.json').write_text(json.dumps(provenance,indent=2)+'\n')
    toolchain_module.record(output, toolchain)

if __name__=='__main__': main()
