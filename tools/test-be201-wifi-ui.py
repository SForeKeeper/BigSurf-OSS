#!/usr/bin/env python3
"""Host tests for the BigSurf WiFi menu-bar app; never installs or touches a radio.

Builds userspace/BigSurfWiFiUI/tests with ASan/UBSan for x86_64 (run under
Rosetta on arm64 hosts) and runs them:
  * view-model tests against a fake broker: state transitions, error mapping,
    security-mode choice, secret handling;
  * the app's ControlBroker and WiFiController over real anonymous XPC into the
    broker's own ControlServer, BrokerExecutor and ProfileStore (host fixture,
    injected supplicant/kernel backend), i.e. protocol v2 round trips through
    the shipped client code against the broker's definitions.
With --ui-build it also checks that build's manifest against the current
sources and its bundle/LaunchAgent contents. Writes OUTPUT/tests.json.
"""
import argparse
import hashlib
import json
import os
from pathlib import Path
import plistlib
import subprocess

ROOT = Path(__file__).resolve().parent.parent
SUPPLICANT = ROOT/'userspace/BigSurfSupplicant'
UI = ROOT/'userspace/BigSurfWiFiUI'
C_UNITS = [SUPPLICANT/n for n in ('ControlClient.c', 'ControlPolicy.c', 'ServiceConfig.c', 'SecretStore.c',
                                  'BrokerExecutor.c', 'ControlServer.c', 'ProfileStore.c')] + [UI/'tests/BrokerFixture.c']
SWIFT = sorted((UI/'Sources').glob('*.swift')) + sorted((UI/'tests').glob('*.swift'))


def digest(path):
    return hashlib.sha256(Path(path).read_bytes()).hexdigest()


def check_build(build):
    manifest = json.loads((build/'build.json').read_text())
    for path, expected in manifest['inputs'].items():
        if digest(ROOT/path) != expected:
            raise SystemExit('UI build is stale: '+path)
    for path, expected in manifest['package_files'].items():
        if digest(build/'package'/path) != expected:
            raise SystemExit('UI package file differs from its manifest: '+path)
    app = build/'package/ui/BigSurfWiFi.app'
    subprocess.run(['codesign', '--verify', '--strict', '--deep', str(app)], check=True)
    info = plistlib.loads((app/'Contents/Info.plist').read_bytes())
    agent = plistlib.loads((build/'package/launchd/org.bigsurf.wifi.ui.plist').read_bytes())
    assert info['LSUIElement'] is True and info['CFBundleIdentifier'] == 'org.bigsurf.wifi.ui'
    assert agent['ProgramArguments'] == [manifest['installed_executable']]
    assert agent['LimitLoadToSessionType'] == 'Aqua' and agent['KeepAlive'] == {'SuccessfulExit': False}
    strings = subprocess.check_output(['strings', '-a', str(app/'Contents/MacOS/BigSurfWiFi')], text=True)
    assert 'org.bigsurf.wifi.control' in strings, 'the app must use the broker Mach service'
    return ['UI build manifest matches the current sources; bundle signature verifies; LSUIElement agent app; '
            'LaunchAgent starts the installed executable in Aqua sessions only and stays quit after Quit',
            'the shipped binary names the broker Mach service org.bigsurf.wifi.control']


def main():
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument('--output', type=Path, required=True, help='fresh directory under build/')
    parser.add_argument('--ui-build', type=Path, help='output of tools/build-be201-wifi-ui.py to verify')
    args = parser.parse_args()
    output = args.output.resolve()
    if ROOT/'build' not in output.parents or output.exists():
        raise SystemExit('--output must be a fresh path under build/ (fixtures need owner-private ancestors)')
    if os.geteuid() == 0:
        raise SystemExit('Run without root')
    output.mkdir(mode=0o700)
    inputs = {str(p.relative_to(ROOT)): digest(p) for p in
              C_UNITS + SWIFT + [UI/'tests/BrokerFixture.h', UI/'tests/module.modulemap', UI/'Bridge/BigSurfControl.h',
                                 UI/'Bridge/module.modulemap', SUPPLICANT/'tests/ControlServerFixture.h', SUPPLICANT/'BrokerLog.h',
                                 Path(__file__).resolve()]}
    sdk = subprocess.check_output(['xcrun', '--sdk', 'macosx', '--show-sdk-path'], text=True).strip()
    for name in ('macosx26.5', 'macosx26'):
        try:
            sdk = subprocess.check_output(['xcrun', '--sdk', name, '--show-sdk-path'], text=True,
                                          stderr=subprocess.DEVNULL).strip()
            break
        except subprocess.CalledProcessError:
            pass
    target = 'x86_64-apple-macos26.0'
    env = dict(os.environ, TMPDIR=str(output))
    objects = output/'objects'; objects.mkdir()
    linked = []
    for unit in C_UNITS:
        obj = objects/(unit.stem+'.o')
        subprocess.run(['xcrun', 'clang', '-isysroot', sdk, '-target', target, '-std=c11', '-g', '-Wall', '-Wextra',
                        '-Werror', '-fblocks', '-DBS_CONTROL_SERVER_TESTING', '-fsanitize=address,undefined',
                        '-fno-omit-frame-pointer', '-I', str(ROOT/'kexts/BigSurfWiFi/src'), '-c', str(unit),
                        '-o', str(obj)], env=env, check=True)
        linked.append(str(obj))
    binary = output/'wifi-ui-tests'
    subprocess.run(['xcrun', 'swiftc', '-sdk', sdk, '-target', target, '-swift-version', '5', '-g',
                    '-warnings-as-errors', '-sanitize=address', '-I', str(UI/'Bridge'), '-I', str(UI/'tests'),
                    '-Xcc', '-I'+str(ROOT/'kexts/BigSurfWiFi/src'), *map(str, SWIFT), *linked,
                    '-framework', 'SystemConfiguration', '-framework', 'CoreFoundation', '-o', str(binary)],
                   env=env, check=True)
    fixtures = output/'fx'; fixtures.mkdir(mode=0o700)
    run = subprocess.run(['arch', '-x86_64', str(binary), str(fixtures)], capture_output=True, text=True, timeout=300,
                         env=dict(env, ASAN_OPTIONS='detect_leaks=0:halt_on_error=1', UBSAN_OPTIONS='halt_on_error=1'))
    (output/'tests.log').write_text(run.stdout+run.stderr)
    if run.returncode != 0 or not run.stdout.startswith('PASS'):
        raise SystemExit('UI tests failed; see '+str(output/'tests.log'))
    if 'correct-horse-battery' in run.stdout+run.stderr:
        raise SystemExit('A test secret reached the test output')
    checks = check_build(args.ui_build.resolve()) if args.ui_build else []
    for path, expected in inputs.items():
        if digest(ROOT/path) != expected:
            raise SystemExit('Test input changed during the run: '+path)
    record = {'verdict': 'pass', 'result': run.stdout.strip(), 'architecture': 'x86_64', 'sdk': sdk,
              'compiler': 'swiftc/clang x86_64 macOS 26.0 with ASan (Swift and C) and UBSan (C)',
              'ui_build_checks': checks or 'not run: no --ui-build', 'inputs': inputs,
              'scope': 'host only: fake broker view model; real ControlServer/BrokerExecutor/ProfileStore over '
                       'anonymous XPC with injected supplicant and kernel; no AppKit, launchd, root or radio',
              'appkit_ui_tested': False, 'hardware_tested': False}
    (output/'tests.json').write_text(json.dumps(record, indent=2)+'\n')
    print(run.stdout.strip())
    for check in checks:
        print('ok', check)


if __name__ == '__main__':
    main()
