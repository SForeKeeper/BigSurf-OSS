#!/usr/bin/env python3
"""Build the BigSurf TCC Probe app (tools/tcc-probe, #1073) into a fresh output directory; never installs or
starts anything. Run with python3 -I.

  build-tcc-probe.py --output DIR [--developer-dir D]

DIR/BigSurf TCC Probe.app: x86_64, macOS 26.0, ad-hoc signed without the hardened runtime, and DIR/build.json
with its CDHash and input hashes, and DIR/toolchain.json. The toolchain must meet config/toolchain.json's `tool`
profile (Apple clang 17 and the macOS 26 SDK at least, what macOS 26's Command Line Tools offer).

A Surface run copies the app outside /Library/GPUBundles and /Library/Application Support/BigSurf/Bluetooth/bin
(BigSurfAMFI stamps files only there) and opens it in the console user's session; tccd's log then shows how a
third-party microphone request is decided.
"""
import argparse
import hashlib
import importlib.util
import json
import os
from pathlib import Path
import re
import shutil
import subprocess

ROOT = Path(__file__).resolve().parent.parent
SRC = ROOT / 'tools/tcc-probe'
MINIMUM_MACOS = '26.0'
TARGET = 'x86_64-apple-macos' + MINIMUM_MACOS
APP = 'BigSurf TCC Probe.app'
EXECUTABLE = 'TCCProbe'
APP_ID = 'org.bigsurf.tcc-probe'


def load_toolchain():
    spec = importlib.util.spec_from_file_location('bigsurf_toolchain', ROOT / 'tools/toolchain.py')
    module = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(module)
    return module


def digest(path):
    return hashlib.sha256(Path(path).read_bytes()).hexdigest()


def fresh(output):
    output = output.resolve()
    if output == ROOT / 'refs' or ROOT / 'refs' in output.parents:
        raise SystemExit('Output cannot be inside refs/')
    if output.exists():
        raise SystemExit('Choose a fresh output directory')
    output.mkdir(parents=True, mode=0o700)
    return output


def main():
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument('--output', type=Path, required=True)
    parser.add_argument('--developer-dir', help='developer directory (default DEVELOPER_DIR, else xcode-select -p)')
    args = parser.parse_args()
    if os.geteuid() == 0:
        raise SystemExit('Run without root')
    toolchain = load_toolchain()
    env, sdk, found = toolchain.require(parser, args.developer_dir, profile='tool')
    output = fresh(args.output)
    env['TMPDIR'] = str(output)   # the exec shell's TMPDIR can name a directory that does not exist
    app = output / APP
    (app / 'Contents/MacOS').mkdir(parents=True)
    binary = app / 'Contents/MacOS' / EXECUTABLE
    subprocess.run([toolchain.XCRUN, 'clang', '-isysroot', sdk, '-target', TARGET, '-fobjc-arc', '-Wall', '-Wextra',
                    '-Werror', '-O2', str(SRC / 'main.m'), '-framework', 'AppKit', '-framework', 'AVFoundation',
                    '-o', str(binary)], env=env, check=True)
    subprocess.run(['lipo', str(binary), '-verify_arch', 'x86_64'], env=env, check=True)
    shutil.copyfile(SRC / 'Info.plist', app / 'Contents/Info.plist')
    (app / 'Contents/PkgInfo').write_bytes(b'APPL????')
    subprocess.run(['plutil', '-lint', str(app / 'Contents/Info.plist')], check=True, stdout=subprocess.DEVNULL)
    # No hardened runtime: under it TCC also requires the com.apple.security.device.audio-input entitlement, and a
    # request without it is denied whatever AMFI did, which would hide the decision the run reads.
    subprocess.run(['codesign', '--force', '--sign', '-', '--timestamp=none', '--identifier', APP_ID, str(app)],
                   env=env, check=True)
    subprocess.run(['codesign', '--verify', '--strict', str(app)], check=True)
    info = subprocess.run(['codesign', '-dvvv', str(app)], capture_output=True, text=True, check=True).stderr
    if 'Signature=adhoc' not in info or 'runtime' in re.search(r'^CodeDirectory .*$', info, re.M).group(0):
        raise SystemExit('Unexpected code signature on ' + str(app))
    cdhash = re.search(r'^CDHash=([0-9a-f]+)$', info, re.M).group(1)
    toolchain.record(output, found)
    manifest = {'component': 'BigSurf TCC Probe (#1073)', 'architecture': 'x86_64', 'minimum_macos': MINIMUM_MACOS,
                'sdk': sdk, 'clang': found['clang'], 'app': APP, 'identifier': APP_ID,
                'signature': 'ad-hoc, no hardened runtime', 'cdhash': cdhash, 'executable_sha256': digest(binary),
                'inputs': {str(p.relative_to(ROOT)): digest(p)
                           for p in sorted(SRC.rglob('*')) + [Path(__file__).resolve()] if p.is_file()}}
    (output / 'build.json').write_text(json.dumps(manifest, indent=2) + '\n')
    print(app)
    print('CDHash', cdhash)


if __name__ == '__main__':
    main()
