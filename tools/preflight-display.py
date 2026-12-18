#!/usr/bin/env python3
"""Offline identity and undefined-KPI audit; never loads or installs the candidate."""
import argparse
import hashlib
import importlib.util
import json
from pathlib import Path
import plistlib
import runpy
import subprocess

ROOT = Path(__file__).resolve().parents[1]
SOURCE = ROOT / 'drivers/Display'
DEFAULT_KDK = ROOT / 'build/kdk-25G241-expanded/KDK.pkg/Payload'
DEFAULT_DEPS = ROOT / 'build/typecover-deps'


def digest(path):
    with path.open('rb') as stream:
        hasher = hashlib.sha256()
        for block in iter(lambda: stream.read(1024 * 1024), b''):
            hasher.update(block)
    return hasher.hexdigest()


def verify_inputs(deps, kdk):
    profile = json.loads((SOURCE / 'target-profile.json').read_text())
    archive = deps / 'MacKernelSDK.tar.gz'
    if digest(archive) != profile['sdk']['archive_sha256']:
        raise ValueError('pinned MacKernelSDK archive hash mismatch')
    # Existing repository-owned verifier compares every extracted file and link.
    verify = runpy.run_path(str(ROOT / 'drivers/TypeCover/build/validation.py'))['verify_tree']
    verify(archive, deps / 'MacKernelSDK')
    for relative, expected in profile['sdk']['headers'].items():
        if digest(deps / 'MacKernelSDK/Headers' / relative) != expected:
            raise ValueError('qualified header hash mismatch: ' + relative)
    for relative, expected in profile['kdk_files'].items():
        if digest(kdk / relative) != expected:
            raise ValueError('25G241 KDK identity mismatch: ' + relative)
    return profile


PROBE_PERSONALITY = 'BigSurf Lunar Lake Display Probe'
IDENTITY = {'CFBundlePackageType': 'KEXT', 'CFBundleVersion': '0.1.0',
            'CFBundleInfoDictionaryVersion': '6.0', 'OSBundleCompatibleVersion': '0.1.0'}
MATCH = {'IOProviderClass': 'IOPCIDevice', 'IOPCIPrimaryMatch': '0x64a08086', 'IOPCISecondaryMatch': '0x00931414'}
# #36 route 2 (R2-A): two bundles from the same sources.
#   framebuffer  org.bigsurf.Display, BigSurfFramebuffer : IOFramebuffer (#44; needs IOGraphicsFamily, so the
#                Auxiliary KC later: OpenCore cannot inject it, H1 "Vtable patching failed")
#   early        org.bigsurf.DisplayEarly, IOService classes only, Boot KC libraries only (OpenCore-injectable):
#                the #36 probe (BigSurfDisplayProbe) and the RAM-scanout core
BUNDLES = {
    'framebuffer': {'executable': 'BigSurfDisplay', 'identifier': 'org.bigsurf.Display',
                    'info': SOURCE / 'Info.plist', 'kext': 'BigSurfDisplay.kext'},
    'early': {'executable': 'BigSurfDisplayEarly', 'identifier': 'org.bigsurf.DisplayEarly',
              'info': SOURCE / 'early/Info.plist', 'kext': 'BigSurfDisplayEarly.kext'},
}
# Each early personality: its class, with its own IOMatchCategory beside IONDRV (never "IOFramebuffer").
EARLY_PERSONALITY = 'BigSurf Lunar Lake Display Early'   # #36 R2-B early RAM redirect (EarlyService.cpp)
EARLY_PERSONALITIES = {PROBE_PERSONALITY: 'BigSurfDisplayProbe', EARLY_PERSONALITY: 'BigSurfDisplayEarly'}
# T-BOOTKC (as tools/audit-xe.py, PLAN-ADDENDA A-HW1-1): OpenCore links an injected kext in the Boot KC. A
# library outside it gets a symbol-only kernel stub without vtables ("OCAK: com.apple.iokit.IOGraphicsFamily
# not in Boot KC, using kernel stub", H1 L1-opencore-injection.txt), so a subclass of one of its classes fails
# vtable patching and the kext is not injected. The Boot KC libraries are the KPI symbolsets and IOPCIFamily.
BOOT_KC_LIBRARIES = frozenset({'com.apple.iokit.IOPCIFamily', 'com.apple.kpi.iokit', 'com.apple.kpi.libkern',
                               'com.apple.kpi.mach', 'com.apple.kpi.unsupported'})
NOT_IN_BOOT_KC = ('com.apple.iokit.IOGraphicsFamily',)


def _identity(info, bundle):
    spec = BUNDLES[bundle]
    expected = dict(IDENTITY, CFBundleIdentifier=spec['identifier'], CFBundleExecutable=spec['executable'])
    for key, value in expected.items():
        if info.get(key) != value:
            raise ValueError('unexpected Info.plist ' + key)


def validate_info(info):
    """org.bigsurf.Display: exactly the BigSurfFramebuffer personality."""
    _identity(info, 'framebuffer')
    if set(info['IOKitPersonalities']) != {'BigSurf Lunar Lake Display'}:
        raise ValueError('unexpected personality')
    personality = info['IOKitPersonalities']['BigSurf Lunar Lake Display']
    for key, value in dict(MATCH, IOClass='BigSurfIntelFramebuffer', IOMatchCategory='IOFramebuffer',
                           IOProbeScore=21000).items():
        if personality.get(key) != value:
            raise ValueError('unsafe personality ' + key)


def validate_early_info(info):
    """org.bigsurf.DisplayEarly: only the known IOService personalities, each in its own match category, and
    only Boot KC libraries."""
    _identity(info, 'early')
    names = set(info['IOKitPersonalities'])
    if not names or not names <= set(EARLY_PERSONALITIES):
        raise ValueError('unexpected early personality')
    for name in names:
        cls = EARLY_PERSONALITIES[name]
        expected = dict(MATCH, CFBundleIdentifier=BUNDLES['early']['identifier'], IOClass=cls, IOMatchCategory=cls)
        if info['IOKitPersonalities'][name] != expected:
            raise ValueError('unsafe early personality ' + name)
    if set(info['OSBundleLibraries']) != BOOT_KC_LIBRARIES:
        raise ValueError('early bundle libraries must be exactly the Boot KC set')


VALIDATORS = {'framebuffer': validate_info, 'early': validate_early_info}


def symbols(binary, undefined, env, *, symbolset=False):
    flags = '-uj' if undefined else ('-gj' if symbolset else '-gUj')
    output = subprocess.check_output(['xcrun', 'nm', '-arch', 'x86_64', flags, str(binary)],
                                     text=True, env=env)
    return set(output.splitlines())


def audit_candidate(candidate, kdk, profile, env, bundle='framebuffer'):
    spec = BUNDLES[bundle]
    contents = candidate / 'Contents'
    info = plistlib.loads((contents / 'Info.plist').read_bytes())
    VALIDATORS[bundle](info)
    binary = contents / 'MacOS' / spec['executable']
    subprocess.run(['xcrun', 'lipo', str(binary), '-verify_arch', 'x86_64'], check=True, env=env)
    exports = set()
    libraries = info['OSBundleLibraries']
    allowed = set(profile['libraries']) if bundle == 'framebuffer' else set(profile['libraries']) & BOOT_KC_LIBRARIES
    if set(libraries) != allowed:
        raise ValueError('library set differs from qualified KPI audit')
    # These exact, hash-pinned System.kext files are KPI symbolsets. Their
    # undefined/indirect names declare exports; -gUj would wrongly remove them.
    # Real IOGraphicsFamily/IOPCIFamily binaries still use defined-only exports.
    symbolsets = {
        'com.apple.kpi.iokit': 'System/Library/Extensions/System.kext/PlugIns/IOKit.kext/IOKit',
        'com.apple.kpi.libkern': 'System/Library/Extensions/System.kext/PlugIns/Libkern.kext/Libkern',
        'com.apple.kpi.mach': 'System/Library/Extensions/System.kext/PlugIns/Mach.kext/Mach',
        'com.apple.kpi.unsupported': 'System/Library/Extensions/System.kext/PlugIns/Unsupported.kext/Unsupported',
    }

    def library_exports(library):
        relative = profile['libraries'][library]
        symbolset = library in symbolsets
        if symbolset and relative != symbolsets[library]:
            raise ValueError('unexpected KPI symbolset path: ' + library)
        if relative not in profile['kdk_files']:
            raise ValueError('unqualified library artifact: ' + relative)
        return symbols(kdk / relative, False, env, symbolset=symbolset)

    for library in libraries:
        exports.update(library_exports(library))
    unresolved = symbols(binary, True, env)
    forbidden = unresolved & {'_PE_current_console', '_PE_state'}
    if forbidden:
        raise ValueError('private console dependency: ' + ', '.join(sorted(forbidden)))
    missing = unresolved - exports
    if missing:
        raise ValueError('undefined symbols outside declared exact KDK KPIs: ' + ', '.join(sorted(missing)))
    report = {'candidate': str(candidate), 'bundle': bundle, 'binary_sha256': digest(binary),
              'undefined_symbols': sorted(unresolved), 'kpi_exports_checked': len(exports),
              'hardware_qualified': False, 'installation_performed': False}
    if bundle == 'early':
        # T-BOOTKC: declared libraries inside the Boot KC, and no import from a family outside it.
        outside = sorted(set(libraries) - BOOT_KC_LIBRARIES)
        foreign = {library: sorted(unresolved & library_exports(library)) for library in NOT_IN_BOOT_KC}
        foreign = {k: v for k, v in foreign.items() if v}
        if outside or foreign:
            raise ValueError('T-BOOTKC: ' + json.dumps({'declared_outside_boot_kc': outside,
                                                       'imports_from_non_boot_kc': foreign}))
        report['boot_kc'] = {'libraries': sorted(libraries), 'declared_outside_boot_kc': outside,
                             'imports_from_non_boot_kc': foreign, 'checked_families': list(NOT_IN_BOOT_KC),
                             'pass': True}
    return report


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--deps', type=Path, default=DEFAULT_DEPS)
    parser.add_argument('--kdk', type=Path, default=DEFAULT_KDK)
    parser.add_argument('--candidate', type=Path)
    parser.add_argument('--bundle', choices=tuple(BUNDLES), default='framebuffer')
    args = parser.parse_args()
    # #831: the developer directory the caller chose (DEVELOPER_DIR, as test-display.py passes it), else
    # xcode-select -p; tools/toolchain.py, config/toolchain.json 'kext'.
    spec = importlib.util.spec_from_file_location('bigsurf_toolchain', ROOT / 'tools/toolchain.py')
    toolchain = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(toolchain)
    env, _, _ = toolchain.require(parser)
    try:
        profile = verify_inputs(args.deps, args.kdk)
        for name, spec in BUNDLES.items():
            VALIDATORS[name](plistlib.loads(spec['info'].read_bytes()))
        report = audit_candidate(args.candidate, args.kdk, profile, env, args.bundle) if args.candidate else {
            'input_identity_verified': True, 'hardware_qualified': False}
    except (OSError, ValueError, KeyError, subprocess.CalledProcessError) as error:
        parser.exit(1, str(error) + '\n')
    print(json.dumps(report, indent=2))


if __name__ == '__main__':
    main()
