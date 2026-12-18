#!/usr/bin/env python3
"""Compile and execute owned GPU host tests; never load a kext or access hardware."""
import argparse
import hashlib
import json
import os
from pathlib import Path
import subprocess

ROOT = Path(__file__).resolve().parents[1]


def snapshot():
    paths = sorted(p for p in (ROOT / 'drivers/GPU').rglob('*') if p.is_file())
    paths += [Path(__file__).resolve()]
    return {str(p.relative_to(ROOT)): hashlib.sha256(p.read_bytes()).hexdigest() for p in paths}


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--output', type=Path, required=True)
    args = parser.parse_args()
    if args.output.exists():
        parser.error('output must not exist')
    output = args.output.resolve()
    output.mkdir(parents=True)
    tmp = output / 'tmp'
    tmp.mkdir()
    before = snapshot()
    env = dict(os.environ, TMPDIR=str(tmp), ASAN_OPTIONS='detect_leaks=0',
               DEVELOPER_DIR='/Applications/Xcode.app/Contents/Developer')
    binary = output / 'memory-tests'
    service_binary = output / 'service-tests'
    controller_binary = output / 'controller-tests'
    dma_binary = output / 'dma-tests'
    commands = [
        ['xcrun', 'clang++', '-std=c++14', '-Wall', '-Wextra', '-Werror', '-g',
         '-fsanitize=address,undefined', str(ROOT / 'drivers/GPU/GpuMemory.cpp'),
         str(ROOT / 'drivers/GPU/GpuBuffer.cpp'),
         str(ROOT / 'drivers/GPU/GpuRegisters.cpp'),
         str(ROOT / 'drivers/GPU/tests/MemoryTests.cpp'),
         str(ROOT / 'drivers/GPU/tests/RegisterTests.cpp'), '-o', str(binary)],
        [str(binary)],
        ['xcrun', 'clang++', '-std=c++14', '-Wall', '-Wextra', '-Werror', '-g',
         '-fsanitize=address,undefined', '-DBIGSURF_GPU_SERVICE_HOST',
         str(ROOT / 'drivers/GPU/GpuMemory.cpp'), str(ROOT / 'drivers/GPU/GpuBuffer.cpp'),
         str(ROOT / 'drivers/GPU/GpuRegisters.cpp'), str(ROOT / 'drivers/GPU/GpuService.cpp'),
         str(ROOT / 'drivers/GPU/GpuExercise.cpp'),
         str(ROOT / 'drivers/GPU/tests/ServiceTests.cpp'), '-o', str(service_binary)],
        [str(service_binary)],
        ['xcrun', 'clang++', '-std=c++14', '-Wall', '-Wextra', '-Werror', '-g',
         '-fsanitize=address,undefined', '-DBIGSURF_GPU_SERVICE_HOST', '-DBIGSURF_GPU_CONTROLLER_HOST',
         str(ROOT / 'drivers/GPU/GpuMemory.cpp'), str(ROOT / 'drivers/GPU/GpuBuffer.cpp'),
         str(ROOT / 'drivers/GPU/GpuRegisters.cpp'), str(ROOT / 'drivers/GPU/GpuService.cpp'),
         str(ROOT / 'drivers/GPU/GpuExercise.cpp'), str(ROOT / 'drivers/GPU/GpuController.cpp'),
         str(ROOT / 'drivers/GPU/tests/ControllerTests.cpp'), '-o', str(controller_binary)],
        [str(controller_binary)],
        ['xcrun', 'clang++', '-std=c++14', '-Wall', '-Wextra', '-Werror', '-g',
         '-fsanitize=address,undefined', '-DBIGSURF_GPU_DMA_HOST',
         str(ROOT / 'drivers/GPU/GpuDma.cpp'), str(ROOT / 'drivers/GPU/tests/DmaTests.cpp'),
         '-o', str(dma_binary)],
        [str(dma_binary)],
    ]
    records = []
    suites = []
    for i, command in enumerate(commands):
        result = subprocess.run(command, env=env, capture_output=True, timeout=120)
        (output / f'{i}.stdout').write_bytes(result.stdout)
        (output / f'{i}.stderr').write_bytes(result.stderr)
        records.append({'argv': command, 'exit': result.returncode})
        if result.returncode:
            break
        if i % 2 == 1:
            suites.append(json.loads(result.stdout))
    verdicts = {kind: sum(s.get(kind, 0) for s in suites) for kind in ('PASS', 'FAIL')}
    passed = (len(records) == len(commands) and all(r['exit'] == 0 for r in records) and
              len(suites) == len(commands)//2 and all(s.get('PASS', 0) > 0 and s.get('FAIL') == 0 for s in suites)
              and snapshot() == before)
    report = {'source_hashes': before, 'commands': records, 'verdicts': verdicts, 'suites': suites,
              'passed': passed, 'hardware_qualified': False,
              'limitations': ['No IOKit allocator, MMIO, DMA mapper or GPU executed.',
                              'Address allocator/GGTT/buffer lifetime checks are host-only.',
                              'Service state machine uses instrumented kernel ports, not real IOKit.',
                              'Controller lifetime tests use modeled PCI/lock/MMIO ports with the production memory service.',
                              'Fault test intentionally retains two quarantined buffer allocations.',
                              'LeakSanitizer disabled for macOS; ASan/UBSan enabled.']}
    (output / 'report.json').write_text(json.dumps(report, indent=2) + '\n')
    print(json.dumps({'report': str(output / 'report.json'), 'passed': passed, 'verdicts': verdicts}))
    return 0 if passed else 1


if __name__ == '__main__':
    raise SystemExit(main())
