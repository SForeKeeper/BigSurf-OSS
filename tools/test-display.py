#!/usr/bin/env python3
"""Run offline display component/ABI/candidate checks into a new evidence directory.

Never loads, signs, installs, changes EFI, or accesses a device. Run with python3 -I.
"""
import argparse
from datetime import datetime, timezone
import hashlib
import importlib.util
import json
import os
from pathlib import Path
import re
import subprocess
import sys

ROOT = Path(__file__).resolve().parents[1]
SOURCE = ROOT / 'drivers/Display'
DEFAULT_DEPS = ROOT / 'build/typecover-deps'
DEFAULT_KDK = ROOT / 'build/kdk-25G241-expanded/KDK.pkg/Payload'
# Independent release-DWARF inventory, not parsed from implementation/docs.
SLOTS = {
    'probe': 0xb7, 'start': 0xb8, 'stop': 0xb9, 'free': 0x12,
    'isConsoleDevice': 0x131, 'getApertureRange': 0x135, 'getVRAMRange': 0x136,
    'enableController': 0x137, 'getPixelFormats': 0x138,
    'getDisplayModeCount': 0x139, 'getDisplayModes': 0x13a,
    'getInformationForDisplayMode': 0x13b, 'getPixelFormatsForDisplayMode': 0x13c,
    'getPixelInformation': 0x13d, 'getCurrentDisplayMode': 0x13e,
    'setDisplayMode': 0x13f, 'setStartupDisplayMode': 0x141, 'getStartupDisplayMode': 0x142,
    'setAttribute': 0x145, 'getAttribute': 0x146, 'connectFlags': 0x152,
    'registerForInterruptType': 0x15a, 'unregisterInterrupt': 0x15b, 'setInterruptState': 0x15c,
    'getConnectionCount': 0x14a, 'setAttributeForConnection': 0x14b,
    'getAttributeForConnection': 0x14c, 'getConsoleInfo': 0x11d,
    # #36 R2-B early redirect (drivers/Display/EarlyService.cpp)
    'setConsoleInfo': 0x11e, 'getDeviceMemoryCount': 0xda, 'getDeviceMemoryWithIndex': 0xdb,
    'getDeviceMemory': 0xdd, 'setDeviceMemory': 0xde,
}
# Both IOService::unregisterInterrupt(int) and IOFramebuffer::unregisterInterrupt(void *)
# occur in the independently dumped classes. Select the exact overridden ABI symbol.
DWARF_LINKAGE = {'unregisterInterrupt': ('IOFramebuffer', '_ZN13IOFramebuffer19unregisterInterruptEPv')}


def dwarf_slot_matches(cls, name, block):
    expected = DWARF_LINKAGE.get(name)
    if not expected:
        return True
    linkage = re.search(r'DW_AT_linkage_name\s+\("([^\"]+)"\)', block)
    return cls == expected[0] and linkage is not None and linkage.group(1) == expected[1]


MEMBER_OFFSETS = {'fFrameBuffer': 0x140, 'fVramMap': 0x158, 'fVramMapOffset': 0x160}
# Independently read from 25G241 kernel DWARF; GPU probe checks the SDK compiler.
GPU_SLOTS = {'setMemoryDescriptor': 0x25, 'clearMemoryDescriptor': 0x26,
             'genIOVMSegments': 0x2b, 'prepare': 0x28, 'complete': 0x29,
             'getBytesNoCopy': 0x5c, 'runAction': 0x39, 'getWorkLoop': 0x2d,
             'addEventSource': 0x28, 'removeEventSource': 0x29,
             'descriptorLength': 0x39, 'getPhysicalSegment': 0x27,
             'mapLength': 0x25, 'getVirtualAddress': 0x23, 'mapToPhysicalAddress': 0x10f,
             'getMapOptions': 0x28, 'mapDescriptor': 0x27, 'descriptorMap': 0x40,
             'getDeviceMemoryWithRegister': 0x120, 'mapDeviceMemoryWithRegister': 0x121, 'configRead32': 0x10a}
GPU_METHOD_NAMES = {'descriptorLength': 'getLength', 'mapLength': 'getLength',
                    'mapDescriptor': 'getMemoryDescriptor', 'descriptorMap': 'map'}
GPU_METHOD_LINKAGES = {'configRead32': '_ZN11IOPCIDevice12configRead32E17IOPCIAddressSpaceh'}
GPU_SLOT_CLASSES = {
    'IODMACommand': ['setMemoryDescriptor', 'clearMemoryDescriptor', 'genIOVMSegments', 'prepare', 'complete'],
    'IOBufferMemoryDescriptor': ['getBytesNoCopy'],
    'IOCommandGate': ['runAction'], 'IOEventSource': ['getWorkLoop'],
    'IOWorkLoop': ['addEventSource', 'removeEventSource'],
    'IOMemoryDescriptor': ['descriptorLength', 'getPhysicalSegment', 'descriptorMap'],
    'IOMemoryMap': ['mapLength', 'getVirtualAddress', 'getMapOptions', 'mapDescriptor'],
    'IOMapper': ['mapToPhysicalAddress'],
    'IOPCIDevice': ['configRead32', 'getDeviceMemoryWithRegister', 'mapDeviceMemoryWithRegister'],
}
GPU_SEGMENT = {'size': 40, 'fStructSize': 0, 'fNumAddressBits': 1,
               'fMaxSegmentSize': 8, 'fMaxTransferSize': 16, 'fAlignment': 24,
               'fAlignmentLength': 28, 'fAlignmentInternalSegments': 32}
SYMBOLSETS = {
    'com.apple.kpi.iokit': 'System/Library/Extensions/System.kext/PlugIns/IOKit.kext/IOKit',
    'com.apple.kpi.libkern': 'System/Library/Extensions/System.kext/PlugIns/Libkern.kext/Libkern',
    'com.apple.kpi.mach': 'System/Library/Extensions/System.kext/PlugIns/Mach.kext/Mach',
    'com.apple.kpi.unsupported': 'System/Library/Extensions/System.kext/PlugIns/Unsupported.kext/Unsupported',
}
PROVIDERS = {
    'com.apple.iokit.IOGraphicsFamily': 'System/Library/Extensions/IOGraphicsFamily.kext/IOGraphicsFamily',
    'com.apple.iokit.IOPCIFamily': 'System/Library/Extensions/IOPCIFamily.kext/Contents/MacOS/IOPCIFamily',
}
DEFERRED = [
    'IOKit provider arbitration, scheduling and retained-reference lifetime',
    'WindowServer startup and inherited scanout publication',
    'Actual VBT/DPCD/OUI routing and real power/exclusion lease ownership',
    'Physical GGTT/PAT/backing ownership and allocation lifetime',
    'Actual PHY PLL lock, link training and image/FIFO-underrun stability',
    'Physical brightness range, flicker and panel blank/unblank',
    'Full native modeset and sleep/resume',
]


def sha256(path):
    h = hashlib.sha256()
    with path.open('rb') as stream:
        for block in iter(lambda: stream.read(1024 * 1024), b''):
            h.update(block)
    return h.hexdigest()


def inventory():
    paths = sorted(p for p in SOURCE.rglob('*') if p.is_file())
    paths += sorted(p for p in (ROOT / 'drivers/GPU').rglob('*') if p.is_file())
    paths += [ROOT / 'kexts/BigSurfAccel/src/ScanoutCopy.cpp', ROOT / 'kexts/BigSurfAccel/src/ScanoutCopy.hpp', ROOT / 'kexts/BigSurfAccel/vendor/wtl/nvrm_vram_abi.h']
    paths += [ROOT / 'tools' / p for p in (
        'test-display.py', 'build-display.py', 'preflight-display.py')]
    return {str(p.relative_to(ROOT)): sha256(p) for p in paths}


def kernel_flags(sdk, deps):
    # Keep exactly aligned with tools/build-display.py; verify the produced
    # command prefixes too. No build-script or KDK Python is imported.
    return ['xcrun', 'clang++', '-target', 'x86_64-apple-macos11.0', '-isysroot', sdk,
            '-std=gnu++14', '-fno-rtti', '-mkernel', '-fapple-kext', '-mno-red-zone',
            '-mcmodel=kernel', '-mno-sse', '-mno-sse2', '-mno-mmx', '-msoft-float',
            '-fno-vectorize', '-fno-slp-vectorize', '-O2', '-fvisibility=hidden',
            '-fno-common', '-fno-exceptions', '-fno-builtin', '-fno-asynchronous-unwind-tables',
            '-fno-stack-protector', '-nostdlib', '-nostdinc', '-Wall', '-Wextra',
            '-Wno-unused-parameter', '-Wno-deprecated-declarations', '-Wno-deprecated-register',
            '-Wno-stdlibcxx-not-found', '-DKERNEL', '-D_KERNEL',
            '-I', str(deps / 'MacKernelSDK/Headers'), '-I', str(ROOT / 'kexts/BigSurfAccel/src'),
            '-I', str(ROOT / 'kexts/BigSurfAccel/vendor/wtl')]


def offline_verdict(stages, cases, required_stages, host_only):
    """FAIL unless every required stage ran and passed; PARTIAL for --host-only."""
    required = [s for s in stages if s['name'] in required_stages]
    if (any(c['verdict'] == 'FAIL' for c in cases) or any(s['verdict'] == 'FAIL' for s in stages)
            or any(s['verdict'] != 'PASS' for s in required)
            or set(required_stages) - {s['name'] for s in required}):
        return 'FAIL'
    return 'PARTIAL' if host_only else 'PASS'


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--output', required=True, type=Path)
    parser.add_argument('--deps', default=DEFAULT_DEPS, type=Path)
    parser.add_argument('--kdk', default=DEFAULT_KDK, type=Path)
    parser.add_argument('--host-only', action='store_true')
    parser.add_argument('--host-timeout', type=int, default=900,
                        help='host suite wall-clock limit in seconds (default: 900)')
    parser.add_argument('--developer-dir', help='developer directory, full Xcode or the Command Line Tools (default: '
                                                'DEVELOPER_DIR, else xcode-select -p); it must meet config/toolchain.json')
    args = parser.parse_args()
    if args.host_timeout < 1:
        parser.error('host-timeout must be positive')
    args.output = args.output.resolve()
    args.deps, args.kdk = args.deps.resolve(), args.kdk.resolve()
    if args.output.exists():
        parser.error('output must not exist')
    args.output.mkdir(parents=True)
    temporary = args.output / 'tmp'
    temporary.mkdir()
    leak_detection = sys.platform != 'darwin'
    # #831: tools/toolchain.py (config/toolchain.json 'kext'); build-display.py and preflight-display.py take the
    # same developer directory from DEVELOPER_DIR.
    spec = importlib.util.spec_from_file_location('bigsurf_toolchain', ROOT / 'tools/toolchain.py')
    toolchain = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(toolchain)
    toolchain_env, _, toolchain_found = toolchain.require(parser, args.developer_dir)
    toolchain.record(args.output, toolchain_found)
    env = dict(os.environ, DEVELOPER_DIR=toolchain_env['DEVELOPER_DIR'],
               TMPDIR=str(temporary),
               ASAN_OPTIONS='detect_leaks=' + str(int(leak_detection)) + ':halt_on_error=1',
               UBSAN_OPTIONS='halt_on_error=1')
    report = {
        'schema': 1, 'started_utc': datetime.now(timezone.utc).isoformat(),
        'source_root': str(ROOT), 'stages': [], 'cases': [], 'source_hashes': inventory(),
        'hardware_qualified': False, 'candidate_loaded': False,
        'installation_performed': False, 'device_access_performed': False,
        'sanitizers': {'address': True, 'undefined': True, 'leaks': leak_detection,
                       'leak_reason': 'LeakSanitizer is unsupported on macOS; ASan and UBSan remain enabled'
                       if not leak_detection else 'LeakSanitizer enabled on supported host platform'},
        'temporary_directory': str(temporary),
        'deferred': [{'case': case, 'verdict': 'NOT RUN'} for case in DEFERRED],
    }

    def run(name, command, timeout=300):
        stage = {'name': name, 'command': list(map(str, command))}
        try:
            process = subprocess.run(stage['command'], cwd=ROOT, env=env,
                                     text=True, capture_output=True, timeout=timeout)
            stdout, stderr = process.stdout, process.stderr
            stage.update(exit_code=process.returncode,
                         verdict='PASS' if process.returncode == 0 else 'FAIL')
        except subprocess.TimeoutExpired as error:
            # TimeoutExpired carries bytes even when text=True. Keep completed
            # case verdicts and sanitizer diagnostics; a missing final summary
            # still fails the inventory check and cannot qualify an artifact.
            def decoded(value):
                return value.decode('utf-8', errors='replace') if isinstance(value, bytes) else value or ''
            stdout = decoded(error.stdout)
            stderr = decoded(error.stderr) + '\n' + str(error)
            stage.update(exit_code=None, verdict='FAIL', error=type(error).__name__)
        except OSError as error:
            stdout, stderr = '', str(error)
            stage.update(exit_code=None, verdict='FAIL', error=type(error).__name__)
        for kind, data in [('stdout', stdout), ('stderr', stderr)]:
            path = args.output / (name + '.' + kind + '.txt')
            path.write_text(data)
            stage[kind] = str(path)
        report['stages'].append(stage)
        return stage['verdict'] == 'PASS', stdout

    def check(name, ok, **details):
        result = {'case': name, 'verdict': 'PASS' if ok else 'FAIL', **details}
        report['cases'].append(result)
        return ok

    def skipped(name, reason):
        report['stages'].append({'name': name, 'verdict': 'NOT RUN', 'reason': reason})

    def parse_cases(suite, output):
        summaries, cases = [], []
        for line in output.splitlines():
            try:
                item = json.loads(line)
            except json.JSONDecodeError:
                check(suite + '.parse_unexpected_output', False, line=line)
                continue
            if item.get('summary'):
                summaries.append(item)
            elif item.get('case') and item.get('verdict') in ('PASS', 'FAIL'):
                cases.append(item)
            else:
                check(suite + '.parse_unknown_record', False, record=item)
        report['cases'].extend(cases)
        names = [c['case'] for c in cases]
        expected_counts = {'passed': sum(c['verdict'] == 'PASS' for c in cases),
                           'failed': sum(c['verdict'] == 'FAIL' for c in cases)}
        check(suite + '.parsed_verdict_inventory', bool(cases) and len(names) == len(set(names))
              and len(summaries) == 1
              and all(summaries[0].get(k) == v for k, v in expected_counts.items()),
              parsed_count=len(cases), summary=summaries)

    try:
        ok, head = run('git-head', ['git', 'rev-parse', 'HEAD'])
        report['head'] = head.strip() if ok else None
        ok, branch = run('git-branch', ['git', 'branch', '--show-current'])
        report['branch'] = branch.strip() if ok else None
        run('working-tree', ['git', 'status', '--short'])
        run('python-syntax', [sys.executable, '-I', '-c',
                             'from pathlib import Path; '
                             '[compile(Path(p).read_text(),p,"exec") for p in '
                             '["tools/test-display.py","tools/build-display.py","tools/preflight-display.py"]]; '
                             'print("PASS: three Python sources compile in memory")'])
        run('plist-lint', ['plutil', '-lint', SOURCE / 'Info.plist', SOURCE / 'early/Info.plist'])
        # #36 isolation: the IOFramebuffer adapter and its activation/module
        # sources never reach the unconnected native programming owners.
        isolated = ['BigSurfFramebuffer.hpp', 'BigSurfFramebuffer.cpp', 'EarlyAdoption.hpp', 'EarlyAdoption.cpp',
                    'Module.cpp', 'ProbeOnly.cpp', 'EarlyModule.cpp', 'EarlyRedirect.cpp', 'EarlyService.cpp']
        native_includes = {name: sorted(
            include for include in re.findall(r'^\s*#\s*include\s*[<"]([^">]+)[">]',
                                              (SOURCE / name).read_text(), re.MULTILINE)
            if Path(include).name.startswith('Native')) for name in isolated}
        check('source.framebuffer_excludes_native_owners',
              not any(native_includes.values()), native_includes=native_includes)
        # #102 C-4: BigSurfDisplayEarly runs its ports (MMIO, FORCEWAKE) and the
        # contract yield only from start(), and has no later entry point.
        early = (SOURCE / 'EarlyService.cpp').read_text()
        start = re.search(r'^bool BigSurfDisplayEarly::start\(IOService \*\w*\) \{\n(.*?)^\}', early,
                          re.MULTILINE | re.DOTALL)
        body = start.group(1) if start else ''
        calls = {name: (len(re.findall(pattern, early)), len(re.findall(pattern, body))) for name, pattern in (
            ('runEarlyRedirect', r'\brunEarlyRedirect\s*\('), ('EarlyPorts', r'\bEarlyPorts\s+\w+\s*\('),
            ('publishContract', r'(?<!void )(?<!::)\bpublishContract\(\);'))}
        later = sorted(set(re.findall(r'\b(IOTimerEventSource|IOInterruptEventSource|IOWorkLoop|thread_call\w*|'
                                      r'kernel_thread\w*|registerInterest|addMatchingNotification|newUserClient|'
                                      r'message(?=\s*\())', early)))
        check('source.early_ports_only_in_start', bool(start) and all(
            total == inside == 1 for total, inside in calls.values()) and not later, calls=calls, later=later)
        run('compiler-version', ['xcrun', 'clang++', '--version'])
        host_binary = args.output / 'display-host-tests'
        compiled, _ = run('host-compile', [
            'xcrun', 'clang++', '-std=c++14', '-Wall', '-Wextra', '-Werror', '-O1', '-g',
            '-DBIGSURF_RAM_APERTURE_HOST',
            '-DBIGSURF_RAM_HANDOFF_HOST',
            '-DBIGSURF_DISPLAY_IO_HOST',
            '-DBIGSURF_FIRMWARE_HOST',
            '-fsanitize=address,undefined', '-fno-omit-frame-pointer',
            str(SOURCE / 'tests/HostTests.cpp'), str(SOURCE / 'DisplayCore.cpp'),
            str(SOURCE / 'LunarNative.cpp'), str(SOURCE / 'InheritedPlane.cpp'),
            str(SOURCE / 'C10Readout.cpp'),
            str(SOURCE / 'InheritedPower.cpp'),
            str(SOURCE / 'InheritedFeatures.cpp'),
            str(SOURCE / 'InheritedTiming.cpp'),
            str(SOURCE / 'InheritedWatermarks.cpp'),
            str(SOURCE / 'GlobalDdb.cpp'),
            str(SOURCE / 'LunarBandwidth.cpp'),
            str(SOURCE / 'FlipQueuePause.cpp'),
            str(SOURCE / 'DisplayIo.cpp'),
            str(SOURCE / 'DisplayCoreOwner.cpp'),
            str(SOURCE / 'InheritedC10Owner.cpp'),
            str(SOURCE / 'DisplayExclusion.cpp'),
            str(SOURCE / 'InheritedResources.cpp'),
            str(SOURCE / 'InheritedPolicy.cpp'),
            str(SOURCE / 'InheritedScanout.cpp'),
            str(SOURCE / 'InheritedProbe.cpp'),
            str(SOURCE / 'TakeoverFallback.cpp'),
            str(SOURCE / 'InitialRamScanout.cpp'),
            str(SOURCE / 'DisplayProbe.cpp'),
            str(SOURCE / 'EarlyRedirect.cpp'),
            str(SOURCE / 'EarlyAdoption.cpp'),
            str(SOURCE / 'LinearWatermarks.cpp'),
            str(SOURCE / 'LinearPrefill.cpp'),
            str(SOURCE / 'LunarClocks.cpp'),
            str(SOURCE / 'RamAperture.cpp'), str(SOURCE / 'RamHandoff.cpp'), '-o', str(host_binary)])
        if compiled:
            _, output = run('host-run', [host_binary], timeout=args.host_timeout)
            parse_cases('host', output)
        else:
            skipped('host-run', 'Host compilation failed; no executable verdicts')
        # BigSurfFramebuffer.cpp itself, against the tests/sdk IOKit stand-in.
        framebuffer_binary = args.output / 'display-framebuffer-tests'
        compiled, _ = run('framebuffer-compile', [
            'xcrun', 'clang++', '-std=c++14', '-Wall', '-Wextra', '-Werror', '-O1', '-g',
            '-fsanitize=address,undefined', '-fno-omit-frame-pointer', '-I', str(SOURCE / 'tests/sdk'),
            '-I', str(ROOT / 'kexts/BigSurfAccel/src'), '-I', str(ROOT / 'kexts/BigSurfAccel/vendor/wtl'),
            str(SOURCE / 'tests/FramebufferTests.cpp'), str(ROOT / 'kexts/BigSurfAccel/src/ScanoutCopy.cpp'), str(SOURCE / 'DisplayCore.cpp'),
            str(SOURCE / 'EarlyAdoption.cpp'), str(SOURCE / 'KmsHead.cpp'), str(SOURCE / 'BigSurfHeadFramebuffer.cpp'),
            str(SOURCE / 'BacklightParameters.cpp'),
            '-o', str(framebuffer_binary)])
        if compiled:
            _, output = run('framebuffer-run', [framebuffer_binary])
            parse_cases('framebuffer', output)
        else:
            skipped('framebuffer-run', 'Framebuffer test compilation failed; no executable verdicts')

        if args.host_only:
            for stage in ('input-preflight', 'abi-compile', 'abi-dwarf', 'candidate-build',
                          'candidate-preflight', 'independent-kpi-audit'):
                skipped(stage, '--host-only requested')
        else:
            run('input-preflight', [sys.executable, '-I', ROOT / 'tools/preflight-display.py',
                                   '--deps', args.deps, '--kdk', args.kdk])
            sdk_ok, sdk = run('sdk-path', ['xcrun', '--sdk', 'macosx', '--show-sdk-path'])
            common = kernel_flags(sdk.strip(), args.deps) if sdk_ok else None
            if common:
                asm = args.output / 'AbiProbe.s'
                compiled, _ = run('abi-compile', common + ['-S', SOURCE / 'tests/AbiProbe.cpp',
                                                         '-o', asm])
                if compiled:
                    assembly = asm.read_text()
                    observed = {}
                    for name in SLOTS:
                        match = re.search(r'^_slot_' + re.escape(name) +
                                          r':[^\n]*\n(?:\s*##[^\n]*\n)*\s*\.quad\s+(\d+)',
                                          assembly, re.MULTILINE)
                        encoded = int(match.group(1)) if match else None
                        slot = (encoded - 1) // 8 if encoded is not None and encoded % 8 == 1 else None
                        observed[name] = slot
                        check('abi.compiler_slot.' + name, slot == SLOTS[name],
                              expected=SLOTS[name], actual=slot, member_pointer=encoded)
                    report['compiler_slots'] = observed
                    compiler_offsets = {}
                    for name, expected in MEMBER_OFFSETS.items():
                        match = re.search(r'^_offset_' + re.escape(name) +
                                          r':[^\n]*\n(?:\s*##[^\n]*\n)*\s*\.quad\s+(\d+)',
                                          assembly, re.MULTILINE)
                        actual = int(match.group(1)) if match else None
                        compiler_offsets[name] = actual
                        check('abi.compiler_member_offset.' + name, actual == expected,
                              expected=expected, actual=actual)
                    report['compiler_member_offsets'] = compiler_offsets
            else:
                skipped('abi-compile', 'SDK lookup failed')

            graphics = args.kdk / 'System/Library/Extensions/IOGraphicsFamily.kext/IOGraphicsFamily'
            graphics_dwarf = args.kdk / 'System/Library/Extensions/IOGraphicsFamily.kext.dSYM/Contents/Resources/DWARF/IOGraphicsFamily'
            kernel = args.kdk / 'System/Library/Kernels/kernel'
            kernel_dwarf = args.kdk / 'System/Library/Kernels/kernel.dSYM/Contents/Resources/DWARF/kernel'
            pci = args.kdk / PROVIDERS['com.apple.iokit.IOPCIFamily']
            pci_dwarf = args.kdk / 'System/Library/Extensions/IOPCIFamily.kext.dSYM/Contents/Resources/DWARF/IOPCIFamily'
            for name, binary, dwarf in [('graphics', graphics, graphics_dwarf),
                                         ('kernel', kernel, kernel_dwarf), ('pci', pci, pci_dwarf)]:
                aok, a = run('uuid-' + name, ['xcrun', 'dwarfdump', '--uuid', binary])
                bok, b = run('uuid-' + name + '-dwarf', ['xcrun', 'dwarfdump', '--uuid', dwarf])
                def uuid(text):
                    match = re.search(r'UUID: ([0-9A-Fa-f-]+) \(x86_64\)', text)
                    return match.group(1).upper() if match else None
                check('abi.uuid.' + name, aok and bok and bool(uuid(a)) and uuid(a) == uuid(b),
                      binary=uuid(a), dwarf=uuid(b))
                report.setdefault('abi_artifacts', {})[str(dwarf)] = sha256(dwarf)
            dwarf_slots = {}
            dwarf_members = {}
            for cls, dwarf in [('IOFramebuffer', graphics_dwarf), ('IOService', kernel_dwarf),
                               ('IOPlatformExpert', kernel_dwarf)]:
                dok, dump = run('dwarf-' + cls, ['xcrun', 'dwarfdump', '--arch=x86_64',
                                               '--name=' + cls, '--show-children', dwarf])
                if dok:
                    for block in re.split(r'(?m)^\s*0x[0-9a-f]+:\s+DW_TAG_', dump):
                        if block.startswith('member') and cls == 'IOFramebuffer':
                            name = re.search(r'DW_AT_name\s+\("([^\"]+)"\)', block)
                            offset = re.search(r'DW_AT_data_member_location\s+\((0x[0-9a-f]+|\d+)\)', block)
                            if name and offset and name.group(1) in MEMBER_OFFSETS:
                                dwarf_members.setdefault(name.group(1), set()).add(int(offset.group(1), 0))
                        if not block.startswith('subprogram'):
                            continue
                        name = re.search(r'DW_AT_name\s+\("([^\"]+)"\)', block)
                        slot = re.search(r'DW_AT_vtable_elem_location[^\n]*DW_OP_constu\s+(0x[0-9a-f]+|\d+)', block)
                        if name and slot and name.group(1) in SLOTS and dwarf_slot_matches(cls, name.group(1), block):
                            dwarf_slots.setdefault(name.group(1), set()).add(int(slot.group(1), 0))
            for name, expected in SLOTS.items():
                observed = sorted(dwarf_slots.get(name, set()))
                check('abi.release_dwarf_slot.' + name, observed == [expected],
                      expected=expected, actual=observed)
            for name, expected in MEMBER_OFFSETS.items():
                observed = sorted(dwarf_members.get(name, set()))
                check('abi.release_dwarf_member_offset.' + name, observed == [expected],
                      expected=expected, actual=observed)

            if common:
                gpu_asm = args.output / 'GpuAbiProbe.s'
                gok, _ = run('gpu-abi-compile', common + ['-S', ROOT / 'drivers/GPU/tests/AbiProbe.cpp',
                                                        '-o', gpu_asm])
                if gok:
                    assembly = gpu_asm.read_text()
                    for prefix, values in [('slot', GPU_SLOTS), ('segment', GPU_SEGMENT)]:
                        for name, expected in values.items():
                            match = re.search(r'^_gpu_' + prefix + '_' + re.escape(name) +
                                              r':[^\n]*\n(?:\s*##[^\n]*\n)*\s*\.quad\s+(\d+)',
                                              assembly, re.MULTILINE)
                            raw = int(match.group(1)) if match else None
                            if raw is None and prefix == 'segment' and re.search(
                                    r'^_gpu_segment_' + re.escape(name) +
                                    r':[^\n]*\n(?:\s*##[^\n]*\n)*\s*\.space\s+8\b',
                                    assembly, re.MULTILINE):
                                raw = 0
                            if raw is None and prefix == 'segment' and re.search(
                                    r'^\s*\.zerofill\s+__DATA,__common,_gpu_segment_' +
                                    re.escape(name) + r',8,3\s*$', assembly, re.MULTILINE):
                                raw = 0
                            actual = ((raw - 1) // 8 if raw is not None and raw % 8 == 1 else None) if prefix == 'slot' else raw
                            check('gpu.abi.compiler_' + prefix + '.' + name, actual == expected,
                                  expected=expected, actual=actual)
                for cls, required in GPU_SLOT_CLASSES.items():
                    dok, dump = run('dwarf-' + cls, ['xcrun', 'dwarfdump', '--arch=x86_64',
                                                   '--name=' + cls, '--show-children',
                                                   pci_dwarf if cls == 'IOPCIDevice' else kernel_dwarf])
                    found = {}
                    for block in re.split(r'(?m)^\s*0x[0-9a-f]+:\s+DW_TAG_', dump):
                        if not block.startswith('subprogram'):
                            continue
                        name = re.search(r'DW_AT_name\s+\("([^\"]+)"\)', block)
                        slot = re.search(r'DW_AT_vtable_elem_location[^\n]*DW_OP_constu\s+(0x[0-9a-f]+|\d+)', block)
                        if name and slot:
                            linkage = re.search(r'DW_AT_linkage_name\s+\("([^\"]+)"\)', block)
                            required_linkage = GPU_METHOD_LINKAGES.get(name.group(1))
                            if required_linkage and (not linkage or linkage.group(1) != required_linkage):
                                continue
                            found.setdefault(name.group(1), set()).add(int(slot.group(1), 0))
                    for name in required:
                        # The no-argument overload precedes (start,length) in the
                        # release definition; audit both slots to detect drift.
                        expected = [0x5c, 0x5d] if name == 'getBytesNoCopy' else [GPU_SLOTS[name]]
                        actual = sorted(found.get(GPU_METHOD_NAMES.get(name, name), set()))
                        check('gpu.abi.release_slot.' + name, dok and actual == expected,
                              expected=expected, actual=actual)
                dok, dump = run('dwarf-SegmentOptions', ['xcrun', 'dwarfdump', '--arch=x86_64',
                                                       '--name=SegmentOptions', '--show-children', kernel_dwarf])
                found = {}
                for block in re.split(r'(?m)^\s*0x[0-9a-f]+:\s+DW_TAG_', dump):
                    name = re.search(r'DW_AT_name\s+\("([^\"]+)"\)', block)
                    if not name:
                        continue
                    if block.startswith('structure_type') and name.group(1) == 'SegmentOptions':
                        value = re.search(r'DW_AT_byte_size\s+\((0x[0-9a-f]+|\d+)\)', block)
                        key = 'size'
                    elif block.startswith('member'):
                        value = re.search(r'DW_AT_data_member_location\s+\((0x[0-9a-f]+|\d+)\)', block)
                        key = name.group(1)
                    else:
                        continue
                    if value:
                        found.setdefault(key, set()).add(int(value.group(1), 0))
                for name, expected in GPU_SEGMENT.items():
                    actual = sorted(found.get(name, set()))
                    check('gpu.abi.release_segment.' + name, dok and actual == [expected],
                          expected=expected, actual=actual)

            candidate_output = args.output / 'candidate'
            built, _ = run('candidate-build', [sys.executable, '-I', ROOT / 'tools/build-display.py',
                                              '--deps', args.deps, '--kdk', args.kdk,
                                              '--output', candidate_output])
            candidate = candidate_output / 'BigSurfDisplay.kext'
            if built:
                run('candidate-preflight', [sys.executable, '-I', ROOT / 'tools/preflight-display.py',
                                            '--deps', args.deps, '--kdk', args.kdk,
                                            '--candidate', candidate])
                build = json.loads((candidate_output / 'build.json').read_text())
                check('candidate.variant', build['variant'] == 'adopt' and build['bundle'] == 'framebuffer')
                compiles = build['commands'][:-1]
                check('candidate.variant_definitions', bool(common) and bool(compiles) and all(
                    command[len(common):len(common)+1] == ['-c'] for command in compiles))
                # #44: the framebuffer owns no PCI open, MMIO, BAR mapping or GPU controller. Its compiled
                # sources, and the drivers/Display headers they include, never name them.
                compiled = [Path(command[-3]).name for command in compiles]
                scanned, pending = set(), list(compiled)
                while pending:
                    name = pending.pop()
                    if name in scanned or not (SOURCE / name).is_file():
                        continue
                    scanned.add(name)
                    pending += re.findall(r'^\s*#\s*include\s*"([^"]+)"', (SOURCE / name).read_text(), re.MULTILINE)
                forbidden_source = {name: sorted(set(re.findall(
                    r'\bController\b|\bGpuController\b|mapDeviceMemoryWithRegister|inheritedFramebuffer|'
                    r'IOService::open\b|(?:->|\.)\s*open\s*\(|configRead\w*|\bBigSurfGpu\b',
                    (SOURCE / name).read_text()))) for name in sorted(scanned)}
                forbidden_source = {k: v for k, v in forbidden_source.items() if v}
                check('source.framebuffer_no_gpu_ownership', compiled == [
                    'DisplayCore.cpp', 'EarlyAdoption.cpp', 'KmsHead.cpp', 'BigSurfFramebuffer.cpp',
                    'BigSurfHeadFramebuffer.cpp', 'BacklightParameters.cpp', 'Module.cpp', 'ScanoutCopy.cpp']
                      and not forbidden_source and not any('/' in n for n in scanned) and
                      {'BigSurfFramebuffer.hpp', 'EarlyAdoption.hpp', 'DisplayCore.hpp'} <= scanned,
                      compiled=compiled, scanned=sorted(scanned), forbidden=forbidden_source)
                check('abi.identical_candidate_compiler_flags', bool(common) and bool(compiles) and
                      all(command[:len(common)] == common for command in compiles))
                # Audit independently of preflight-display's implementation.
                profile = json.loads((SOURCE / 'target-profile.json').read_text())
                exports = set()
                export_ok = True
                for library, relative in profile['libraries'].items():
                    symbolset = library in SYMBOLSETS
                    artifact_ok = relative in profile['kdk_files'] and (
                        relative == (SYMBOLSETS.get(library) if symbolset else PROVIDERS.get(library)))
                    artifact = args.kdk / relative
                    check('candidate.qualified_library_artifact.' + library, artifact_ok and
                          sha256(artifact) == profile['kdk_files'].get(relative))
                    if not artifact_ok:
                        export_ok = False
                        continue
                    ok, output = run('exports-' + library.rsplit('.', 1)[-1],
                                     ['xcrun', 'nm', '-arch', 'x86_64',
                                      '-gj' if symbolset else '-gUj', artifact])
                    export_ok &= ok
                    exports.update(output.splitlines())
                    if symbolset:
                        raw_ok, raw = run('symbolset-undefined-' + library.rsplit('.', 1)[-1],
                                          ['xcrun', 'nm', '-arch', 'x86_64', '-uj', artifact])
                        declared = set(raw.splitlines())
                        check('candidate.symbolset_undefined_names_retained.' + library,
                              ok and raw_ok and bool(declared) and declared <= set(output.splitlines()),
                              declared_undefined_count=len(declared))
                binary = candidate / 'Contents/MacOS/BigSurfDisplay'
                # The vtable still names inherited IOService::open/mapDeviceMemoryWithIndex; no GPU code links.
                ok, output = run('candidate-symbols', ['xcrun', 'nm', '-arch', 'x86_64', '-j', binary])
                gpu_symbols = sorted(s for s in output.splitlines()
                                     if re.search(r'BigSurfGpu|10Controller|configRead|mapDeviceMemoryWithRegister', s))
                check('candidate.no_gpu_symbols', ok and bool(output.strip()) and not gpu_symbols,
                      symbols=gpu_symbols)
                ok, output = run('independent-kpi-audit', ['xcrun', 'nm', '-arch', 'x86_64', '-uj', binary])
                unresolved = set(output.splitlines())
                missing = sorted(unresolved - exports)
                forbidden = sorted(unresolved & {'_PE_current_console', '_PE_state'})
                check('candidate.exact_declared_kpi_exports', ok and export_ok and bool(unresolved)
                      and not missing and not forbidden, missing=missing, forbidden=forbidden,
                      undefined_symbols=sorted(unresolved), export_count=len(exports))
                report['candidate_binary_sha256'] = sha256(binary)
                report['candidate_build_json_sha256'] = sha256(candidate_output / 'build.json')
            else:
                skipped('candidate-preflight', 'Candidate build failed; errors retained in candidate-build logs')
                skipped('independent-kpi-audit', 'Candidate build failed')

            # #36 route 2: org.bigsurf.DisplayEarly from the same sources, IOService only, Boot KC libraries.
            profile = json.loads((SOURCE / 'target-profile.json').read_text())
            early_output = args.output / 'candidate-early'
            built, _ = run('early-candidate-build', [sys.executable, '-I', ROOT / 'tools/build-display.py',
                                                    '--deps', args.deps, '--kdk', args.kdk, '--bundle', 'early',
                                                    '--output', early_output])
            early = early_output / 'BigSurfDisplayEarly.kext'
            if built:
                run('early-candidate-preflight', [sys.executable, '-I', ROOT / 'tools/preflight-display.py',
                                                  '--deps', args.deps, '--kdk', args.kdk, '--bundle', 'early',
                                                  '--candidate', early])
                build = json.loads((early_output / 'build.json').read_text())
                check('early.variant', build['variant'] == 'early' and build['bundle'] == 'early')
                compiles = build['commands'][:-1]
                check('early.variant_definitions', bool(common) and bool(compiles) and all(
                    command[len(common):len(common)+2] == ['-DBIGSURF_DISPLAY_EARLY=1', '-c']
                    for command in compiles))
                check('early.identical_candidate_compiler_flags', bool(common) and bool(compiles) and
                      all(command[:len(common)] == common for command in compiles))
                compiled = {Path(command[-3]).name for command in compiles}
                check('early.no_iographics_sources', not compiled & {
                    'BigSurfFramebuffer.cpp', 'EarlyAdoption.cpp', 'Module.cpp'},
                      compiled=sorted(compiled))
                info = __import__('plistlib').loads((early / 'Contents/Info.plist').read_bytes())
                source_info = __import__('plistlib').loads((SOURCE / 'early/Info.plist').read_bytes())
                check('early.info_plist_equals_source', info == source_info)
                # T-BOOTKC, independently of preflight-display: declared libraries are exactly the KPI
                # symbolsets plus IOPCIFamily, and no import resolves to an IOGraphicsFamily export.
                boot_kc = set(SYMBOLSETS) | {'com.apple.iokit.IOPCIFamily'}
                declared = set(info.get('OSBundleLibraries', {}))
                check('early.boot_kc_libraries', declared == boot_kc, declared=sorted(declared))
                ebinary = early / 'Contents/MacOS/BigSurfDisplayEarly'
                ok, output = run('early-independent-kpi-audit', ['xcrun', 'nm', '-arch', 'x86_64', '-uj', ebinary])
                unresolved = set(output.splitlines())
                declared_exports, export_ok = set(), True
                for library in sorted(declared & boot_kc):
                    relative = profile['libraries'].get(library)
                    symbolset = library in SYMBOLSETS
                    eok, eout = run('early-exports-' + library.rsplit('.', 1)[-1],
                                    ['xcrun', 'nm', '-arch', 'x86_64', '-gj' if symbolset else '-gUj',
                                     args.kdk / relative])
                    export_ok &= eok
                    declared_exports.update(eout.splitlines())
                gok, gout = run('early-exports-IOGraphicsFamily',
                                ['xcrun', 'nm', '-arch', 'x86_64', '-gUj', graphics])
                graphics_exports = set(gout.splitlines())
                missing = sorted(unresolved - declared_exports)
                foreign = sorted(unresolved & graphics_exports)
                forbidden = sorted(unresolved & {'_PE_current_console', '_PE_state'})
                check('early.exact_declared_kpi_exports', ok and export_ok and bool(unresolved) and not missing
                      and not forbidden, missing=missing, forbidden=forbidden, undefined_symbols=sorted(unresolved))
                check('early.T-BOOTKC_no_iographics_imports', ok and gok and bool(graphics_exports) and not foreign
                      and not any('IOFramebuffer' in s or 'IOGraphics' in s for s in unresolved), foreign=foreign)
                ok, disassembly = run('early-probe-completion-audit', [
                    'xcrun', 'llvm-objdump', '--macho', '--disassemble', '--dis-symname',
                    '__ZN19BigSurfDisplayProbe5entryEPvS0_', ebinary])
                instructions = [line for line in disassembly.splitlines()
                                if re.match(r'^\s*[0-9a-f]+:', line) and not re.search(r'\bnop[a-z]*\b', line)]
                check('early.probe_completion_tail_jump', ok and bool(instructions) and bool(
                    re.search(r'\bjmp\s+_IOLockUnlock\s*$', instructions[-1])))
                report['early_candidate_binary_sha256'] = sha256(ebinary)
                report['early_candidate_build_json_sha256'] = sha256(early_output / 'build.json')
            else:
                skipped('early-candidate-preflight', 'Early candidate build failed')
                skipped('early-independent-kpi-audit', 'Early candidate build failed')
    except Exception as error:
        # Always leave a single report even for a runner/parsing/filesystem error.
        check('runner.unhandled_error', False, error=repr(error))
    finally:
        required_stages = ['host-compile', 'host-run', 'framebuffer-compile', 'framebuffer-run']
        if not args.host_only:
            required_stages += ['input-preflight', 'abi-compile', 'dwarf-IOFramebuffer',
                                'gpu-abi-compile', 'dwarf-IODMACommand',
                                'dwarf-IOBufferMemoryDescriptor', 'dwarf-SegmentOptions',
                                'dwarf-IOCommandGate', 'dwarf-IOEventSource', 'dwarf-IOWorkLoop',
                                'dwarf-IOService', 'dwarf-IOPlatformExpert',
                                'candidate-build', 'candidate-preflight', 'independent-kpi-audit',
                                'early-candidate-build', 'early-candidate-preflight',
                                'early-independent-kpi-audit']
        present = {stage['name'] for stage in report['stages']}
        for stage in required_stages:
            if stage not in present:
                skipped(stage, 'Earlier runner error prevented this required stage')
        after = inventory()
        check('provenance.source_snapshot_unchanged', report['source_hashes'] == after)
        report['source_hashes_after'] = after
        report['finished_utc'] = datetime.now(timezone.utc).isoformat()
        report['counts'] = {verdict: sum(c['verdict'] == verdict for c in report['cases'])
                            for verdict in ('PASS', 'FAIL')}
        report['counts']['NOT RUN'] = len(report['deferred']) + sum(
            s['verdict'] == 'NOT RUN' for s in report['stages'])
        report['offline_verdict'] = offline_verdict(report['stages'], report['cases'],
                                                    required_stages, args.host_only)
        report['evidence_hashes'] = {str(p.relative_to(args.output)): sha256(p)
                                     for p in sorted(args.output.rglob('*')) if p.is_file()}
        path = args.output / 'report.json'
        path.write_text(json.dumps(report, indent=2) + '\n')
        print(json.dumps({'report': str(path), 'offline_verdict': report['offline_verdict'],
                          'counts': report['counts'], 'hardware_qualified': False}))
    return int(report['offline_verdict'] == 'FAIL')


if __name__ == '__main__':
    raise SystemExit(main())
