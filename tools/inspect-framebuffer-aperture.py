#!/usr/bin/env python3
"""Capture exact-target aperture consumers and kernel mapping evidence, offline."""
import argparse
import hashlib
import json
import os
from pathlib import Path
import re
import subprocess

ROOT = Path(__file__).resolve().parents[1]
GRAPHICS = 'System/Library/Extensions/IOGraphicsFamily.kext/IOGraphicsFamily'
KERNEL = 'System/Library/Kernels/kernel'
KERNEL_SYMBOLS = {
    'console': '_initialize_screen',
    'platform-console': '__ZN16IOPlatformExpert14setConsoleInfoEP8PE_Videoj',
    'mapping-owner': '__ZN11IOMemoryMap19setMemoryDescriptorEP18IOMemoryDescriptory',
    'make-mapping': '__ZN18IOMemoryDescriptor11makeMappingEPS_P4taskyjyy',
    'create-mapping': '__ZN18IOMemoryDescriptor19createMappingInTaskEP4taskyjyy',
    'buffer-free': '__ZN24IOBufferMemoryDescriptor4freeEv',
}


def digest(path):
    return hashlib.sha256(path.read_bytes()).hexdigest()


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--kdk', type=Path, default=ROOT / 'build/kdk-25G241-expanded/KDK.pkg/Payload')
    parser.add_argument('--output', type=Path, required=True)
    args = parser.parse_args()
    if args.output.exists():
        parser.error('output must not exist')
    profile = json.loads((ROOT / 'drivers/Display/target-profile.json').read_text())
    identities = {}
    for relative in (GRAPHICS, KERNEL):
        actual = digest(args.kdk / relative)
        if actual != profile['kdk_files'][relative]:
            parser.error('exact-target binary hash mismatch: ' + relative)
        identities[relative] = actual
    args.output.mkdir(parents=True)
    env = dict(os.environ, DEVELOPER_DIR='/Applications/Xcode.app/Contents/Developer')
    commands = []

    def run(name, argv):
        result = subprocess.run(argv, text=True, capture_output=True, env=env, timeout=120)
        (args.output / (name + '.stdout')).write_text(result.stdout)
        (args.output / (name + '.stderr')).write_text(result.stderr)
        commands.append({'name': name, 'argv': list(map(str, argv)), 'exit': result.returncode})
        result.check_returncode()
        return result.stdout

    # otool's linear decode can run through jump-table bytes and miss the next
    # function entry (including getVRAMRange on this exact image). LLVM resumes
    # at symbol boundaries. Restrict fat binaries to the qualified architecture.
    assembly = run('graphics', ['xcrun', 'llvm-objdump', '--arch=x86_64', '--disassemble',
                                '--no-show-raw-insn', '--print-imm-hex', '--symbolize-operands',
                                args.kdk / GRAPHICS])
    functions = {}
    current = None
    for line in assembly.splitlines():
        if line.startswith('__') and line.endswith(':'):
            current = line[:-1]
            functions[current] = []
        elif current:
            functions[current].append(line)
    consumers = []
    for symbol, lines in functions.items():
        sites = [line for line in lines if re.search(r'\b(callq|jmp)\s+', line) and (
            'getApertureRangeWithLengthEiy' in line or re.search(r'\*0x9(?:a8|b0)\(', line))]
        if sites:
            consumers.append({'symbol': symbol, 'sites': sites})
    if not any(c['symbol']=='__ZN13IOFramebuffer12getVRAMRangeEv' for c in consumers):
        raise ValueError('getVRAMRange boundary/call was not decoded')
    for name, symbol in KERNEL_SYMBOLS.items():
        output = run(name, ['xcrun', 'llvm-objdump', '--arch=x86_64', '--macho', '--disassemble',
                            '--dis-symname', symbol, args.kdk / KERNEL])
        if symbol + ':' not in output:
            raise ValueError('missing kernel evidence: ' + symbol)
    report = {
        'schema': 1, 'target': profile.get('target', '25G241 x86_64'),
        'binary_hashes': identities, 'commands': commands, 'aperture_consumers': consumers,
        'inventory_complete': True, 'scattered_aperture_qualified': False,
        'hardware_accessed': False,
        'limitations': [
            'Call-site inventory is evidence for manual data-flow review, not a proof of ABI safety.',
            'Transitive mapping/cache/console/panic consumers and surviving user maps require qualification.',
            'No descriptor bridge, plane switch or kernel binary was loaded or executed.',
        ],
    }
    report['evidence_hashes'] = {p.name: digest(p) for p in sorted(args.output.iterdir()) if p.is_file()}
    (args.output / 'report.json').write_text(json.dumps(report, indent=2) + '\n')
    print(json.dumps({'report': str(args.output / 'report.json'),
                      'aperture_consumers': len(consumers), 'scattered_aperture_qualified': False}))


if __name__ == '__main__':
    main()
