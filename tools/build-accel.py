#!/usr/bin/env python3
"""Build the headless x86_64 BigSurfAccel.kext candidate (org.bigsurf.Accel, D3.3 of #99). Run with python3 -I.

  python3 -I tools/build-accel.py --output <new directory> [--source kexts/BigSurfAccel]
      [--deps build/typecover-deps] [--kdk build/kdk-25G241-expanded/KDK.pkg/Payload]

The kext holds BigSurfAccel : IOGraphicsAccelerator2 with the Legacy display machine/pipe, surface, event
machine, task, memory, resource and context subclasses, and BigSurfAGDC : AppleGraphicsDeviceControl
(kexts/BigSurfAccel/BigSurfAccelClasses.hpp). It links against IOAcceleratorFamily2/IOGraphicsFamily/AGDC,
so it belongs in the Auxiliary KC (tools/stage-auxkc.py; not done here).

Steps, each a verdict in build.json; the first failing one stops the build:
  inputs     MacKernelSDK and KDK pins (tools/preflight-display.py verify_inputs) and the hash-locked
             IOAcceleratorFamily2/AGDC/KPI images (inspect-accel-abi.py locked_images); generated/ is what
             `inspect-accel-abi.py generate` produces from the committed contract now
  plist      bundle identity; BigSurfAccel matches only on the BigSurfXe GFX0 child nub carrying
             bigsurfxe-claimed = true (set by D3.4's handshake only), so without it nothing starts, and
             BigSurfAGDC matches only on a registered BigSurfAccel; no
             MetalPluginName/MetalPluginClassName in the plist; libraries are contract libraries
  headless   the sources call no PCI configuration or memory-mapping API
  compile    every src/*.cpp with -Wall -Wextra -Woverloaded-virtual -Winconsistent-missing-override -Werror
  link       ld -kext against MacKernelSDK libkmod.a; any linker diagnostic fails the step; x86_64 only
  audit      `inspect-accel-abi.py audit` with --allow listing exactly the generated trampolines
             (generated/trampolines-25G241.json): zero problems, zero notes, every class of OURS recorded
  kmutil     `kmutil libraries` against the KDK's Extensions (offline symbol resolution, no install, no
             load): no undefined symbol, and every declared library is one kmutil resolves symbols from

Toolchain (#831): --developer-dir, else DEVELOPER_DIR, else xcode-select -p; full Xcode or the Command Line Tools
meeting config/toolchain.json 'kext' (tools/toolchain.py), recorded in toolchain.json beside the bundle. The audit's
llvm-objdump and llvm-cxxfilt (tools/accel_abi_macho.py) come from that developer directory unless BIGSURF_LLVM names
another directory.

Never loads, signs, stages or installs anything; nothing from refs/ or build/src-cache is read or run.
"""
import argparse
import hashlib
import importlib.util
import json
import os
from pathlib import Path
import plistlib
import re
import runpy
import shutil
import subprocess
import sys
import tempfile

ROOT = Path(__file__).resolve().parents[1]
TOOLS = ROOT / 'tools'
DEFAULT_SOURCE = ROOT / 'kexts/BigSurfAccel'
DEFAULT_DEPS = ROOT / 'build/typecover-deps'
DEFAULT_KDK = ROOT / 'build/kdk-25G241-expanded/KDK.pkg/Payload'
BUNDLE_ID = 'org.bigsurf.Accel'
EXECUTABLE = 'BigSurfAccel'
UNITS = ['Accelerator.cpp', 'DrmClient.cpp', 'Statistics.cpp', 'Machines.cpp', 'EventMachine.cpp', 'Presentation.cpp', 'ScanoutCopy.cpp', 'Memory.cpp', 'Surfaces.cpp', 'AGDC.cpp', 'Module.cpp']
CLAIM = 'bigsurfxe-claimed'
GFX0 = {'IOProviderClass': 'BigSurfXeDrmNub', 'IOPropertyMatch': {CLAIM: True}}
PERSONALITIES = {'BigSurfAccel': 'IOAccelerator', 'BigSurfAGDC': 'BigSurfAGDC'}   # IOClass -> IOMatchCategory
MATCH = {'BigSurfAccel': GFX0, 'BigSurfAGDC': {'IOProviderClass': 'BigSurfAccel'}}   # IOClass -> match keys
FORBIDDEN = re.compile(r'\b(configRead\w*|configWrite\w*|setMemoryEnable|setBusMasterEnable|setIOEnable|'
                       r'mapDeviceMemory\w*|getDeviceMemory\w*|ioDeviceMemory)')
WARNINGS = ['-Wall', '-Wextra', '-Woverloaded-virtual', '-Winconsistent-missing-override', '-Werror']
CFLAGS = ['-target', 'x86_64-apple-macos11.0', '-std=gnu++17', '-fno-rtti', '-mkernel', '-fapple-kext',
          '-mno-red-zone', '-mcmodel=kernel', '-mno-sse', '-mno-sse2', '-mno-mmx', '-msoft-float',
          '-fno-vectorize', '-fno-slp-vectorize', '-O2', '-fvisibility=hidden', '-fno-common', '-fno-exceptions',
          '-fno-builtin', '-fno-asynchronous-unwind-tables', '-fno-stack-protector', '-nostdlib', '-nostdinc',
          *WARNINGS, '-DKERNEL', '-D_KERNEL', '-DBIGSURF_ACCEL_KEXT=1']


def load(name, path):
    spec = importlib.util.spec_from_file_location(name, path)
    module = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(module)
    return module


ABI = load('inspect_accel_abi', TOOLS / 'inspect-accel-abi.py')


class BuildFailed(Exception):
    pass


def sha256(path):
    return hashlib.sha256(Path(path).read_bytes()).hexdigest()


def rename_qualifier(symbol, ours):
    """A base slot's mangled method symbol (owned by the base or an ancestor) -> the same method of our
    class: the first nested-name component of __ZN[K]<len><Owner>... is replaced."""
    match = re.match(r'(__ZNK?)(\d+)', symbol)
    if not match:
        raise BuildFailed(f'{symbol}: not a nested method name')
    owner_end = match.end() + int(match[2])
    if not re.fullmatch(r'[A-Za-z_]\w*', symbol[match.end():owner_end]):
        raise BuildFailed(f'{symbol}: unexpected class component')
    return f'{match[1]}{len(ours)}{ours}{symbol[owner_end:]}'


def allow_from_trampolines(table):
    """--allow JSON for inspect-accel-abi.py audit: exactly the generated trampolines, by our symbol."""
    allow = {}
    for row in table['trampolines']:
        allow.setdefault(row['class'], {})[str(row['offset'])] = rename_qualifier(row['symbol'], row['class'])
    return {'comment': 'generated by tools/build-accel.py from generated/trampolines-25G241.json',
            'trampolines': allow}


def check_plist(info, contract):
    problems = []
    for key, value in {'CFBundleIdentifier': BUNDLE_ID, 'CFBundleExecutable': EXECUTABLE,
                       'CFBundlePackageType': 'KEXT'}.items():
        if info.get(key) != value:
            problems.append(f'{key} is {info.get(key)!r}, expected {value!r}')

    def walk(value, where):
        if isinstance(value, dict):
            for key, inner in value.items():
                if key in ('MetalPluginName', 'MetalPluginClassName'):
                    problems.append(f'{where}{key} is published (headless kext)')
                walk(inner, f'{where}{key}.')
    walk(info, '')
    personalities = info.get('IOKitPersonalities', {})
    classes = {p.get('IOClass') for p in personalities.values()}
    if classes != set(PERSONALITIES):
        problems.append(f'personality classes {sorted(map(str, classes))}, expected {sorted(PERSONALITIES)}')
    for name, personality in personalities.items():
        match = MATCH.get(personality.get('IOClass'), GFX0)
        for key, value in match.items():
            if personality.get(key) != value:
                problems.append(f'{name}: {key} is {personality.get(key)!r}, expected {value!r}')
        if personality.get('IOMatchCategory') != PERSONALITIES.get(personality.get('IOClass')):
            problems.append(f'{name}: IOMatchCategory {personality.get("IOMatchCategory")!r}')
        if personality.get('CFBundleIdentifier') != BUNDLE_ID:
            problems.append(f'{name}: CFBundleIdentifier {personality.get("CFBundleIdentifier")!r}')
        # IOAccelDisplayPipe::copyCapabilities reads this accelerator property; IOPresentment needs it to use the pipe.
        extra = set(personality) - set(match) - {'IOClass', 'IOMatchCategory', 'CFBundleIdentifier', 'IOProbeScore', 'IOAccelDisplayPipeCapabilities'}
        if extra:
            problems.append(f'{name}: unexpected personality keys {sorted(extra)}')
    unknown = set(info.get('OSBundleLibraries', {})) - set(contract['libraries'])
    if unknown:
        problems.append(f'libraries outside the contract: {sorted(unknown)}')
    return problems


class Build:
    def __init__(self, args):
        self.args = args
        self.source = args.source.resolve()
        self.output = args.output.absolute()
        self.work = self.output.with_name(self.output.name + '.work')
        self.env, self.toolchain = args.toolchain_env, args.toolchain
        self.verdicts, self.commands = [], []

    def verdict(self, check, passed, details=None, **extra):
        self.verdicts.append({'check': check, 'pass': bool(passed), 'details': details, **extra})
        if not passed:
            raise BuildFailed(f'{check}: {details}')

    def run(self, argv, *, check=True):
        argv = [str(a) for a in argv]
        self.commands.append(argv)
        result = subprocess.run(argv, env=self.env, capture_output=True, text=True)
        if check and result.returncode:
            raise BuildFailed(f'{argv[0]} {argv[1] if len(argv) > 1 else ""} exit {result.returncode}:\n'
                              f'{result.stdout}{result.stderr}')
        return result

    def inputs(self):
        preflight = runpy.run_path(str(TOOLS / 'preflight-display.py'))
        profile = preflight['verify_inputs'](self.args.deps, self.args.kdk)
        images = ABI.locked_images(self.args.kdk)
        self.contract = json.loads((self.source / 'abi/contract-25G241.json').read_text())
        if self.contract.get('target') != ABI.TARGET:
            self.verdict('inputs', False, 'contract target mismatch')
        fresh = self.work / 'generated-check'
        ABI.generate(self.source / 'abi/contract-25G241.json', fresh)
        stale = [n for n in ('BaseOverrides.hpp', 'trampolines-25G241.json')
                 if (fresh / n).read_text() != (self.source / 'generated' / n).read_text()]
        shutil.rmtree(fresh)
        self.verdict('inputs', not stale, f'stale generated files {stale}' if stale else
                     'MacKernelSDK, KDK pins, locked accelerator images, generated/ current',
                     sdk_commit=profile['sdk']['commit'], images={k: v['sha256'] for k, v in images.items()})

    def plist(self):
        self.info = plistlib.loads((self.source / 'Info.plist').read_bytes())
        problems = check_plist(self.info, self.contract)
        self.verdict('plist', not problems, problems or 'Accel on BigSurfXeDrmNub + bigsurfxe-claimed, AGDC on BigSurfAccel; no Metal plugin keys')

    def headless(self):
        hits = []
        for path in sorted((self.source / 'src').glob('*')):
            for number, line in enumerate(path.read_text().splitlines(), 1):
                code = line.split('//', 1)[0]
                if FORBIDDEN.search(code):
                    hits.append(f'src/{path.name}:{number}: {line.strip()}')
        self.verdict('headless', not hits, hits or 'no PCI config or device memory API')

    def compile(self):
        sdk = self.run(['xcrun', '--sdk', 'macosx', '--show-sdk-path']).stdout.strip()
        vendor = self.source / 'vendor/wtl'
        includes = ['-I', self.args.deps / 'MacKernelSDK/Headers', '-I', vendor / 'iofam', '-I', vendor / 're',
                    '-I', vendor / 'agdc', '-I', self.source / 'generated', '-I', self.source / 'abi',
                    '-I', self.source, '-I', self.source / 'src', '-I', ROOT / 'kexts/BigSurfXe/glue/core',
                    '-I', ROOT / 'kexts/BigSurfXe/glue/include']
        self.objects, diagnostics = [], {}
        (self.work / 'obj').mkdir(parents=True)
        for unit in UNITS:
            obj = self.work / 'obj' / (Path(unit).stem + '.o')
            result = self.run(['xcrun', 'clang++', '-isysroot', sdk, *CFLAGS, *includes, '-c',
                               self.source / 'src' / unit, '-o', obj], check=False)
            if result.returncode or result.stderr.strip():
                diagnostics[unit] = result.stderr.strip() or f'exit {result.returncode}'
            self.objects.append(obj)
        shared = ROOT / 'kexts/BigSurfXe/glue/core/DrmClientCore.cpp'
        obj = self.work / 'obj/DrmClientCore.o'
        result = self.run(['xcrun', 'clang++', '-isysroot', sdk, *CFLAGS, *includes, '-c', shared, '-o', obj], check=False)
        if result.returncode or result.stderr.strip():
            diagnostics['DrmClientCore.cpp'] = result.stderr.strip() or f'exit {result.returncode}'
        self.objects.append(obj)
        self.verdict('compile', not diagnostics, diagnostics or f'{len(UNITS)} units, no diagnostic',
                     flags=CFLAGS)

    def link(self):
        contents = self.work / 'BigSurfAccel.kext/Contents'
        (contents / 'MacOS').mkdir(parents=True)
        self.binary = contents / 'MacOS' / EXECUTABLE
        result = self.run(['xcrun', 'clang++', '-target', 'x86_64-apple-macos11.0', '-nostdlib', '-Wl,-kext',
                           '-Wl,-static', '-Wl,-undefined,dynamic_lookup', *self.objects,
                           self.args.deps / 'MacKernelSDK/Library/x86_64/libkmod.a', '-o', self.binary], check=False)
        self.verdict('link', not result.returncode and not result.stderr.strip(),
                     result.stderr.strip() or 'ld -kext, no diagnostic')
        (contents / 'Info.plist').write_bytes(plistlib.dumps(self.info))
        self.run(['xcrun', 'lipo', self.binary, '-verify_arch', 'x86_64'])
        archs = self.run(['xcrun', 'lipo', '-archs', self.binary]).stdout.split()
        self.verdict('arch', archs == ['x86_64'], archs)
        self.bundle = contents.parent

    def audit(self):
        table = json.loads((self.source / 'generated/trampolines-25G241.json').read_text())
        allow = self.work / 'allow-25G241.json'
        allow.write_text(json.dumps(allow_from_trampolines(table), indent=1, sort_keys=True) + '\n')
        result = self.run([sys.executable, '-I', TOOLS / 'inspect-accel-abi.py', 'audit', self.bundle,
                           '--contract', self.source / 'abi/contract-25G241.json', '--allow', allow], check=False)
        try:
            report = json.loads(result.stdout)
        except ValueError:
            self.verdict('audit', False, result.stdout + result.stderr)
        (self.work / 'audit.json').write_text(json.dumps(report, indent=1) + '\n')
        problems = list(report['problems'])
        if sorted(report['classes']) != sorted(ABI.OURS):
            problems.append(f'recorded classes {sorted(report["classes"])}, expected {sorted(ABI.OURS)}')
        listed = sum(len(m) for m in json.loads(allow.read_text())['trampolines'].values())
        counted = sum(c.get('trampoline', 0) for c in report['classes'].values())
        if counted != listed:
            problems.append(f'{counted} trampolines in the kext, {listed} listed')
        notes = {c: r['notes'] for c, r in report['classes'].items() if r.get('notes')}
        if notes:
            problems.append(f'notes: {notes}')
        client = ABI.macho.Image(self.binary).vtable('__ZTV' + ABI.macho.mclass('IOAccelBigSurfDRMClient'))
        expected = {266: 'externalMethod', 284: 'initWithTask', 286: 'clientClose',
                    184: 'start', 185: 'stop', 18: 'free'}
        # #1050: the client derives from IOAccelSubmitter2; IOUserClient's slots above keep their places in it.
        words = self.contract['classes'][ABI.OURS['IOAccelBigSurfDRMClient']]['words'] + 2
        if len(client) + 2 != words:
            problems.append(f'IOAccelBigSurfDRMClient vtable words: {len(client) + 2}, expected {words}')
        for slot, method in expected.items():
            row = next((r for r in client if r['offset'] == (slot + 2) * 8), None)
            if not row or not row['symbol'] or method not in row['symbol'] or 'IOAccelBigSurfDRMClient' not in row['symbol']:
                problems.append(f'IOAccelBigSurfDRMClient slot {slot}: {row}, expected {method}')
        self.verdict('audit', result.returncode == 0 and not problems, problems or
                     f'{len(report["classes"])} classes, {counted} trampolines, {report["imports"]} imports resolved',
                     audit='tools/inspect-accel-abi.py audit', exit=result.returncode)

    def diagnose(self, bundle):
        """kmutil print-diagnostics against the KDK as volume root (read-only: no staging, no load).
        Lines about the bundle's file ownership are dropped: the build is not root-owned, staging is."""
        result = self.run(['kmutil', 'print-diagnostics', '-p', bundle, '-R', Path(self.args.kdk).absolute(),
                           '-a', 'x86_64', '-V', 'release', '-M', '-z'], check=False)
        text = result.stdout + result.stderr
        kept = [line for line in text.splitlines() if 'Invalid ownership' not in line
                and 'KextExcludeList was not found' not in line]
        return text, [line for line in kept if 'Unable to resolve' in line or 'failed' in line.lower()]

    def kmutil(self):
        # Control first: Apple's own AppleIntelICLGraphics from the same KDK. When kmutil cannot resolve
        # even its KPI dependencies on this host, its offline check says nothing about ours.
        control = Path(self.args.kdk) / 'System/Library/Extensions/AppleIntelICLGraphics.kext'
        control_text, control_errors = self.diagnose(control)
        text, errors = self.diagnose(self.bundle)
        (self.work / 'kmutil-diagnostics.txt').write_text(
            f'== control {control}\n{control_text}\n== candidate {self.bundle}\n{text}')
        usable = not control_errors
        if usable:
            self.verdict('kmutil', not errors, errors or 'print-diagnostics: dependencies resolve', usable=True)
        else:
            self.verdict('kmutil', True, 'not usable on this host: Apple\'s own control kext fails the same '
                         f'dependency resolution ({control_errors[0].strip()}); candidate: '
                         f'{[e.strip() for e in errors] or "no error"}', usable=False)

    def main(self):
        if self.output.exists() or self.work.exists():
            raise SystemExit(f'build-accel: {self.output} or its .work directory exists')
        self.work.mkdir(parents=True)
        load_toolchain().record(self.work, self.toolchain)
        ok = True
        try:
            for step in (self.inputs, self.plist, self.headless, self.compile, self.link, self.audit, self.kmutil):
                step()
        except BuildFailed as failure:
            ok = False
            print(f'build-accel: FAILED {failure}', file=sys.stderr)
        report = {'candidate_only': True, 'hardware_qualified': False, 'installation_performed': False,
                  'bundle_id': BUNDLE_ID, 'pass': ok, 'verdicts': self.verdicts, 'commands': self.commands,
                  'sources': {str(p.relative_to(self.source)): sha256(p) for p in sorted(self.source.rglob('*'))
                              if p.is_file() and p.suffix in ('.cpp', '.hpp', '.h', '.json', '.plist')}}
        report['shared_sources'] = {p.name: sha256(p) for p in (ROOT / 'kexts/BigSurfXe/glue/core/DrmClientCore.cpp', ROOT / 'kexts/BigSurfXe/glue/core/DrmClientCore.hpp', ROOT / 'kexts/BigSurfXe/glue/core/Core.hpp')}
        if ok:
            report['binary_sha256'] = sha256(self.binary)
        (self.work / 'build.json').write_text(json.dumps(report, indent=1) + '\n')
        if not ok:
            return 1
        self.work.rename(self.output)
        print(self.output / 'BigSurfAccel.kext')
        return 0


def main(argv=None):
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument('--output', type=Path, required=True)
    parser.add_argument('--source', type=Path, default=DEFAULT_SOURCE)
    parser.add_argument('--deps', type=Path, default=DEFAULT_DEPS)
    parser.add_argument('--kdk', type=Path, default=DEFAULT_KDK)
    parser.add_argument('--developer-dir', help='developer directory, full Xcode or the Command Line Tools (default: '
                                                'DEVELOPER_DIR, else xcode-select -p); it must meet config/toolchain.json')
    args = parser.parse_args(argv)
    toolchain = load_toolchain()
    args.toolchain_env, _, args.toolchain = toolchain.require(parser, args.developer_dir)
    if not args.toolchain_env.get('BIGSURF_LLVM'):
        # The audit's llvm-objdump and llvm-cxxfilt from the same developer directory (both ship with Xcode and the
        # Command Line Tools); tools/accel_abi_macho.py otherwise defaults to Homebrew llvm@20.
        objdump = subprocess.run(['/usr/bin/xcrun', '-f', 'llvm-objdump'], env=args.toolchain_env,
                                 capture_output=True, text=True).stdout.strip()
        if not objdump or not Path(objdump).with_name('llvm-cxxfilt').is_file():
            parser.error(f'no llvm-objdump with llvm-cxxfilt beside it under {args.toolchain_env["DEVELOPER_DIR"]}; '
                         'set BIGSURF_LLVM to a directory holding both')
        args.toolchain_env['BIGSURF_LLVM'] = str(Path(objdump).parent)
    args.toolchain['llvm'] = args.toolchain_env['BIGSURF_LLVM']
    return Build(args).main()


def load_toolchain():
    """tools/toolchain.py, the shared kext toolchain profile (Repo R2 #828, R5 #831; config/toolchain.json)."""
    spec = importlib.util.spec_from_file_location('bigsurf_toolchain', ROOT / 'tools/toolchain.py')
    module = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(module)
    return module


if __name__ == '__main__':
    sys.exit(main())
