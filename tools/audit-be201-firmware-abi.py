#!/usr/bin/env python3
"""Audit Wi-Fi BIOS-reader imports and native call sites; never load a driver.

Run with python3 -I. This supplements, not replaces, the controller vtable audit
and hardware acceptance. Only the x86_64 25G241 EFI interface is supported.
"""
import argparse
import hashlib
import json
from pathlib import Path
import plistlib
import re
import struct
import subprocess

ROOT = Path(__file__).resolve().parents[1]
EFI_GET = '__ZNK15AppleEFIRuntime11getVariableEPKsPK8EFI_GUIDPjS5_Pv'
ACPI_EVALUATE = '__ZN20IOACPIPlatformDevice14evaluateObjectEPKcPP8OSObjectS4_jj'
AUDITED_PROVIDERS = {
    'com.apple.driver.AppleACPIPlatform': '2aca15a9fe4dc5821f99c0fc3b4119332b1a3c716e49144b259db9a6c910a669',
    'com.apple.iokit.IOACPIFamily': 'd0b94980684c147e8b973d87fe9b7610d9cc2017cd11da4233ac66a65fc7cad6',
    'com.apple.driver.AppleEFIRuntime': '3a62dd89e9735ceb44173d24f4e319befe3e915824cc456010630f1e16442739',
}


def digest(path):
    return hashlib.sha256(path.read_bytes()).hexdigest()


def vtable_slot(path, wanted, slot):
    """Resolve a Mach-O vtable entry through symbols and external relocations."""
    data = path.read_bytes()
    if data[:4] == b'\xca\xfe\xba\xbe':
        for i in range(struct.unpack_from('>I', data, 4)[0]):
            cpu, _, offset, size, _ = struct.unpack_from('>IIIII', data, 8 + 20*i)
            if cpu == 0x1000007:
                data = data[offset:offset+size]
                break
    if data[:4] != b'\xcf\xfa\xed\xfe' or struct.unpack_from('<I', data, 4)[0] != 0x1000007:
        raise ValueError('Expected x86_64 Mach-O: ' + str(path))
    sections, external = [], (0, 0)
    position = 32
    symbols_table = None
    for _ in range(struct.unpack_from('<I', data, 16)[0]):
        command, size = struct.unpack_from('<II', data, position)
        if command == 0x19:
            for i in range(struct.unpack_from('<I', data, position+64)[0]):
                fields = struct.unpack_from('<16s16sQQIIII', data, position+72+80*i)
                sections.append(fields[2:])
        elif command == 2:
            symbols_table = struct.unpack_from('<IIII', data, position+8)
        elif command == 0xb:
            external = struct.unpack_from('<II', data, position+64)
        position += size
    if symbols_table is None:
        raise ValueError('No symbol table')
    offset, count, strings, _ = symbols_table
    symbols = []
    for i in range(count):
        index, kind, section, _, value = struct.unpack_from('<IBBHQ', data, offset+16*i)
        end = data.index(b'\0', strings+index)
        defined = section if kind & 0x0e == 0x0e and not kind & 0xe0 else 0
        symbols.append((data[strings+index:end].decode(), value, defined))
    _, table, _ = next(s for s in symbols if s[0] == wanted and s[2])
    address = table + 16 + slot
    start, size, file_offset, _, reloc_offset, reloc_count = next(s for s in sections if s[0] <= address < s[0]+s[1])
    for base, offset, count in ((start, reloc_offset, reloc_count), (0, *external)):
        for i in range(count):
            relative, info = struct.unpack_from('<II', data, offset+8*i)
            if base+relative == address and info & (1 << 27):
                return symbols[info & 0xffffff][0]
    value = struct.unpack_from('<Q', data, file_offset+address-start)[0]
    return next(s[0] for s in symbols if s[0] and s[1] == value and s[2])


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--build', type=Path, required=True)
    parser.add_argument('--kdk', type=Path, default=ROOT/'build/kdk-25G241-expanded/KDK.pkg/Payload')
    parser.add_argument('--output', type=Path, required=True)
    args = parser.parse_args()
    contents = args.build/'BigSurfWiFi.kext/Contents'
    binary = contents/'MacOS/BigSurfWiFi'
    info = plistlib.loads((contents/'Info.plist').read_bytes())
    errors, providers = [], {}
    report = {'hardware_tested': False, 'native_calls_executed': False,
              'audit_sha256': digest(Path(__file__).resolve()), 'binary_sha256': digest(binary),
              'info_sha256': digest(contents/'Info.plist'), 'providers': providers, 'errors': errors}

    def symbols(path, flag):
        return set(subprocess.check_output(['xcrun', 'nm', '-arch', 'x86_64', flag, str(path)],
                                          text=True, stderr=subprocess.PIPE).splitlines())

    exports = {}
    for name in ('IOKit', 'BSDKernel', 'Libkern', 'Mach'):
        bundle = args.kdk/('System/Library/Extensions/System.kext/PlugIns/'+name+'.kext')
        metadata = plistlib.loads((bundle/'Info.plist').read_bytes())
        identifier = metadata['CFBundleIdentifier']
        exports[identifier] = symbols(bundle/name, '-gj')
        providers[identifier] = {'path': str(bundle/name), 'sha256': digest(bundle/name)}
    for name in ('IOPCIFamily', 'IONetworkingFamily', 'IOACPIFamily', 'AppleEFIRuntime', 'AppleACPIPlatform'):
        bundle = args.kdk/('System/Library/Extensions/'+name+'.kext/Contents')
        metadata = plistlib.loads((bundle/'Info.plist').read_bytes())
        identifier = metadata['CFBundleIdentifier']
        exports[identifier] = symbols(bundle/'MacOS'/name, '-gUj')
        providers[identifier] = {'path': str(bundle/'MacOS'/name), 'sha256': digest(bundle/'MacOS'/name)}
    if any(providers[name]['sha256'] != expected for name, expected in AUDITED_PROVIDERS.items()):
        errors.append('Native firmware providers differ from audited 25G241 binaries')
    imports = symbols(binary, '-uj')
    declared = info['OSBundleLibraries']
    report['resolution'] = {symbol: sorted(p for p in declared if symbol in exports.get(p, set())) for symbol in sorted(imports)}
    missing = [s for s, p in report['resolution'].items() if not p]
    kernel = args.kdk/'System/Library/Kernels/kernel'
    backing = symbols(kernel, '-gUj')
    unbacked = [s for s, p in report['resolution'].items() if p and all(n.startswith('com.apple.kpi.') for n in p) and s not in backing]
    report.update(import_count=len(imports), missing_imports=missing, missing_kernel_backing=unbacked, kernel_sha256=digest(kernel))
    if report['kernel_sha256'] != '7004ebc1020a5c7e3f075c631507f31fdc0ce3fe02e9f01f42dce1d178770a08':
        errors.append('Kernel differs from audited 25G241 image')
    if missing or unbacked:
        errors.append('Imports unresolved through declared dependencies or kernel backing')
    if declared != plistlib.loads((ROOT/'kexts/BigSurfWiFi/Info.plist').read_bytes())['OSBundleLibraries']:
        errors.append('Built and source dependencies differ')
    provenance = contents/'Resources/build-provenance.json'
    report['inputs'] = {p['source']: p['sha256'] for p in json.loads(provenance.read_text())['sources']}
    if any(not Path(p).is_file() or digest(Path(p)) != sha for p, sha in report['inputs'].items()):
        errors.append('Current inputs differ from built sources')
    objects = list((args.build/'objects').glob('*-PlatformFirmware.o'))
    if len(objects) != 1:
        raise ValueError('Expected one PlatformFirmware object')
    disassembly = subprocess.check_output(['xcrun', 'llvm-objdump', '--disassemble', '--reloc', str(objects[0])], text=True)
    calls = disassembly.count('X86_64_RELOC_BRANCH\t'+EFI_GET)
    acpi = Path(providers['com.apple.iokit.IOACPIFamily']['path'])
    actual = vtable_slot(acpi, '__ZTV20IOACPIPlatformDevice', 0x8c0)
    report.update(platform_object_sha256=digest(objects[0]), efi_direct_calls=calls,
                  acpi_evaluate_slot='0x8c0', acpi_evaluate_symbol=actual)
    # SPLC and the shared WRDS/EWRD/WGDS reader each compile a query/read pair.
    if calls != 4 or EFI_GET not in imports or EFI_GET not in exports['com.apple.driver.AppleEFIRuntime']:
        errors.append('EFI query/read do not bind to the audited exported wrapper')
    if actual != ACPI_EVALUATE or not re.search(r'callq\s+\*0x8c0\(', disassembly):
        errors.append('Compiled ACPI call does not match target evaluateObject slot')
    if any('setVariable' in s or 'gPEEFIRuntimeServices' in s for s in imports):
        errors.append('Unexpected EFI write or direct runtime-table dependency')
    report['verdict'] = 'fail' if errors else 'pass'
    args.output.parent.mkdir(parents=True, exist_ok=True)
    args.output.write_text(json.dumps(report, indent=2)+'\n')
    print(json.dumps({k: report[k] for k in ('verdict', 'binary_sha256', 'import_count', 'efi_direct_calls', 'acpi_evaluate_slot', 'errors')}, indent=2))
    if errors:
        raise SystemExit(1)


if __name__ == '__main__':
    main()
