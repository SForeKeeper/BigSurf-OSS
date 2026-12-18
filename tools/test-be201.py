#!/usr/bin/env python3
"""Run BE201 host protocol tests under sanitizers, without loading either kext."""
from pathlib import Path
import os
import subprocess
import tempfile

ROOT = Path(__file__).resolve().parent.parent


def main():
    env = dict(os.environ, DEVELOPER_DIR='/Applications/Xcode.app/Contents/Developer')
    with tempfile.TemporaryDirectory(prefix='bigsurf-be201-tests-') as temporary:
        env['TMPDIR'] = temporary
        for target in ('BE201WiFi', 'BE201Bluetooth'):
            tests = sorted((ROOT / 'diagnostics' / target / 'tests').glob('*.cpp'))
            if not tests:
                raise SystemExit(f'No tests found for {target}')
            for test in tests:
                binary = Path(temporary) / (target + '-' + test.stem)
                subprocess.run(['xcrun', 'clang++', '-std=c++17', '-Wall', '-Wextra', '-Werror',
                                '-fsanitize=address,undefined', '-fno-omit-frame-pointer',
                                '-I', str(test.parent.parent), str(test), '-o', str(binary)], env=env, check=True)
                args = [str(binary)]
                if target == 'BE201WiFi' and test.stem == 'BootCoreTests':
                    args.append(str(ROOT / 'refs/linux-firmware/intel/iwlwifi/iwlwifi-bz-b0-fm-c0-c107.ucode'))
                    args.append(str(ROOT / 'refs/linux-firmware/intel/iwlwifi/iwlwifi-bz-b0-fm-c0.pnvm'))
                if target == 'BE201Bluetooth' and test.stem == 'firmware_test':
                    args.extend(str(ROOT / 'refs/linux-firmware/intel' / name) for name in
                                ('ibt-0190-0291-iml.sfi', 'ibt-0190-0291-pci.sfi', 'ibt-0190-0291-pci.ddc'))
                subprocess.run(args, env=env, check=True)
        subprocess.run(['bash', '-n', str(ROOT / 'tools/collect-be201-linux.sh')], check=True)


if __name__ == '__main__': main()
