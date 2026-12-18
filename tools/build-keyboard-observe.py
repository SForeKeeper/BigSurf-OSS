#!/usr/bin/env python3
"""Build/sign the bounded x86_64 keyboard observer and run its host tests (#703).

No downloads, installation, device access or permission requests. Run with -I.
"""
import argparse
import hashlib
import json
import pathlib
import subprocess
import sys

ROOT = pathlib.Path(__file__).resolve().parent.parent
SOURCE = ROOT / 'userspace/BigSurfBluetooth/usb'


def run(args):
    subprocess.run([str(x) for x in args], check=True)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--output', type=pathlib.Path, required=True)
    args = parser.parse_args()
    output = args.output.resolve()
    output.mkdir(parents=True, exist_ok=False)
    common = ['/usr/bin/xcrun', 'clang', '-Wall', '-Wextra', '-Werror', '-O2', '-g',
              '-framework', 'IOKit', '-framework', 'CoreFoundation']
    binary = output / 'bigsurf-keyboard-observe'
    run(common + ['-target', 'x86_64-apple-macos11.0', SOURCE / 'BTUSBKeyboardObserve.m',
                  SOURCE / 'BTUSBKeyboardObserve.c', '-o', binary])
    run(['/usr/bin/codesign', '--force', '--sign', '-', '--identifier', 'org.bigsurf.keyboard-observe', binary])
    run(['/usr/bin/codesign', '--verify', '--strict', binary])
    tests = output / 'keyboard-observe-tests'
    run(common + [SOURCE / 'tests/BTUSBKeyboardObserveTests.m', SOURCE / 'BTUSBKeyboardObserve.c', '-o', tests])
    run([tests])
    run([sys.executable, '-I', ROOT / 'tools/tests/test_keyboard_observe.py'])
    sources = [SOURCE / name for name in ('BTUSBKeyboardObserve.h', 'BTUSBKeyboardObserve.c', 'BTUSBKeyboardObserve.m',
                                         'tests/BTUSBKeyboardObserveTests.m')]
    sources += [ROOT / 'tools' / name for name in ('keyboard-observe.py', 'tests/test_keyboard_observe.py', 'build-keyboard-observe.py')]
    pins = {str(p.relative_to(ROOT)): hashlib.sha256(p.read_bytes()).hexdigest() for p in sources}
    metadata = dict(binary_sha256=hashlib.sha256(binary.read_bytes()).hexdigest(),
                    source_sha256=pins, arch='x86_64', deployment_target='11.0',
                    signing_identifier='org.bigsurf.keyboard-observe', signing='ad-hoc, no entitlements')
    (output / 'build.json').write_text(json.dumps(metadata, indent=2) + '\n')
    print(json.dumps(dict(binary=str(binary), binary_sha256=metadata['binary_sha256'])))


if __name__ == '__main__':
    main()
