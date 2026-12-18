#!/usr/bin/env python3
"""Build the independent BE201 Ethernet/net80211 runtime; never install or load it.

Takes any developer directory (full Xcode or the Command Line Tools) meeting config/toolchain.json
(tools/toolchain.py, recorded in toolchain.json; #864 Repo R5b). The itlwm stack comes from --deps (a
tools/fetch-be201-wifi-deps.py directory) or, with --itlwm-ref, from the Git objects of the refs.lock checkout
refs/itlwm, written to OUTPUT/deps and checked the same way.
"""
import argparse
import hashlib
import importlib.util
import json
from pathlib import Path
import plistlib
import runpy
import subprocess

ROOT = Path(__file__).resolve().parent.parent
NETWORK_HEADER_SHA256 = 'fb8e082ab699c1cda677f006bbf3dc01f9839c9e46a4be1aa50694cdc32ab861'
NETWORK_OVERLAY_SHA256 = 'b5d98c8d15b92683b709bd11ecc85f9ee065cc87e5fcafab73b29e972b339a9e'


def network_header_overlay(sdk, output):
    """Correct six inherited slots using exact25G241 native DWARF declarations.

    Keep __PRIVATE_SPI__ unset; expose only the proven replacements at their
    original slots. Shared verified SDK files are never modified.
    """
    relative = Path('IOKit/network/IONetworkController.h')
    original = (sdk/'Headers'/relative).read_bytes()
    if hashlib.sha256(original).hexdigest() != NETWORK_HEADER_SHA256:
        raise SystemExit('Unexpected networking declaration input')
    text = original.decode()
    anchor = 'class IONetworkController : public IOService'
    if text.count(anchor) != 1:
        raise SystemExit('Unexpected networking class declaration cardinality')
    text = text.replace(anchor, 'struct IOMbufQueue;\n\n'+anchor)
    slots = {
        2: 'public: virtual IOReturn outputStart(IONetworkInterface*, IOOptionBits);',
        3: 'virtual IOReturn setInputPacketPollingEnable(IONetworkInterface*, bool);',
        4: 'virtual void pollInputPackets(IONetworkInterface*, uint32_t, IOMbufQueue*, void*);',
        5: 'virtual IOReturn networkInterfaceNotification(IONetworkInterface*, uint32_t, void*);',
        6: 'public: virtual mbuf_t allocatePacketNoWait(UInt32);',
        7: 'virtual IOReturn setHardwareAssists(UInt32, UInt32);',
    }
    for slot, declaration in slots.items():
        old = f'OSMetaClassDeclareReservedUnused( IONetworkController,  {slot});'
        if text.count(old) != (2 if slot == 5 else 1):
            raise SystemExit(f'Unexpected networking reserved-slot {slot} cardinality')
        text = text.replace(old, declaration)
    encoded = text.encode()
    if hashlib.sha256(encoded).hexdigest() != NETWORK_OVERLAY_SHA256:
        raise SystemExit('Networking overlay differs from reviewed25G241 recipe')
    destination = output/'sdk-overlay'/relative
    destination.parent.mkdir(parents=True, exist_ok=True)
    destination.write_bytes(encoded)
    provenance = {'target': '25G241 x86_64', 'family_uuid': '0E40B82F-4995-3F34-9955-EC28B68057A2',
                  'source_sha256': NETWORK_HEADER_SHA256, 'overlay_sha256': NETWORK_OVERLAY_SHA256,
                  'mechanism': 'six exact inherited-slot declarations; __PRIVATE_SPI__ unset',
                  'slots': slots}
    (output/'network-abi-provenance.json').write_text(json.dumps(provenance, indent=2)+'\n')
    return output/'sdk-overlay'


def load_toolchain():
    """tools/toolchain.py, the shared kext toolchain profile (Repo R2, #828; R5b, #864)."""
    spec = importlib.util.spec_from_file_location('bigsurf_toolchain', ROOT/'tools/toolchain.py')
    module = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(module)
    return module


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--output', type=Path, required=True)
    source_group = parser.add_mutually_exclusive_group()
    source_group.add_argument('--deps', type=Path, default=ROOT/'build/be201-wifi-deps')
    source_group.add_argument('--itlwm-ref', type=Path, metavar='DIR',
                              help='take the pinned itlwm tree from this refs.lock checkout into OUTPUT/deps')
    parser.add_argument('--developer-dir',
                        help='developer directory, full Xcode or the Command Line Tools (default: xcode-select -p); it must meet config/toolchain.json')
    parser.add_argument('--sdk', default='macosx',
                        help='xcrun SDK name or path (default: macosx, e.g. macosx26.5); must meet config/toolchain.json')
    args = parser.parse_args()
    toolchain = load_toolchain()
    environment, sdkroot, found = toolchain.require(parser, args.developer_dir, sdk=args.sdk)
    dependency = runpy.run_path(str(ROOT/'tools/fetch-be201-wifi-deps.py'))
    if args.itlwm_ref:
        args.output.mkdir(parents=True, exist_ok=False)
        args.deps = dependency['from_ref'](args.itlwm_ref, args.output/'deps')
    elif not (args.deps/'git-tree.json').is_file():
        parser.error(f'{args.deps} holds no fetched itlwm tree: run tools/fetch-be201-wifi-deps.py or pass --itlwm-ref')
    entries = dependency['verify_tree'](json.loads((args.deps/'git-tree.json').read_text()))
    selected = {p: e for p, e in entries.items() if e['type']=='blob' and dependency['selected'](p)}
    for name, entry in selected.items():
        path = args.deps/name
        if not path.is_file() or path.is_symlink():
            raise SystemExit(f'Missing/untrusted selected dependency: {name}')
        data = path.read_bytes()
        if hashlib.sha1(b'blob '+str(len(data)).encode()+b'\0'+data).hexdigest()!=entry['sha']:
            raise SystemExit(f'Changed dependency: {name}')
    diagnostic = runpy.run_path(str(ROOT/'tools/build-be201.py'))
    diagnostic['verify_sdk']()
    sdk = diagnostic['SDK']
    source = ROOT/'kexts/BigSurfWiFi'
    if not args.itlwm_ref:
        args.output.mkdir(parents=True,exist_ok=False)
    overlay = network_header_overlay(sdk, args.output)
    objects=args.output/'objects';objects.mkdir()
    bundle=args.output/'BigSurfWiFi.kext/Contents';(bundle/'MacOS').mkdir(parents=True)
    info=plistlib.loads((source/'Info.plist').read_bytes())
    resources=bundle/'Resources';resources.mkdir()
    personality=info['IOKitPersonalities']['BE201']
    for property_name, relative in diagnostic['FIRMWARE']['WiFi'].items():
        data=diagnostic['pinned_firmware_file'](relative);personality[property_name]=data
        personality[property_name+'SHA256']=hashlib.sha256(data).hexdigest()
    (resources/'LICENCE.iwlwifi_firmware').write_bytes(diagnostic['pinned_firmware_file']('LICENSES/LICENCE.iwlwifi_firmware'))
    if (args.deps/'LICENSE').is_file():
        (resources/'COPYING.itlwm').write_bytes((args.deps/'LICENSE').read_bytes())
    flags=['xcrun','clang++','-x','c++','-target','x86_64-apple-macos11.0','-isysroot',sdkroot,
           '-std=gnu++14','-mkernel','-fapple-kext','-fno-rtti','-fno-exceptions','-mno-red-zone','-mcmodel=kernel',
           '-mno-sse','-mno-sse2','-mno-mmx','-msoft-float','-fno-vectorize','-fno-slp-vectorize',
           '-fno-builtin','-fno-stack-protector','-fno-asynchronous-unwind-tables','-nostdlib','-O2','-g',
           '-Wall','-Wextra',*toolchain.KEXT_FRAME_FLAGS,'-Wno-unused-parameter','-Wno-deprecated-register','-DKERNEL','-D_KERNEL',
           '-D__APPLE__','-D__MACH__','-DIEEE80211_STA_ONLY','-DNBPFILTER=0',
           '-include',str(source/'src/Prefix.hpp'),'-I',str(overlay),'-I',str(sdk/'Headers'),'-I',str(source/'src'),
           '-I',str(args.deps/'itl80211/openbsd'),'-I',str(args.deps/'itl80211'),
           '-I',str(args.deps/'itl80211/linux'),'-I',str(args.deps/'include')]
    owned=sorted((source/'src').glob('*.cpp'))
    replaced={'itl80211/openbsd/net80211/CTimeout.cpp','itl80211/openbsd/net80211/timeout.c'}
    stack=[args.deps/p for p in sorted(selected) if p.startswith('itl80211/') and
           Path(p).suffix in ('.c','.cpp') and p not in replaced]
    provenance=[{'source':str(path),'sha256':hashlib.sha256(path.read_bytes()).hexdigest()}
                for path in sorted((source/'src').iterdir()) if path.suffix in ('.hpp','.h')]
    common=ROOT/'kexts/CNViTopReset.hpp'
    provenance.append({'source':str(common),'sha256':hashlib.sha256(common.read_bytes()).hexdigest()})
    built=[]
    for index, path in enumerate(owned+stack):
        obj=objects/(str(index)+'-'+path.stem+'.o')
        compile_path=path
        if path.name == 'ieee80211_node.c':
            # Input already passed immutable Git blob verification. Preserve all
            # stack state/cleanup; only replace host per-channel scan scheduling.
            original=path.read_text()
            start=original.index('void\nieee80211_next_scan(struct _ifnet *ifp)\n{')
            end=original.index('\n}\n',start)+3
            replacement=('extern void bigsurf_firmware_scan_next(struct ieee80211com *);\n'
                         'void\nieee80211_next_scan(struct _ifnet *ifp)\n{\n'
                         '    bigsurf_firmware_scan_next((struct ieee80211com *)ifp);\n}\n')
            compile_path=args.output/'ieee80211_node.c'
            compile_path.write_text(original[:start]+replacement+original[end:])
            provenance.append({'source':str(compile_path), 'sha256':hashlib.sha256(compile_path.read_bytes()).hexdigest(),
                               'adaptation':'firmware scan scheduling; original input recorded separately'})
        subprocess.run(flags+['-c',str(compile_path),'-o',str(obj)],env=environment,check=True)
        built.append(str(obj));provenance.append({'source':str(path),'sha256':hashlib.sha256(path.read_bytes()).hexdigest()})
    binary=bundle/'MacOS/BigSurfWiFi'
    subprocess.run(['xcrun','clang++','-target','x86_64-apple-macos11.0','-isysroot',sdkroot,'-nostdlib',
                    '-Wl,-kext','-Wl,-static','-Wl,-undefined,dynamic_lookup',
                    *built,str(sdk/'Library/x86_64/libkmod.a'),'-o',str(binary)],env=environment,check=True)
    toolchain.check_kext_imports(binary, environment)
    (bundle/'Info.plist').write_bytes(plistlib.dumps(info))
    (resources/'build-provenance.json').write_text(json.dumps({'itlwm_commit':dependency['COMMIT'],
        'itlwm_tree':dependency['TREE'],'linux_firmware_commit':diagnostic['FIRMWARE_COMMIT'],
        'network_overlay_sha256': NETWORK_OVERLAY_SHA256,'replaced_stack_sources': sorted(replaced),
        'sources':provenance},indent=2)+'\n')
    subprocess.run(['plutil','-lint',str(bundle/'Info.plist')],check=True)
    toolchain.record(args.output, found)
    print(bundle.parent)


if __name__=='__main__':
    main()
