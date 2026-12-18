#!/usr/bin/env python3
"""Build an unloaded x86_64 BigSurfDisplay candidate against qualified headers/KDK.

--bundle framebuffer (default): org.bigsurf.Display, BigSurfFramebuffer : IOFramebuffer, build variant `adopt` (#44:
  adopts DisplayEarly's RAM scanout; IOGraphicsFamily, so the Auxiliary KC). Only the pure display core and the adopt
  rule: no GPU controller, no MMIO.
--bundle early: org.bigsurf.DisplayEarly, IOService classes only and Boot KC libraries only, so OpenCore can
  inject it (#36 route 2): the probe and the RAM-scanout core from the same sources; build variant `early`.

Toolchain (#831): --developer-dir, else DEVELOPER_DIR, else xcode-select -p; full Xcode or the Command Line Tools
meeting config/toolchain.json 'kext' (tools/toolchain.py), recorded in toolchain.json beside the bundle.
"""
import argparse
import importlib.util
import json
import os
from pathlib import Path
import plistlib
import re
import runpy
import subprocess

ROOT = Path(__file__).resolve().parents[1]


GPU = ['GpuController.cpp', 'GpuMemory.cpp', 'GpuBuffer.cpp', 'GpuRam.cpp', 'GpuDma.cpp', 'GpuRegisters.cpp',
       'GpuMmio.cpp', 'GpuService.cpp', 'GpuExercise.cpp']
# IOGraphicsFamily-free display core of the early bundle (the framebuffer takes only DisplayCore.cpp).
CORE = ['DisplayCore.cpp', 'LunarNative.cpp', 'C10Readout.cpp', 'InheritedPlane.cpp', 'InheritedPower.cpp',
        'InheritedFeatures.cpp', 'InheritedTiming.cpp', 'InheritedWatermarks.cpp', 'GlobalDdb.cpp',
        'LunarBandwidth.cpp', 'FlipQueuePause.cpp', 'DisplayIo.cpp', 'DisplayCoreOwner.cpp',
        'InheritedC10Owner.cpp', 'DisplayExclusion.cpp',
        'InheritedResources.cpp', 'InheritedPolicy.cpp', 'InheritedScanout.cpp', 'InheritedProbe.cpp',
        'InitialRamScanout.cpp', 'LinearWatermarks.cpp',
        'LinearPrefill.cpp', 'LunarClocks.cpp', 'RamAperture.cpp', 'RamHandoff.cpp', 'DisplayProbe.cpp',
        'TakeoverFallback.cpp']
# org.bigsurf.Display (#44): exactly these, in this order. The test-display.py source scan checks that they
# reference no GPU controller, BAR mapping or IOService::open.
FRAMEBUFFER_SOURCES = ['DisplayCore.cpp', 'EarlyAdoption.cpp', 'KmsHead.cpp', 'BigSurfFramebuffer.cpp',
                       'BigSurfHeadFramebuffer.cpp', 'BacklightParameters.cpp', 'Module.cpp']
EARLY_SOURCES = {'tail': ['ProbeOnly.cpp', 'EarlyRedirect.cpp', 'EarlyService.cpp'], 'end': ['EarlyModule.cpp']}
BUNDLE_VARIANTS = {'framebuffer': 'adopt', 'early': 'early'}
VARIANT_DEFINES = {'early': ['-DBIGSURF_DISPLAY_EARLY=1']}
# Thread-call callbacks that must tail-jump into IOLockUnlock (no return into module code once the joiner can
# observe completion; agy F-07). bundle/variant -> mangled callback.
TAIL_JUMPS = {('early', 'early'): ('probe_completion_tail_jump', '__ZN19BigSurfDisplayProbe5entryEPvS0_')}


def sources(source, bundle):
    if bundle == 'framebuffer':
        return [source / name for name in FRAMEBUFFER_SOURCES] + [ROOT / 'kexts/BigSurfAccel/src/ScanoutCopy.cpp']
    files = [source / name for name in CORE] + [source / name for name in EARLY_SOURCES['tail']]
    files += [ROOT / 'drivers/GPU' / name for name in GPU] + [source / name for name in EARLY_SOURCES['end']]
    return files


def tail_jump(binary, symbol, env):
    disassembly = subprocess.check_output([
        'xcrun', 'llvm-objdump', '--macho', '--disassemble', '--dis-symname', symbol, str(binary)],
        text=True, env=env)
    instructions = [line for line in disassembly.splitlines()
                    if re.match(r'^\s*[0-9a-f]+:', line) and not re.search(r'\bnop[a-z]*\b', line)]
    if not instructions or not re.search(r'\bjmp\s+_IOLockUnlock\s*$', instructions[-1]):
        raise ValueError(symbol + ': completion must tail-jump into IOLockUnlock before owner release')
    return disassembly


def load_toolchain():
    """tools/toolchain.py, the shared kext toolchain profile (Repo R2 #828, R5 #831; config/toolchain.json)."""
    spec = importlib.util.spec_from_file_location('bigsurf_toolchain', ROOT / 'tools/toolchain.py')
    module = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(module)
    return module


def main():
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument('--deps', type=Path, default=ROOT / 'build/typecover-deps')
    parser.add_argument('--kdk', type=Path, default=ROOT / 'build/kdk-25G241-expanded/KDK.pkg/Payload')
    parser.add_argument('--output', type=Path, required=True)
    parser.add_argument('--bundle', choices=('framebuffer', 'early'), default='framebuffer')
    parser.add_argument('--variant', choices=tuple(BUNDLE_VARIANTS.values()))
    parser.add_argument('--developer-dir', help='developer directory, full Xcode or the Command Line Tools (default: '
                                                'DEVELOPER_DIR, else xcode-select -p); it must meet config/toolchain.json')
    args = parser.parse_args()
    variant = args.variant or BUNDLE_VARIANTS[args.bundle]
    if variant != BUNDLE_VARIANTS[args.bundle]:
        parser.error('each bundle has exactly one build variant: ' + ', '.join(
            f'{bundle} {name}' for bundle, name in BUNDLE_VARIANTS.items()))
    if args.output.exists():
        parser.error('output must not exist')
    preflight = runpy.run_path(str(ROOT / 'tools/preflight-display.py'))
    profile = preflight['verify_inputs'](args.deps, args.kdk)
    source = ROOT / 'drivers/Display'
    spec = preflight['BUNDLES'][args.bundle]
    info = plistlib.loads(spec['info'].read_bytes())
    preflight['VALIDATORS'][args.bundle](info)
    toolchain = load_toolchain()
    env, sdk, found = toolchain.require(parser, args.developer_dir)
    common = ['xcrun', 'clang++', '-target', 'x86_64-apple-macos11.0', '-isysroot', sdk,
              '-std=gnu++14', '-fno-rtti', '-mkernel', '-fapple-kext', '-mno-red-zone',
              '-mcmodel=kernel', '-mno-sse', '-mno-sse2', '-mno-mmx', '-msoft-float',
              '-fno-vectorize', '-fno-slp-vectorize', '-O2', '-fvisibility=hidden',
              '-fno-common', '-fno-exceptions', '-fno-builtin', '-fno-asynchronous-unwind-tables',
              '-fno-stack-protector', '-nostdlib', '-nostdinc', '-Wall', '-Wextra',
              '-Wno-unused-parameter', '-Wno-deprecated-declarations', '-Wno-deprecated-register',
              '-Wno-stdlibcxx-not-found', '-DKERNEL', '-D_KERNEL',
              '-I', str(args.deps / 'MacKernelSDK/Headers'), '-I', str(ROOT / 'kexts/BigSurfAccel/src'),
              '-I', str(ROOT / 'kexts/BigSurfAccel/vendor/wtl')]
    args.output.mkdir(parents=True)
    toolchain.record(args.output, found)
    objects, commands = [], []
    defines = VARIANT_DEFINES.get(variant, [])
    for file in sources(source, args.bundle):
        obj = args.output / (file.stem + '.o')
        command = common + defines + ['-c', str(file), '-o', str(obj)]
        commands.append(command)
        subprocess.run(command, check=True, env=env)
        objects.append(str(obj))
    contents = args.output / spec['kext'] / 'Contents'
    (contents / 'MacOS').mkdir(parents=True)
    binary = contents / 'MacOS' / spec['executable']
    command = ['xcrun', 'clang++', '-target', 'x86_64-apple-macos11.0', '-nostdlib',
               '-Wl,-kext', '-Wl,-static', '-Wl,-undefined,dynamic_lookup', *objects,
               str(args.deps / 'MacKernelSDK/Library/x86_64/libkmod.a'), '-o', str(binary)]
    commands.append(command)
    subprocess.run(command, check=True, env=env)
    (contents / 'Info.plist').write_bytes(plistlib.dumps(info))
    report = preflight['audit_candidate'](contents.parent, args.kdk, profile, env, args.bundle)
    jump = TAIL_JUMPS.get((args.bundle, variant))
    if jump:
        key, symbol = jump
        (args.output / 'probe-completion.asm').write_text(tail_jump(binary, symbol, env))
        report[key] = True
    report.update({'profile': profile, 'commands': commands,
                   'sources': {str(file.relative_to(ROOT)): preflight['digest'](file)
                               for directory in (source, ROOT / 'drivers/GPU')
                               for file in sorted(directory.rglob('*')) if file.is_file()},
                   'candidate_only': True, 'bundle': args.bundle, 'variant': variant,
                   'hardware_qualified': False})
    for file in (ROOT / 'drivers/Display/BootStartupOutcome.hpp', ROOT / 'kexts/BigSurfAccel/src/ScanoutCopy.cpp', ROOT / 'kexts/BigSurfAccel/src/ScanoutCopy.hpp', ROOT / 'kexts/BigSurfAccel/vendor/wtl/nvrm_vram_abi.h'):
        report['sources'][str(file.relative_to(ROOT))] = preflight['digest'](file)
    (args.output / 'build.json').write_text(json.dumps(report, indent=2) + '\n')
    print(contents.parent)


if __name__ == '__main__':
    main()
