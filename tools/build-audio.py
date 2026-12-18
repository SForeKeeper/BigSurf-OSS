#!/usr/bin/env python3
"""Build org.bigsurf.Audio (Audio A2-A5, #615) from drivers/Audio with the pinned MacKernelSDK. python3 -I.

One source tree, two variants (--variant):
  esp    (default) links only Boot Kernel Collection families (IOPCIFamily, IOACPIFamily and the kpi bundles), so
         OpenCore injects it like the LPSS and SAM kexts; validate_info refuses any other library, which an injected
         kext cannot link. Every stage runs; A4 (bigsurfaudio=4) runs its 2 s self-test capture and publishes no
         audio device.
  auxkc  also links IOAudioFamily (AudioEngine.cpp, -DBIGSURF_AUDIO_IOAUDIO=1): A4 then publishes an input-only
         IOAudioDevice; A7 and A8 (bigsurfaudio=7, 8) run only in this variant (the esp build declines them in probe)
         and publish the output and input device. IOAudioFamily is not in the Boot KC, so this build lives in the Auxiliary Kernel Collection
         (tools/stage-auxkc.py --profile audio; tools/bigsurf.py install audio picks the path from the Info.plist).
The bundle is inert unless the machine boots with bigsurfaudio=N, where N selects the stage (STAGES; the steps of
each are drivers/Audio/Stages.hpp).

The developer directory (Xcode or the Command Line Tools) must meet config/toolchain.json (tools/toolchain.py);
its facts go to toolchain.json beside the build."""
import argparse
import hashlib
import json
import plistlib
import re
import subprocess
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]
SOURCE = ROOT / 'drivers/Audio'
OBJECTS = ['AcpiProperties.cpp', 'HdaController.cpp', 'SoundWire.cpp', 'Rt1320.cpp', 'SdwStream.cpp', 'HdaStream.cpp',
           'Capture.cpp', 'OutputStage.cpp', 'Speaker.cpp', 'Power.cpp', 'SofDsp.cpp', 'SofDrcLibrary.cpp',
           'SofCaptureTopology.cpp', 'SofMicDma.cpp', 'SofMicStream.cpp', 'SofPlaybackTopology.cpp',
           'SofPlaybackStream.cpp',
           'BigSurfAudio.cpp', 'Module.cpp']
VARIANT_OBJECTS = {'esp': [], 'auxkc': ['AudioEngine.cpp']}
VARIANT_DEFINES = {'esp': [], 'auxkc': ['-DBIGSURF_AUDIO_IOAUDIO=1']}
# Intel-signed IPC4 Lunar Lake image from refs/sof-bin v2.14.1.
SOF_FIRMWARE_SHA256 = 'e72726da2a91c7869e37ec02d280a4348c5600d25d158c2bfc1018fc6ef5a8b1'
SOF_DRC_SHA256 = 'bd7a59d37802d8acf6bc197c7004b6b25567c0cf955370089e86ada122373781'
SOF_MIC_TOPOLOGY_SHA256 = '84fe140d744030a433cddbd5c01e953b68b6112697e62013e9cdcb8f2ed96643'
SOF_SPEAKER_TOPOLOGY_SHA256 = 'b92f8736b0b3557c4030a3a82cd31d47a244589fa3b91ad8b3d4c469ebba27a7'
SOF_ASSETS = {
    'sof_firmware': ('sofFirmware', 'SofFirmware', 'sof-lnl.ri', SOF_FIRMWARE_SHA256),
    'sof_drc_library': ('sofDrcLibrary', 'SofDrcLibraryImage', 'drc.llext', SOF_DRC_SHA256),
    'sof_mic_topology': ('sofMicTopology', 'SofMicTopology', 'sof-sdca-mic-id4.tplg', SOF_MIC_TOPOLOGY_SHA256),
    'sof_speaker_topology': ('sofSpeakerTopology', 'SofSpeakerTopology', 'sof-sdca-1amp-id2.tplg',
                             SOF_SPEAKER_TOPOLOGY_SHA256),
}
SOF_CAPTURE_ASSETS = ('sof_firmware', 'sof_drc_library', 'sof_mic_topology')
SOF_STAGE = 9
IOAUDIO = 'com.apple.iokit.IOAudioFamily'
IOAUDIO_VERSION = '1.0.0'   # IOAudioFamily 740.1 (KDK 25G241) has OSBundleCompatibleVersion 1.0
# bigsurfaudio=N selects stage N's steps (drivers/Audio/Stages.hpp); other values decline in probe.
STAGES = {1: 'Audio A2: controller reset and SoundWire link discovery',
          2: 'Audio A3: link 0 power-up, enumeration and RT1320 identity',
          3: 'Audio A5: amplifier init table written, left muted in PS3',
          4: 'Audio A4: microphone capture (A2, A3, the A5 amplifier table left muted in PS3, then the SmartMic '
             'table, DP8/DP10, HDA stream; no speaker step)',
          6: 'Audio A6: the DP1 speaker path armed and muted; one 2 s 1 kHz tone, measured by the A4 capture, per '
             'administrator command (tools/surface.py audio-tone --owner-present); nothing plays at start',
          7: 'Audio A7: IOAudioDevice with the speaker output engine (FU21 up to the ceiling of the kext, -30 dB at start) and the capture engine, '
             'volume and mute controls (auxkc only)',
          8: 'Audio A8: A7 plus the power-down before sleep/hibernation/shutdown and the re-initialisation on '
             'restore (auxkc only)',
          SOF_STAGE: 'Audio DSP: silent Lunar Lake SOF firmware boot and IPC4 readiness (requires --sof-firmware)',
          10: 'Audio DSP: persistent IPC4 firmware and signed capture DRC load, with no PCM routes',
          11: 'Audio DSP: bounded PCM4 SmartMic capture with the amplifier muted in PS3',
          12: 'Audio DSP: zero-filled PCM2 DSP host and link DMA with the amplifier muted in PS3',
          13: 'Audio DSP: one authorized PCM2 cue with overlapping PCM4 capture',
          14: 'Audio DSP: persistent Core Audio microphone and an idle-only PCM2 cue (AuxKC only)',
          15: 'Audio DSP: normal Core Audio duplex, capped output follows Core Audio mute (AuxKC only)'}
# Families an OpenCore-injected kext may link: Boot KC members only.
BOOT_KC_LIBRARIES = {'com.apple.iokit.IOPCIFamily', 'com.apple.iokit.IOACPIFamily', 'com.apple.kpi.iokit',
                     'com.apple.kpi.libkern', 'com.apple.kpi.mach', 'com.apple.kpi.unsupported', 'com.apple.kpi.bsd'}
# IOAudioFamily 740.1 (KDK 25G241) uses IOAudioEngine pad slots 15 and 16; the pinned MacKernelSDK header still declares
# them unused. Its IOAudioFamily.kext.dSYM gives the two virtuals: IOAudioEngine.h:400 calculateSampleTimeoutHiRes
# (vtable element 0x119, returns IOReturn; uint64_t, UInt32, IOAudioEnginePosition *, AbsoluteTime *) and :413
# useHiResSampleInterval (0x11a, returns IOReturn), right after getAttributeForConnection (0x118, slot 14) and before
# _RESERVEDIOAudioEngine17 (0x11b). The family exports those two names and pad slots 17-47 only, and AppleUSBAudio
# and AppleGFXHDA reference the two names. The auxkc build compiles against a copy of the header with the two
# declarations in place of the pad slots, so its vtables bind to the family's exports like Apple's subclasses do.
# Where each library a build may declare exports its symbols in the KDK payload (config/inputs.lock kdk-25G241). The
# kpi bundles are symbol sets: their undefined/indirect entries are the exports (nm -g); the families are real
# binaries (nm -gU). Every undefined symbol of the kext must be exported by a declared library.
DEFAULT_KDK = ROOT / 'build/kdk-25G241-expanded/KDK.pkg/Payload'
KDK_EXPORTS = {
    'com.apple.kpi.iokit': ('System/Library/Extensions/System.kext/PlugIns/IOKit.kext/IOKit', True),
    'com.apple.kpi.libkern': ('System/Library/Extensions/System.kext/PlugIns/Libkern.kext/Libkern', True),
    'com.apple.kpi.mach': ('System/Library/Extensions/System.kext/PlugIns/Mach.kext/Mach', True),
    'com.apple.kpi.unsupported': ('System/Library/Extensions/System.kext/PlugIns/Unsupported.kext/Unsupported', True),
    'com.apple.kpi.bsd': ('System/Library/Extensions/System.kext/PlugIns/BSDKernel.kext/BSDKernel', True),
    'com.apple.iokit.IOPCIFamily': ('System/Library/Extensions/IOPCIFamily.kext/Contents/MacOS/IOPCIFamily', False),
    'com.apple.iokit.IOACPIFamily': ('System/Library/Extensions/IOACPIFamily.kext/Contents/MacOS/IOACPIFamily', False),
    IOAUDIO: ('System/Library/Extensions/IOAudioFamily.kext/Contents/MacOS/IOAudioFamily', False),
}
IOAUDIO_ENGINE_HEADER = 'IOKit/audio/IOAudioEngine.h'
IOAUDIO_ENGINE_EDITS = [
    ('    virtual IOReturn getAttributeForConnection( SInt32 connectIndex, UInt32 attribute, uintptr_t * value  ) '
     'AVAILABLE_MAC_OS_X_VERSION_10_4_AND_LATER_BUT_DEPRECATED_IN_MAC_OS_X_VERSION_10_10;\n',
     '    virtual IOReturn getAttributeForConnection( SInt32 connectIndex, UInt32 attribute, uintptr_t * value  ) '
     'AVAILABLE_MAC_OS_X_VERSION_10_4_AND_LATER_BUT_DEPRECATED_IN_MAC_OS_X_VERSION_10_10;\n'
     '\n'
     '\t// BigSurf (tools/build-audio.py): slots 15 and 16 as IOAudioFamily 740.1 declares them.\n'
     '\t// OSMetaClassDeclareReservedUsed(IOAudioEngine, 15);\n'
     '    virtual IOReturn calculateSampleTimeoutHiRes( uint64_t sampleInterval, UInt32 numSamplesLeft, '
     'IOAudioEnginePosition * startingPosition, AbsoluteTime * sampleTimeout );\n'
     '\t// OSMetaClassDeclareReservedUsed(IOAudioEngine, 16);\n'
     '    virtual IOReturn useHiResSampleInterval( void );\n'),
    ('\tOSMetaClassDeclareReservedUnused(IOAudioEngine, 15);\n\tOSMetaClassDeclareReservedUnused(IOAudioEngine, 16);\n',
     '\tOSMetaClassDeclareReservedUsed(IOAudioEngine, 15);\n\tOSMetaClassDeclareReservedUsed(IOAudioEngine, 16);\n'),
]


def load_toolchain():
    """tools/toolchain.py, the shared kext toolchain profile (Repo R2, #828; config/toolchain.json)."""
    import importlib.util
    spec = importlib.util.spec_from_file_location('bigsurf_toolchain', ROOT / 'tools/toolchain.py')
    module = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(module)
    return module


def overlay_ioaudio_engine(sdk_headers, include_dir):
    """Write IOAUDIO_ENGINE_HEADER under INCLUDE_DIR: the SDK's copy with IOAUDIO_ENGINE_EDITS applied. Each anchor
    must occur exactly once, so an SDK whose header differs is refused instead of compiled into a shifted vtable."""
    text = (Path(sdk_headers) / IOAUDIO_ENGINE_HEADER).read_text()
    for old, new in IOAUDIO_ENGINE_EDITS:
        if text.count(old) != 1:
            raise ValueError(f'{IOAUDIO_ENGINE_HEADER}: expected one {old.strip()[:60]!r}')
        text = text.replace(old, new)
    out = Path(include_dir) / IOAUDIO_ENGINE_HEADER
    out.parent.mkdir(parents=True)
    out.write_text(text)
    return out


def nm(args, env=None):
    return set(subprocess.run(['xcrun', 'nm', '-arch', 'x86_64', *args], check=True, env=env, capture_output=True,
                              text=True).stdout.split())


def unresolved_symbols(undefined, libraries, kdk, env=None):
    """The names of UNDEFINED that no library of LIBRARIES exports in the KDK payload KDK (sorted); a library
    without a KDK_EXPORTS entry or a missing KDK file is a ValueError."""
    exports = set()
    for library in sorted(libraries):
        if library not in KDK_EXPORTS:
            raise ValueError(f'no KDK export source for {library}')
        relative, symbolset = KDK_EXPORTS[library]
        path = Path(kdk) / relative
        if not path.is_file():
            raise ValueError(f'{path} is missing (python3 -I tools/bigsurf.py fetch kdk-25G241)')
        exports |= nm(['-gj' if symbolset else '-gUj', str(path)], env)
    return sorted(set(undefined) - exports)


def variant_info(info, variant):
    """The Info.plist of VARIANT: the auxkc build adds IOAudioFamily to the source's Boot KC libraries."""
    out = dict(info)
    libraries = dict(info.get('OSBundleLibraries') or {})
    if variant == 'auxkc':
        libraries[IOAUDIO] = IOAUDIO_VERSION
    out['OSBundleLibraries'] = libraries
    return out


def validate_info(info, variant='esp'):
    """Refuse an Info.plist this build cannot ship: wrong bundle facts, a personality that is not one IOPCIDevice
    match on an 8-hex-digit IOPCIMatch list, a library outside the Boot KC (esp) or outside the Boot KC and
    IOAudioFamily (auxkc), or an auxkc build without IOAudioFamily."""
    for key, expected in [('CFBundlePackageType', 'KEXT'), ('CFBundleInfoDictionaryVersion', '6.0'),
                          ('CFBundleIdentifier', 'org.bigsurf.Audio'), ('CFBundleExecutable', 'BigSurfAudio')]:
        if info.get(key) != expected:
            raise ValueError(f'{key} must be {expected}')
    for key in ['CFBundleVersion', 'OSBundleCompatibleVersion']:
        value = info.get(key)
        if not isinstance(value, str) or not re.fullmatch(r'\d+\.\d+\.\d+', value):
            raise ValueError(f'{key} must be a version string')
    personalities = info.get('IOKitPersonalities') or {}
    if len(personalities) != 1:
        raise ValueError('exactly one personality')
    (personality,) = personalities.values()
    if personality.get('IOProviderClass') != 'IOPCIDevice' or personality.get('IOClass') != 'BigSurfAudioDriver':
        raise ValueError('the personality must put BigSurfAudioDriver on an IOPCIDevice')
    match = personality.get('IOPCIMatch')
    if not isinstance(match, str) or not re.fullmatch(r'0x[0-9a-fA-F]{8}( 0x[0-9a-fA-F]{8})*', match):
        raise ValueError('IOPCIMatch must be a list of 0xDDDDVVVV IDs')
    libraries = set(info.get('OSBundleLibraries') or {})
    if variant == 'auxkc':
        if IOAUDIO not in libraries:
            raise ValueError(f'the auxkc build links {IOAUDIO}')
        libraries.discard(IOAUDIO)
    extra = libraries - BOOT_KC_LIBRARIES
    if extra:
        raise ValueError(f'libraries outside the Boot KC cannot be injected: {sorted(extra)}' if variant == 'esp'
                         else f'libraries outside the Boot KC and {IOAUDIO}: {sorted(extra)}')


def read_sof_asset(path, kind):
    _, _, name, digest = SOF_ASSETS[kind]
    payload = path.read_bytes()
    if hashlib.sha256(payload).hexdigest() != digest:
        raise ValueError(f'{path} does not match the pinned Lunar Lake SOF asset {name}')
    return payload


def write_sof_provider(output, payload, kind='sof_firmware'):
    accessor, stem, filename, _ = SOF_ASSETS[kind]
    provider = output / (stem + '.cpp')
    symbol = 'bigsurf_' + kind
    declaration = ''
    body = '    size = 0;\n    return nullptr;\n'
    assembly = None
    if payload is not None:
        image = output / filename
        image.write_bytes(payload)
        assembly = output / (stem + 'Data.s')
        quoted_image = json.dumps(str(image.resolve()), ensure_ascii=False)
        assembly.write_text(
            '.section __TEXT,__const\n'
            '.p2align 4\n'
            f'.private_extern _{symbol}\n'
            f'_{symbol}:\n'
            f'.incbin {quoted_image}\n'
        )
        declaration = f'extern "C" const uint8_t {symbol}[];\n'
        body = f'    size = {len(payload)};\n    return {symbol};\n'
    provider.write_text(
        '#include <stddef.h>\n'
        '#include <stdint.h>\n'
        f'{declaration}'
        'namespace BigSurfAudio {\n'
        f'const uint8_t *{accessor}(size_t &size) {{\n'
        f'{body}'
        '}\n'
        '}\n'
    )
    return provider, assembly


def main():
    p = argparse.ArgumentParser()
    p.add_argument('--deps', type=Path, default=ROOT / 'build/typecover-deps')
    p.add_argument('--output', type=Path, required=True)
    p.add_argument('--variant', choices=sorted(VARIANT_OBJECTS), default='esp',
                   help='esp: Boot KC libraries only (OpenCore injects it); auxkc: also IOAudioFamily (A4 audio device)')
    p.add_argument('--sof-firmware', type=Path,
                   help='pinned Intel-signed Lunar Lake IPC4 sof-lnl.ri for the stage 9 firmware boot')
    p.add_argument('--sof-drc-library', type=Path, help='pinned Intel-signed Lunar Lake IPC4 drc.llext')
    p.add_argument('--sof-mic-topology', type=Path, help='pinned Lunar Lake IPC4 sof-sdca-mic-id4.tplg')
    p.add_argument('--sof-speaker-topology', type=Path, help='pinned Lunar Lake IPC4 sof-sdca-1amp-id2.tplg')
    p.add_argument('--kdk', type=Path, default=DEFAULT_KDK,
                   help='KDK payload; every undefined symbol must resolve against its declared libraries')
    p.add_argument('--developer-dir', help='developer directory, full Xcode or the Command Line Tools '
                   '(default: xcode-select -p); it must meet config/toolchain.json')
    p.add_argument('--diagnostics', action='store_true', help='Include lab stages and probes in an AuxKC build')
    a = p.parse_args()
    diagnostics = a.variant == 'esp' or a.diagnostics
    if a.output.exists():
        p.error('output must not exist')
    try:
        assets = {}
        for kind in SOF_ASSETS:
            path = getattr(a, kind)
            assets[kind] = read_sof_asset(path, kind) if path else None
    except (OSError, ValueError) as e:
        p.error(str(e))
    import runpy
    verify = runpy.run_path(str(ROOT / 'drivers/TypeCover/build/validation.py'))['verify_tree']
    lock = json.loads((ROOT / 'drivers/TypeCover/dependencies.json').read_text())
    dep = next(d for d in lock if d['name'] == 'MacKernelSDK')
    archive = a.deps / 'MacKernelSDK.tar.gz'
    if hashlib.sha256(archive.read_bytes()).hexdigest() != dep['sha256']:
        p.error('SDK archive hash mismatch')
    verify(archive, a.deps / 'MacKernelSDK')
    toolchain_module = load_toolchain()
    env, sdk, toolchain = toolchain_module.require(p, a.developer_dir)
    info = variant_info(plistlib.loads((SOURCE / 'Info.plist').read_bytes()), a.variant)
    try:
        validate_info(info, a.variant)
    except ValueError as e:
        p.error(f'Info.plist: {e}')
    subprocess.run(['/usr/bin/plutil', '-lint', str(SOURCE / 'Info.plist')], check=True)
    a.output.mkdir(parents=True)
    overlay = []
    if a.variant == 'auxkc':
        try:
            overlay = ['-I', str(overlay_ioaudio_engine(a.deps / 'MacKernelSDK/Headers', a.output / 'include')
                                 .parents[2])]
        except ValueError as e:
            p.error(str(e))
    common = ['xcrun', 'clang++', '-target', 'x86_64-apple-macos11.0', '-isysroot', sdk, '-std=gnu++14', '-fno-rtti',
              '-mkernel', '-fapple-kext', '-mno-red-zone', '-mcmodel=kernel', '-mno-sse', '-mno-sse2', '-mno-mmx',
              '-msoft-float', '-fno-vectorize', '-fno-slp-vectorize', '-O2', '-fvisibility=hidden', '-fno-common',
              '-fno-exceptions', '-fno-builtin', '-fno-asynchronous-unwind-tables', '-fno-stack-protector',
              '-nostdlib', '-nostdinc', '-Wall', '-Wextra', '-Werror', '-Wno-deprecated-declarations',
              '-Wno-deprecated-register', '-Wno-stdlibcxx-not-found', '-Wno-unused-parameter', '-DKERNEL',
              '-D_KERNEL', f'-DBIGSURF_AUDIO_DIAGNOSTICS={int(diagnostics)}', *VARIANT_DEFINES[a.variant], *overlay, '-I', str(a.deps / 'MacKernelSDK/Headers')]
    objects, commands = [], []
    generated = [write_sof_provider(a.output, data, kind) for kind, data in assets.items()]
    sources = [SOURCE / name for name in OBJECTS + VARIANT_OBJECTS[a.variant]]
    for source in [*sources, *(provider for provider, _ in generated)]:
        obj = a.output / (source.stem + '.o')
        cmd = common + ['-c', str(source), '-o', str(obj)]
        commands.append(cmd)
        subprocess.run(cmd, check=True, env=env)
        objects.append(str(obj))
    for _, assembly in generated:
        if assembly is None:
            continue
        obj = a.output / (assembly.stem + '.o')
        cmd = ['xcrun', 'clang', '-target', 'x86_64-apple-macos11.0', '-c', str(assembly), '-o', str(obj)]
        commands.append(cmd)
        subprocess.run(cmd, check=True, env=env)
        objects.append(str(obj))
    contents = a.output / 'BigSurfAudio.kext/Contents'
    (contents / 'MacOS').mkdir(parents=True)
    binary = contents / 'MacOS/BigSurfAudio'
    cmd = ['xcrun', 'clang++', '-target', 'x86_64-apple-macos11.0', '-nostdlib', '-Wl,-kext', '-Wl,-static',
           '-Wl,-undefined,dynamic_lookup', *objects, str(a.deps / 'MacKernelSDK/Library/x86_64/libkmod.a'),
           '-o', str(binary)]
    commands.append(cmd)
    subprocess.run(cmd, check=True, env=env)
    linked = binary.read_bytes()
    for kind, data in assets.items():
        if data is not None and linked.count(data) != 1:
            p.error(f'linked kext must contain exactly one unchanged {SOF_ASSETS[kind][2]}')
    (contents / 'Info.plist').write_bytes(plistlib.dumps(info))
    checks = [['/usr/bin/plutil', '-lint', str(contents / 'Info.plist')],
              ['xcrun', 'lipo', str(binary), '-verify_arch', 'x86_64']]
    for check in checks:
        subprocess.run(check, check=True, env=env)
    commands.extend(checks)
    undefined = subprocess.run(['xcrun', 'nm', '-u', str(binary)], check=True, env=env, capture_output=True,
                               text=True).stdout.split()
    try:
        missing = unresolved_symbols(undefined, info['OSBundleLibraries'], a.kdk, env)
    except ValueError as e:
        p.error(f'symbol check: {e}')
    if missing:
        p.error(f'{len(missing)} undefined symbols resolve against no declared library in {a.kdk}: '
                + ', '.join(missing))
    digest = lambda f: hashlib.sha256(f.read_bytes()).hexdigest()
    evidence = {'sdk': dep, 'variant': a.variant, 'diagnostics': diagnostics, 'libraries': info['OSBundleLibraries'], 'commands': commands,
                'undefined_symbols': undefined, 'unresolved_symbols': [],
                'kdk': str(a.kdk), 'kdk_exports': {lib: KDK_EXPORTS[lib][0] for lib in sorted(info['OSBundleLibraries'])},
                'sources': {str(f.relative_to(ROOT)): digest(f) for f in sorted(SOURCE.glob('*')) if f.is_file()},
                'binary_sha256': digest(binary),
                'header_overlay': {IOAUDIO_ENGINE_HEADER: digest(a.output / 'include' / IOAUDIO_ENGINE_HEADER)}
                if overlay else {},
                **{kind: {'sha256': SOF_ASSETS[kind][3], 'size': len(data)} if data is not None else None
                   for kind, data in assets.items()},
                'boot_arg': {f'bigsurfaudio={n}': stage for n, stage in STAGES.items()
                             if (diagnostics or n == 15) and (n < SOF_STAGE or (n == SOF_STAGE and assets['sof_firmware'] is not None)
                             or (10 <= n <= 11 and all(assets[kind] is not None for kind in SOF_CAPTURE_ASSETS))
                             or (n in (12, 13) and all(data is not None for data in assets.values()))
                             or (n in (14, 15) and a.variant == 'auxkc' and
                                 all(data is not None for data in assets.values())))}}
    (a.output / 'build.json').write_text(json.dumps(evidence, indent=2) + '\n')
    toolchain_module.record(a.output, toolchain)
    print(contents.parent)


if __name__ == '__main__':
    main()
