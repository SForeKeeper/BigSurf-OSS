#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
"""Exercise Thunderbolt, watchdog and heartbeat logic on the host."""

import argparse
import os
from pathlib import Path
import subprocess
import tempfile

ROOT = Path(__file__).resolve().parents[1]
THUNDERBOLT = ROOT / 'kexts/BigSurfThunderbolt/tests'
WATCHDOG = ROOT / 'kexts/BigSurfWatchdog/tests'
HEARTBEAT = ROOT / 'userspace/BigSurfWatchdog'
SUITES = {
    'thunderbolt': [THUNDERBOLT / (name + 'Tests.cpp') for name in (
        'AmlField', 'FirmwareCm', 'ConnectTopology', 'NativeControl', 'NativeStandby', 'BootDiscovery')],
    'watchdog': [WATCHDOG / 'WatchdogTests.cpp', HEARTBEAT / 'tests/TdrSpoolTests.c'],
}


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--target', choices=SUITES)
    args = parser.parse_args()
    sources = SUITES[args.target] if args.target else SUITES['thunderbolt'] + SUITES['watchdog']
    env = dict(os.environ, ASAN_OPTIONS='halt_on_error=1', UBSAN_OPTIONS='halt_on_error=1')
    flags = ['-Wall', '-Wextra', '-Werror', '-fsanitize=address,undefined',
             '-fno-sanitize-recover=all', '-fno-omit-frame-pointer']
    with tempfile.TemporaryDirectory(prefix='bigsurf-platform-') as tmp:
        for src in sources:
            print(f'[{src.stem}]', flush=True)
            binary = Path(tmp) / src.stem
            run = [str(binary)]
            if src.suffix == '.c':
                compile_args = ['clang', '-std=c11', '-I', str(HEARTBEAT)]
                spool = Path(tmp) / 'spool'
                spool.mkdir()
                run.append(str(spool))
            else:
                compile_args = ['clang++', '-std=c++17']
            subprocess.run([*compile_args, *flags, str(src), '-o', str(binary)], check=True, env=env)
            subprocess.run(run, check=True, env=env, cwd=tmp)
    print(f'{len(sources)} platform host suites passed.')


if __name__ == '__main__':
    main()
