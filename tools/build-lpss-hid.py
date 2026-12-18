#!/usr/bin/env python3
"""Build the owned Surface HID-over-I2C port without running reference code.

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
import shutil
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
    parser.add_argument('--i2c-binary', type=Path, required=True)
    parser.add_argument('--kernel-collection',type=Path,default=ROOT/'private/cpus2-analysis/kernel-capture/BootKernelExtensions.kc')
    parser.add_argument('--output', type=Path, required=True)
    parser.add_argument('--developer-dir', help='developer directory, full Xcode or the Command Line Tools (default: xcode-select -p); it must meet config/toolchain.json')
    parser.add_argument('--sdk', help='xcrun SDK name or path (default: SDKROOT when set, else macosx; pass macosx26.5 for the macOS 26 floor)')
    parser.add_argument('--kdk',type=Path,default=ROOT/'build/kdk-25G241-expanded/KDK.pkg/Payload',help='KDK payload for the vtable alias guard')
    args = parser.parse_args()
    output, deps = args.output.resolve(), args.deps.resolve()
    if output.exists(): parser.error('output must not exist')
    if not args.kernel_collection.is_file():parser.error('captured target kernel collection is required')
    source = ROOT/'drivers/LPSS/HID'
    sdkpin = next(x for x in json.loads((ROOT/'drivers/TypeCover/dependencies.json').read_text()) if x['name']=='MacKernelSDK')
    archive = deps/'MacKernelSDK.tar.gz'
    if digest(archive) != sdkpin['sha256']: parser.error('SDK archive mismatch')
    verify = runpy.run_path(str(ROOT/'drivers/TypeCover/build/validation.py'))['verify_tree']
    verify(archive, deps/'MacKernelSDK')
    inputpin=next(x for x in json.loads((ROOT/'drivers/TypeCover/dependencies.json').read_text()) if x['name']=='VoodooInput')
    if digest(deps/'VoodooInput.tar.gz')!=inputpin['sha256']:parser.error('VoodooInput archive mismatch')
    verify(deps/'VoodooInput.tar.gz',deps/'VoodooInput')
    patch=ROOT/'drivers/TypeCover/build/VoodooInput-optional-trackpoint.patch'
    inputs = [p for p in source.rglob('*') if p.is_file()] + [p for p in (ROOT/'drivers/LPSS/I2C').rglob('*') if p.is_file()] + [p for p in (deps/'VoodooInput').rglob('*') if p.is_file()] + [patch,args.kernel_collection.resolve(),ROOT/'drivers/LPSS/build/hid_sdk.py',ROOT/'drivers/SAMClients/CallbackHandoff.hpp',Path(__file__).resolve(),args.i2c_binary.resolve(),ROOT/'drivers/TypeCover/dependencies.json']
    def snapshot(): return {str(p):digest(p) for p in inputs}
    before = snapshot()
    toolchain_module = load_toolchain()
    requested_sdk = args.sdk
    sdk_arg = 'macosx'
    if requested_sdk and not Path(requested_sdk).is_dir():
        sdk_arg = requested_sdk
    env, sdk, toolchain = toolchain_module.require(parser, args.developer_dir, sdk=sdk_arg)
    # The shared profile validates the selected developer directory. --sdk or SDKROOT may
    # deliberately select an older installed SDK, so compile and provenance must
    # use that effective path rather than xcrun's default SDK alias.
    selected_sdkroot = env.get('SDKROOT') if not requested_sdk else (str(Path(requested_sdk).resolve()) if Path(requested_sdk).is_dir() else None)
    effective = Path(selected_sdkroot or sdk).resolve()
    if not (effective / 'SDKSettings.plist').is_file():
        parser.error(f'effective SDK has no SDKSettings.plist: {effective}')
    settings = plistlib.loads((effective / 'SDKSettings.plist').read_bytes())
    sdk = str(effective)
    env['SDKROOT'] = sdk
    toolchain.update(sdk_path=sdk, sdk_version=str(settings['Version']),
                     sdk_canonical_name=str(settings.get('CanonicalName', '')),
                     sdk_selection='--sdk' if requested_sdk else ('SDKROOT' if selected_sdkroot else 'xcrun-default'))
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
        '-DKERNEL','-D_KERNEL','-I',str(overlay),'-I',str(deps/'MacKernelSDK/Headers'),'-I',str(deps/'VoodooInput/VoodooInput/VoodooInputMultitouch')]
    commands=[]
    def run(command):
        commands.append(list(map(str,command)));subprocess.run(command,check=True,env=env)
    # Check portable contact contracts against kernel headers/flags as well as
    # their host sanitizer tests.
    run(flags+['-fsyntax-only','-x','c++','-include',str(source/'ContactFrames.hpp'),
               '-include',str(source/'ContactOwnership.hpp'),
               '-include',str(source/'VirtualTouchCore.hpp'),'/dev/null'])
    # HID-over-I2C framing (I2CHIDProtocol.hpp) the kext's GET/SET_REPORT and input paths use.
    protocolTest=output/'i2c-hid-protocol-test'
    run(['xcrun','clang++','-std=c++17','-Wall','-Wextra','-Werror','-fsanitize=address,undefined','-fno-sanitize-recover=all',
         str(source/'ProtocolTests.cpp'),'-o',str(protocolTest)])
    run([str(protocolTest)])
    virtualTouchTest=output/'virtual-touch-test'
    run(['xcrun','clang++','-std=c++14','-Wall','-Wextra','-Werror','-fsanitize=address,undefined','-fno-sanitize-recover=all',
         str(source/'VirtualTouchTests.cpp'),'-o',str(virtualTouchTest)])
    run([str(virtualTouchTest)])
    objects=[]
    for name in ('VoodooI2CHIDDevice','TouchAdapter','VirtualTouch','TrackpadTouch','NativePen','NativeTouch','Module'):
        extra=['-Wall','-Wextra','-Werror','-Wno-unused-parameter'] if name=='VirtualTouch' else []
        obj=output/(name+'.o');run(flags+extra+['-c',str(source/(name+'.cpp')),'-o',str(obj)]);objects.append(str(obj))
    contents=output/'BigSurfI2CHID.kext/Contents';(contents/'MacOS').mkdir(parents=True)
    binary=contents/'MacOS/BigSurfI2CHID'
    run(['xcrun','clang++','-target','x86_64-apple-macos11.0','-nostdlib','-Wl,-kext','-Wl,-static',
         '-Wl,-undefined,dynamic_lookup',*objects,str(deps/'MacKernelSDK/Library/x86_64/libkmod.a'),'-o',str(binary)])
    info=plistlib.loads((source/'Info.plist').read_bytes())
    (contents/'Info.plist').write_bytes(plistlib.dumps(info))
    run(['lipo',str(binary),'-verify_arch','x86_64'])
    run(['plutil','-lint',str(contents/'Info.plist')])
    imports=subprocess.check_output(['nm','-u',str(binary)],text=True,env=env)
    (output/'imports.txt').write_text(imports)
    exports={line.split()[-1] for line in subprocess.check_output(['nm','-gU',str(args.i2c_binary)],text=True,env=env).splitlines() if line.split()}
    needed={line.split()[-1] for line in imports.splitlines() if 'VoodooI2C' in line}
    if needed-exports:raise SystemExit('I2C symbols missing: '+repr(sorted(needed-exports)))
    inputSource=output/'sources/VoodooInput'
    shutil.copytree(deps/'VoodooInput',inputSource)
    run(['patch','-p1','-F','0','--forward','--batch','-d',str(inputSource),'-i',str(patch)])
    patched={str(p.relative_to(output)):digest(p) for p in inputSource.rglob('*') if p.is_file()}
    inputObjects=[]
    inputFlags=flags+['-I',str(inputSource/'VoodooInput')]
    for i,path in enumerate([*sorted((inputSource/'VoodooInput').rglob('*.cpp')),source/'VoodooInputModule.cpp']):
        obj=output/('input-'+str(i)+'.o');run(inputFlags+['-c',str(path),'-o',str(obj)]);inputObjects.append(str(obj))
    inputContents=output/'VoodooInput.kext/Contents';(inputContents/'MacOS').mkdir(parents=True)
    inputBinary=inputContents/'MacOS/VoodooInput'
    run(['xcrun','clang++','-target','x86_64-apple-macos11.0','-nostdlib','-Wl,-kext','-Wl,-static',
         '-Wl,-undefined,dynamic_lookup',*inputObjects,str(deps/'MacKernelSDK/Library/x86_64/libkmod.a'),'-o',str(inputBinary)])
    replacements={'$(DEVELOPMENT_LANGUAGE)':'en','$(EXECUTABLE_NAME)':'VoodooInput','$(PRODUCT_NAME)':'VoodooInput',
        '$(PRODUCT_BUNDLE_IDENTIFIER)':'as.acidanthera.voodoo.driver.VoodooInput','$(MODULE_VERSION)':'1.2','$(CURRENT_PROJECT_VERSION)':'1.2'}
    def expand(value):
        if isinstance(value,str):
            for old,new in replacements.items():value=value.replace(old,new)
        elif isinstance(value,dict):value={k:expand(v) for k,v in value.items()}
        elif isinstance(value,list):value=[expand(v) for v in value]
        return value
    inputInfo=expand(plistlib.loads((inputSource/'VoodooInput/Info.plist').read_bytes()))
    inputInfo['BigSurfOptionalTrackpoint']=True
    (inputContents/'Info.plist').write_bytes(plistlib.dumps(inputInfo))
    run(['lipo',str(inputBinary),'-verify_arch','x86_64']);run(['plutil','-lint',str(inputContents/'Info.plist')])
    helper=output/'bigsurf-pen-session'
    helperFlags=['xcrun','clang++','-std=c++14','-fblocks','-Wall','-Wextra','-Werror','-framework','IOKit','-framework','ApplicationServices']
    run(helperFlags+['-target','x86_64-apple-macos11.0',str(source/'Session/PenSession.cpp'),'-o',str(helper)])
    run(['codesign','--force','--sign','-','--identifier','org.bigsurf.pen-session','-r=designated => identifier "org.bigsurf.pen-session"',str(helper)])
    hostTest=output/'pen-session-host-test'
    run(helperFlags+[str(source/'Session/PenSession.cpp'),'-o',str(hostTest)])
    run([str(hostTest),'--self-test'])
    appkitTest=output/'pen-appkit-tests'
    run(helperFlags+['-framework','AppKit',str(source/'Session/PenAppKitTests.mm'),'-o',str(appkitTest)])
    run([str(appkitTest)])
    receiverFlags=['xcrun','clang++','-std=c++17','-fobjc-arc','-Wall','-Wextra','-Werror',
                   '-Wno-deprecated-declarations','-framework','AppKit','-framework','Foundation']
    # #78 the receiver is an application bundle: LaunchServices gives a running process a bundle identifier
    # (NSRunningApplication.bundleIdentifier, which the touch agent's raw-app list matches) only from a bundle,
    # not from an Info.plist embedded in a bare executable.
    receiverPlist=source/'Session/TouchReceiver-Info.plist'
    run(['plutil','-lint',str(receiverPlist)])
    receiverInfo=plistlib.loads(receiverPlist.read_bytes())
    receiverId,receiverExe=receiverInfo['CFBundleIdentifier'],receiverInfo['CFBundleExecutable']
    if receiverId!='org.bigsurf.touch-receiver' or receiverExe!='bigsurf-touch-receiver' or receiverInfo['CFBundlePackageType']!='APPL':
        raise SystemExit('touch receiver Info.plist does not describe org.bigsurf.touch-receiver')
    receiverApp=output/'BigSurfTouchReceiver.app'
    (receiverApp/'Contents/MacOS').mkdir(parents=True)
    shutil.copyfile(receiverPlist,receiverApp/'Contents/Info.plist')
    (receiverApp/'Contents/PkgInfo').write_bytes(b'APPL????')
    touchReceiver=receiverApp/'Contents/MacOS'/receiverExe
    run(receiverFlags+['-target','x86_64-apple-macos11.0',str(source/'Session/TouchReceiver.mm'),'-o',str(touchReceiver)])
    run(['lipo',str(touchReceiver),'-verify_arch','x86_64'])
    run(['codesign','--force','--sign','-','--timestamp=none','--identifier',receiverId,'-r=designated => identifier "'+receiverId+'"',str(receiverApp)])
    run(['codesign','--verify','--strict','--deep',str(receiverApp)])
    signed=subprocess.run(['codesign','-d','--verbose=2',str(receiverApp)],capture_output=True,text=True,env=env,check=True).stderr
    if ('Identifier='+receiverId not in signed.splitlines() or 'Format=app bundle with Mach-O thin (x86_64)' not in signed.splitlines()
            or 'Info.plist=not bound' in signed or 'Sealed Resources' not in signed):
        raise SystemExit('touch receiver is not signed as a sealed app bundle '+receiverId)
    requirement=subprocess.run(['codesign','-d','-r-',str(receiverApp)],capture_output=True,text=True,env=env,check=True).stdout
    if 'designated => identifier "'+receiverId+'"' not in requirement:raise SystemExit('touch receiver designated requirement: '+requirement)
    receiverFiles={p.relative_to(receiverApp).as_posix():digest(p) for p in sorted(receiverApp.rglob('*')) if p.is_file()}
    receiverTest=output/'touch-receiver-host-test'
    run(receiverFlags+[str(source/'Session/TouchReceiver.mm'),'-o',str(receiverTest)])
    run([str(receiverTest),'--self-test']) # No window, event posting, or TCC prompt.
    contactProbe=output/'bigsurf-contact-probe'
    run(helperFlags+['-target','x86_64-apple-macos11.0',str(source/'Session/ContactProbe.cpp'),'-o',str(contactProbe)])
    run(['codesign','--force','--sign','-','--identifier','org.bigsurf.contact-probe','-r=designated => identifier "org.bigsurf.contact-probe"',str(contactProbe)])
    run(['lipo',str(contactProbe),'-verify_arch','x86_64'])
    probeTest=output/'contact-probe-host-test'
    run(helperFlags+[str(source/'Session/ContactProbe.cpp'),'-o',str(probeTest)])
    run([str(probeTest),'--self-test']) # No HID query; live probing is an explicit operation.
    virtualTouchProbe=output/'bigsurf-virtual-touch-probe'
    run(helperFlags+['-target','x86_64-apple-macos11.0',str(source/'Session/VirtualTouchProbe.cpp'),'-o',str(virtualTouchProbe)])
    run(['codesign','--force','--sign','-','--identifier','org.bigsurf.virtual-touch-probe','-r=designated => identifier "org.bigsurf.virtual-touch-probe"',str(virtualTouchProbe)])
    run(['lipo',str(virtualTouchProbe),'-verify_arch','x86_64'])
    virtualTouchProbeTest=output/'virtual-touch-probe-host-test'
    run(helperFlags+[str(source/'Session/VirtualTouchProbe.cpp'),'-o',str(virtualTouchProbeTest)])
    run([str(virtualTouchProbeTest),'--self-test'])
    # #80 on-screen keyboard agent: policy host test, then the x86_64 agent.
    keyboard=ROOT/'userspace/BigSurfTouch'
    policyTest=output/'touch-keyboard-policy-test'
    run(['xcrun','swiftc','-swift-version','5','-parse-as-library',str(keyboard/'KeyboardPolicy.swift'),
         str(keyboard/'tests/KeyboardPolicyTests.swift'),'-o',str(policyTest)])
    run([str(policyTest)])
    # #79/#81 shell actions and VoiceOver profile policy.
    shellTest=output/'touch-shell-policy-test'
    run(['xcrun','swiftc','-swift-version','5','-parse-as-library',str(keyboard/'ShellPolicy.swift'),
         str(keyboard/'tests/ShellPolicyTests.swift'),'-o',str(shellTest)])
    run([str(shellTest)])
    # #821/#823 Touch A5/A7 binding message word, action table, action vocabulary.
    bindingTest=output/'touch-binding-policy-test'
    run(['xcrun','swiftc','-swift-version','5','-parse-as-library',str(keyboard/'ShellPolicy.swift'),str(keyboard/'BindingPolicy.swift'),str(keyboard/'SystemLayout.swift'),
         str(keyboard/'tests/BindingPolicyTests.swift'),'-o',str(bindingTest)])
    run([str(bindingTest)])
    # #919 Slim Pen BLE top-button gesture and evidence-selection policy.
    penButtonTest=output/'pen-button-policy-test'
    run(['xcrun','swiftc','-swift-version','5','-parse-as-library',str(keyboard/'PenButtonPolicy.swift'),
         str(keyboard/'tests/PenButtonPolicyTests.swift'),'-o',str(penButtonTest)])
    run([str(penButtonTest)])
    penAgentTest=output/'pen-button-agent-test'
    run(['xcrun','swiftc','-swift-version','5','-parse-as-library',str(keyboard/'PenButtonPolicy.swift'),
         str(keyboard/'PenButtonAgent.swift'),str(keyboard/'tests/PenButtonAgentTests.swift'),
         '-framework','AppKit','-framework','IOKit','-o',str(penAgentTest)])
    run([str(penAgentTest)])
    penActionTest=output/'pen-button-action-channel-test'
    run(['xcrun','swiftc','-swift-version','5','-parse-as-library',str(keyboard/'ShellPolicy.swift'),
         str(keyboard/'BindingPolicy.swift'),str(keyboard/'SystemLayout.swift'),str(keyboard/'PenButtonPolicy.swift'),
         str(keyboard/'PenButtonActionChannel.swift'),str(keyboard/'tests/PenButtonActionChannelTests.swift'),'-o',str(penActionTest)])
    run([str(penActionTest)])
    # #853 scroll direction per device kind: classification, inversion, CGEvent field writes.
    scrollTest=output/'touch-scroll-policy-test'
    run(['xcrun','swiftc','-swift-version','5','-parse-as-library',str(keyboard/'ScrollDirection.swift'),
         str(keyboard/'tests/ScrollPolicyTests.swift'),'-o',str(scrollTest)])
    run([str(scrollTest)])
    # #906 panel refresh rate plan: stored values, rates at the current size, mode choice, unavailable.
    panelTest=output/'touch-panel-refresh-test'
    run(['xcrun','swiftc','-swift-version','5','-parse-as-library',str(keyboard/'PanelRefresh.swift'),
         str(keyboard/'tests/PanelRefreshTests.swift'),'-o',str(panelTest)])
    run([str(panelTest)])
    # Ace S10 frame meter arithmetic: flip readings, interval statistics, period buckets, the app words.
    meterTest=output/'touch-frame-meter-test'
    run(['xcrun','swiftc','-swift-version','5','-parse-as-library',str(keyboard/'FrameMeterCore.swift'),
         str(keyboard/'tests/FrameMeterTests.swift'),'-o',str(meterTest)])
    run([str(meterTest)])
    touchKeyboard=output/'bigsurf-touch-keyboard'
    run(['xcrun','swiftc','-swift-version','5','-O','-target','x86_64-apple-macos26.0',str(keyboard/'KeyboardPolicy.swift'),
         str(keyboard/'ShellPolicy.swift'),str(keyboard/'BindingPolicy.swift'),str(keyboard/'SystemLayout.swift'),str(keyboard/'PenButtonPolicy.swift'),str(keyboard/'PenButtonActionChannel.swift'),str(keyboard/'PenButtonAgent.swift'),str(keyboard/'ShellAgent.swift'),str(keyboard/'BindingActions.swift'),str(keyboard/'ScrollDirection.swift'),str(keyboard/'PanelRefresh.swift'),str(keyboard/'FrameMeterCore.swift'),str(keyboard/'FrameMeter.swift'),str(keyboard/'main.swift'),'-o',str(touchKeyboard)])
    run(['codesign','--force','--sign','-','--identifier','org.bigsurf.touch-keyboard','-r=designated => identifier "org.bigsurf.touch-keyboard"',str(touchKeyboard)])
    run(['lipo',str(touchKeyboard),'-verify_arch','x86_64'])
    abi=runpy.run_path(str(ROOT/'drivers/LPSS/build/hid_sdk.py'))['imports']
    checked={name:abi(path,args.kernel_collection,[args.i2c_binary]) for name,path in [('I2CHID',binary),('VoodooInput',inputBinary)]}
    (output/'target-imports.json').write_text(json.dumps(checked,indent=2)+'\n')
    # OpenCore repoints a vtable symbol for the whole kext (#288): refuse any.
    if not runpy.run_path(str(ROOT/'tools/kext_vtable_alias.py'))['check']([contents.parent,inputContents.parent],args.kdk,[args.i2c_binary]):
        raise SystemExit('vtable alias guard failed (tools/kext_vtable_alias.py)')
    verify(deps/'VoodooInput.tar.gz',deps/'VoodooInput')
    if patched!={str(p.relative_to(output)):digest(p) for p in inputSource.rglob('*') if p.is_file()}:raise SystemExit('patched build inputs changed')
    verify(archive,deps/'MacKernelSDK')
    if before!=snapshot():raise SystemExit('inputs changed during build')
    (output/'manifest.json').write_text(json.dumps(dict(inputs=before,commands=commands,sdk=sdkpin,
        input_pin=inputpin,patched_sources=patched,voodooinput_sha256=digest(inputBinary),voodooinput_plist_sha256=digest(inputContents/'Info.plist'),helper_sha256=digest(helper),
        touch_receiver_sha256=digest(touchReceiver),touch_receiver_app=receiverFiles,contact_probe_sha256=digest(contactProbe),virtual_touch_probe_sha256=digest(virtualTouchProbe),touch_keyboard_sha256=digest(touchKeyboard),
        binary_sha256=digest(binary),plist_sha256=digest(contents/'Info.plist')),indent=2)+'\n')
    toolchain_module.record(output, toolchain)
    print(binary)
if __name__=='__main__': main()
