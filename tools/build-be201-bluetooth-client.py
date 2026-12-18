#!/usr/bin/env python3
"""Test and build bigsurf-btctl and optional BigSurfBluetooth userspace clients.

Host tests link the production core and ABI bridge against a scripted IOKit
boundary (no kernel, no device), under ASan/UBSan with -Werror, natively and,
when Rosetta is present, as x86_64. The shipped binary targets x86_64 macOS 26.
"""
import argparse
import hashlib
import json
import os
from pathlib import Path
import platform
import plistlib
import subprocess

ROOT = Path(__file__).resolve().parent.parent
SOURCE = ROOT / 'userspace/BigSurfBluetooth'
KERNEL = ROOT / 'kexts/BigSurfBluetooth'
TARGET = 'x86_64-apple-macos26.0'
WARNINGS = ['-Wall', '-Wextra', '-Werror', '-Werror=unguarded-availability-new', '-Wshadow', '-Wformat=2', '-Wconversion', '-Wno-sign-conversion']
C_FLAGS = ['-std=c11', '-Wstrict-prototypes', *WARNINGS, '-I', str(SOURCE)]
CXX_FLAGS = ['-std=c++17', '-fno-exceptions', '-fno-rtti', *WARNINGS, '-I', str(SOURCE), '-I', str(KERNEL)]
CORE = [SOURCE / 'BTControl.c', SOURCE / 'BTReports.c']
BRIDGE = SOURCE / 'BTAbiBridge.cpp'
PRODUCTION = [SOURCE / 'BTIOKit.c', SOURCE / 'btctl.c']
TESTS = [SOURCE / 'tests/BTControlTests.c']
HEADERS = [SOURCE / 'BTAbi.h', SOURCE / 'BTControl.h', SOURCE / 'BTIOKit.h', SOURCE / 'BTReports.h',
           KERNEL / 'RuntimeCore.hpp', KERNEL / 'TransportLayout.hpp',
           KERNEL / 'UserClient.cpp', KERNEL / 'UserClient.hpp']


def digest(path):
    return hashlib.sha256(Path(path).read_bytes()).hexdigest()


def effective_sdk(env):
    """The SDK actually selected for compilation, including an explicit SDKROOT."""
    selected = env.get('SDKROOT')
    path = Path(selected).resolve() if selected else Path(subprocess.check_output(
        ['xcrun', '--sdk', 'macosx', '--show-sdk-path'], text=True, env=env).strip()).resolve()
    settings = plistlib.loads((path / 'SDKSettings.plist').read_bytes())
    return str(path), str(settings['Version'])


def compile_link(output, name, target, sources, extra, frameworks, env, linker='clang++', link_extra=()):
    objects = []
    for source in sources:
        obj = output / f'{name}-{source.stem}.o'
        cxx = source.suffix == '.cpp'
        command = ['xcrun', 'clang++' if cxx else 'clang']
        if target:
            command += ['-target', target]
        flags = CXX_FLAGS if cxx else C_FLAGS
        if source.suffix == '.m':
            flags = [*WARNINGS, '-fobjc-arc', '-I', str(SOURCE)]
        command += flags + extra + ['-c', str(source), '-o', str(obj)]
        subprocess.run(command, env=env, check=True)
        objects.append(str(obj))
    binary = output / name
    command = ['xcrun', linker]
    if target:
        command += ['-target', target]
    command += extra + list(link_extra) + objects + [arg for framework in frameworks for arg in ('-framework', framework)] + ['-o', str(binary)]
    subprocess.run(command, env=env, check=True)
    for obj in objects:
        Path(obj).unlink()
    return binary


def run_test(binary, env, prefix=(), expected='PASS BTControlTests checks='):
    result = subprocess.run([*prefix, str(binary)], env=env, text=True, capture_output=True)
    passed = result.returncode == 0 and result.stdout.startswith(expected)
    return {'command': [*prefix, binary.name], 'exit_code': result.returncode, 'stdout': result.stdout,
            'stderr': result.stderr, 'passed': passed}


def build_switch2(output, env, sanitize, rosetta):
    """Exercise the BLE decoders and HID encoder before linking the daemon."""
    source = SOURCE / 'switch2'
    core = [source / 'BTSwitch2Protocol.c', source / 'BTSwitch2HID.c']
    test_sources = core + [source / 'tests/BTSwitch2Tests.c']
    configurations = [('host', None, platform.machine(), ())]
    if platform.machine() == 'x86_64' or rosetta:
        configurations.append(('x86_64', TARGET, 'x86_64', ('arch', '-x86_64') if rosetta else ()))
    tests = []
    for suffix, target, architecture, prefix in configurations:
        test_binary = compile_link(output, f'BTSwitch2Tests-{suffix}', target, test_sources,
                                   [*sanitize, '-I', str(source)], [], env, linker='clang')
        result = run_test(test_binary, env, prefix, expected='PASS BTSwitch2Tests checks=')
        tests.append(dict(result, architecture=architecture, sanitizers='address,undefined'))
        print(result['stdout'], end='')
        print(result['stderr'], end='')
    (output / 'switch2-tests.json').write_text(json.dumps({
        'scope': 'BLE protocol and virtual HID encoder', 'hardware_tested': False, 'runs': tests,
    }, indent=2) + '\n')
    if not all(test['passed'] for test in tests):
        raise SystemExit('bigsurf-switch2 host tests failed')

    info = source / 'Info.plist'
    daemon = compile_link(output, 'bigsurf-switch2', TARGET, core + [source / 'BTSwitch2Daemon.m'], ['-O2'],
                          ['Foundation', 'CoreBluetooth', 'IOKit'], env, linker='clang',
                          link_extra=['-Xlinker', '-sectcreate', '-Xlinker', '__TEXT',
                                      '-Xlinker', '__info_plist', '-Xlinker', str(info)])
    if subprocess.check_output(['lipo', '-archs', str(daemon)], text=True).split() != ['x86_64']:
        raise SystemExit('unexpected Switch 2 binary architectures')
    entitlements = source / 'bigsurf-switch2.entitlements'
    subprocess.run(['codesign', '--force', '--sign', '-', '--identifier', 'org.bigsurf.switch2',
                    '--entitlements', str(entitlements), str(daemon)], check=True)
    subprocess.run(['codesign', '--verify', '--strict', str(daemon)], check=True)
    print(daemon)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--output', type=Path, required=True)
    parser.add_argument('--usb', action='store_true', help='also build the synthetic IOUSBHost Bluetooth controller')
    parser.add_argument('--switch2', action='store_true', help='also build the Switch 2 BLE gamepad daemon')
    args = parser.parse_args()
    output = args.output.resolve()
    if output == ROOT / 'refs' or ROOT / 'refs' in output.parents:
        raise SystemExit('Output must not be inside refs/')
    output.mkdir(parents=True, exist_ok=False)
    env = dict(os.environ, TMPDIR=str(output), ASAN_OPTIONS='detect_leaks=0:halt_on_error=1:abort_on_error=1',
               UBSAN_OPTIONS='halt_on_error=1:print_stacktrace=1')
    sdk_path, sdk_version = effective_sdk(env)
    env['SDKROOT'] = sdk_path
    sanitize = ['-g', '-O1', '-fsanitize=address,undefined', '-fno-sanitize-recover=all', '-fno-omit-frame-pointer']

    tests = []
    native = compile_link(output, 'BTControlTests-host', None, CORE + [BRIDGE] + TESTS, sanitize, ['IOKit'], env)
    tests.append(dict(run_test(native, env), architecture=platform.machine(), sanitizers='address,undefined'))
    rosetta = platform.machine() == 'arm64' and subprocess.run(['arch', '-x86_64', '/usr/bin/true']).returncode == 0
    if platform.machine() == 'x86_64' or rosetta:
        x86 = compile_link(output, 'BTControlTests-x86_64', TARGET, CORE + [BRIDGE] + TESTS, sanitize, ['IOKit'], env)
        tests.append(dict(run_test(x86, env, ('arch', '-x86_64') if rosetta else ()), architecture='x86_64',
                          sanitizers='address,undefined'))
    for test in tests:
        print(test['stdout'], end='')
        print(test['stderr'], end='')
    (output / 'tests.json').write_text(json.dumps({
        'scope': 'production core + kernel-header ABI bridge with a scripted IOKit boundary; no kernel or hardware execution',
        'hardware_tested': False, 'runs': tests}, indent=2) + '\n')
    if not all(test['passed'] for test in tests):
        raise SystemExit('bigsurf-btctl host tests failed')

    binary = compile_link(output, 'bigsurf-btctl', TARGET, CORE + [BRIDGE] + PRODUCTION, ['-O2'],
                          ['IOKit', 'CoreFoundation'], env, linker='clang')  # bridge needs no C++ runtime
    subprocess.run(['lipo', str(binary), '-verify_arch', 'x86_64'], check=True)
    archs = subprocess.check_output(['lipo', '-archs', str(binary)], text=True).split()
    if archs != ['x86_64']:
        raise SystemExit(f'unexpected architectures {archs}')
    libraries = subprocess.check_output(['xcrun', 'otool', '-L', str(binary)], text=True).splitlines()[1:]
    minos = subprocess.check_output(['xcrun', 'vtool', '-show-build', str(binary)], text=True)
    imports = sorted(line.split()[-1] for line in
                     subprocess.check_output(['xcrun', 'nm', '-u', str(binary)], text=True).splitlines() if line.strip())
    unexpected = [lib.strip() for lib in libraries if not any(name in lib for name in
                  ('IOKit.framework', 'CoreFoundation.framework', 'libSystem'))]
    if unexpected:
        raise SystemExit(f'unexpected linked libraries {unexpected}')
    inputs = CORE + [BRIDGE] + PRODUCTION + TESTS + HEADERS + [Path(__file__).resolve()]
    manifest = {
        'binary': 'bigsurf-btctl', 'architecture': 'x86_64', 'target': TARGET,
        'binary_sha256': digest(binary), 'binary_size': binary.stat().st_size,
        'build_version': minos.strip().splitlines(), 'linked_libraries': [lib.strip() for lib in libraries],
        'imports': imports,
        'compiler': subprocess.check_output(['xcrun', 'clang', '--version'], text=True, env=env).splitlines()[0],
        'sdk': sdk_path, 'sdk_version': sdk_version,
        'kernel_abi': {'header': 'kexts/BigSurfBluetooth/RuntimeCore.hpp', 'abi_version': 1,
                       'user_client_type': 1, 'selectors': {'status': 0, 'bind': 1, 'submit': 2, 'power': 3},
                       'memory_type': 0, 'notification_type': 0},
        'tests': [{key: test[key] for key in ('architecture', 'sanitizers', 'passed', 'stdout')} for test in tests],
        'test_binaries_sha256': {path.name: digest(path) for path in sorted(output.glob('BTControlTests-*'))},
        'hardware_tested': False, 'installed': False,
        'inputs': {str(path.relative_to(ROOT)): digest(path) for path in inputs},
    }
    (output / 'build.json').write_text(json.dumps(manifest, indent=2) + '\n')
    if args.usb:
        flex = [SOURCE / 'usb/BTUSBFlex.c', SOURCE / 'usb/BTUSBFlexWatch.c', SOURCE / 'usb/BTUSBSmp.c',
                SOURCE / 'usb/BTUSBStore.c', SOURCE / 'usb/BTUSBFlexGATT.c', SOURCE / 'usb/BTUSBFlexAttempt.c',
                SOURCE / 'usb/BTUSBFlexChannel.c']
        pen = [SOURCE / 'usb/BTUSBPenObserve.c']
        usb_core = [SOURCE / 'usb/BTUSBCore.c', SOURCE / 'usb/BTUSBDescriptors.c'] + pen + flex
        usb_sanitize = sanitize + ['-I', str(SOURCE / 'usb')]
        usb_tests = []
        usb_test_sources = CORE + [BRIDGE] + usb_core + [SOURCE / 'usb/tests/BTUSBTests.c']
        usb_native = compile_link(output, 'BTUSBTests-host', None, usb_test_sources, usb_sanitize, ['IOKit'], env)
        usb_tests.append(dict(run_test(usb_native, env, expected='BTUSBTests:'),
                              architecture=platform.machine(), sanitizers='address,undefined'))
        if platform.machine() == 'x86_64' or rosetta:
            usb_x86 = compile_link(output, 'BTUSBTests-x86_64', TARGET, usb_test_sources, usb_sanitize, ['IOKit'], env)
            usb_tests.append(dict(run_test(usb_x86, env, ('arch', '-x86_64') if rosetta else (),
                                          expected='BTUSBTests:'), architecture='x86_64',
                                  sanitizers='address,undefined'))
        flex_test_source = SOURCE / 'usb/tests/BTUSBFlexTests.c'
        flex_test_sources = flex + [flex_test_source]
        flex_native = compile_link(output, 'BTUSBFlexTests-host', None, flex_test_sources, usb_sanitize, [], env,
                                   linker='clang')
        usb_tests.append(dict(run_test(flex_native, env, expected='BTUSBFlexTests:'),
                              architecture=platform.machine(), sanitizers='address,undefined'))
        if platform.machine() == 'x86_64' or rosetta:
            flex_x86 = compile_link(output, 'BTUSBFlexTests-x86_64', TARGET, flex_test_sources, usb_sanitize, [], env,
                                    linker='clang')
            usb_tests.append(dict(run_test(flex_x86, env, ('arch', '-x86_64') if rosetta else (),
                                           expected='BTUSBFlexTests:'), architecture='x86_64',
                                  sanitizers='address,undefined'))
        for module in ('BTUSBFlexGATT', 'BTUSBFlexAttempt', 'BTUSBPenObserve', 'BTUSBStall'):
            sources = [SOURCE / f'usb/{module}.c', SOURCE / f'usb/tests/{module}Tests.c']
            native = compile_link(output, f'{module}Tests-host', None, sources, usb_sanitize, [], env, linker='clang')
            usb_tests.append(dict(run_test(native, env, expected=f'{module}Tests:'),
                                  architecture=platform.machine(), sanitizers='address,undefined'))
            if platform.machine() == 'x86_64' or rosetta:
                x86 = compile_link(output, f'{module}Tests-x86_64', TARGET, sources, usb_sanitize, [], env, linker='clang')
                usb_tests.append(dict(run_test(x86, env, ('arch', '-x86_64') if rosetta else (),
                                              expected=f'{module}Tests:'), architecture='x86_64',
                                      sanitizers='address,undefined'))
        process_sources = [SOURCE / 'usb/BTUSBFlexProcess.m', SOURCE / 'usb/BTUSBStore.c',
                           SOURCE / 'usb/tests/BTUSBFlexProcessTests.m']
        process_native = compile_link(output, 'BTUSBFlexProcessTests-host', None, process_sources,
                                      usb_sanitize, ['Foundation'], env, linker='clang')
        usb_tests.append(dict(run_test(process_native, env, expected='BTUSBFlexProcessTests:'),
                              architecture=platform.machine(), sanitizers='address,undefined'))
        if platform.machine() == 'x86_64' or rosetta:
            process_x86 = compile_link(output, 'BTUSBFlexProcessTests-x86_64', TARGET, process_sources,
                                       usb_sanitize, ['Foundation'], env, linker='clang')
            usb_tests.append(dict(run_test(process_x86, env, ('arch', '-x86_64') if rosetta else (),
                                           expected='BTUSBFlexProcessTests:'), architecture='x86_64',
                                  sanitizers='address,undefined'))
        selector_sources = [SOURCE / 'usb/BTUSBFlexDeviceSelect.m',
                            SOURCE / 'usb/tests/BTUSBFlexDeviceSelectTests.m']
        selector_native = compile_link(output, 'BTUSBFlexDeviceSelectTests-host', None, selector_sources,
                                       usb_sanitize, ['Foundation'], env, linker='clang')
        usb_tests.append(dict(run_test(selector_native, env, expected='BTUSBFlexDeviceSelectTests:'),
                              architecture=platform.machine(), sanitizers='address,undefined'))
        if platform.machine() == 'x86_64' or rosetta:
            selector_x86 = compile_link(output, 'BTUSBFlexDeviceSelectTests-x86_64', TARGET, selector_sources,
                                        usb_sanitize, ['Foundation'], env, linker='clang')
            usb_tests.append(dict(run_test(selector_x86, env, ('arch', '-x86_64') if rosetta else (),
                                           expected='BTUSBFlexDeviceSelectTests:'), architecture='x86_64',
                                  sanitizers='address,undefined'))
        session_sources = [SOURCE / 'usb/BTUSBFlexConnectSession.m',
                           SOURCE / 'usb/tests/BTUSBFlexConnectSessionTests.m']
        session_native = compile_link(output, 'BTUSBFlexConnectSessionTests-host', None, session_sources,
                                      usb_sanitize, ['Foundation'], env, linker='clang')
        usb_tests.append(dict(run_test(session_native, env, expected='BTUSBFlexConnectSessionTests:'),
                              architecture=platform.machine(), sanitizers='address,undefined'))
        if platform.machine() == 'x86_64' or rosetta:
            session_x86 = compile_link(output, 'BTUSBFlexConnectSessionTests-x86_64', TARGET, session_sources,
                                       usb_sanitize, ['Foundation'], env, linker='clang')
            usb_tests.append(dict(run_test(session_x86, env, ('arch', '-x86_64') if rosetta else (),
                                           expected='BTUSBFlexConnectSessionTests:'), architecture='x86_64',
                                  sanitizers='address,undefined'))
        for test in usb_tests:
            print(test['stdout'], end='')
            print(test['stderr'], end='')
        (output / 'usb-tests.json').write_text(json.dumps({
            'scope': 'production USB core with a scripted controller and kernel boundary; no hardware execution',
            'hardware_tested': False, 'runs': usb_tests}, indent=2) + '\n')
        if not all(test['passed'] for test in usb_tests):
            raise SystemExit('bigsurf-btusb host tests failed')
        sdk_tests = []
        sdk_test_source = SOURCE / 'usb/tests/BTUSBSDKTests.m'
        sdk_frameworks = ['Foundation', 'IOUSBHost']
        sdk_native = compile_link(output, 'BTUSBSDKTests-host', None, [sdk_test_source], sanitize,
                                  sdk_frameworks, env, linker='clang')
        sdk_tests.append(dict(run_test(sdk_native, env, expected='BTUSBSDKTests:'),
                              architecture=platform.machine(), sanitizers='address,undefined'))
        if platform.machine() == 'x86_64' or rosetta:
            sdk_x86 = compile_link(output, 'BTUSBSDKTests-x86_64', TARGET, [sdk_test_source], sanitize,
                                   sdk_frameworks, env, linker='clang')
            sdk_tests.append(dict(run_test(sdk_x86, env, ('arch', '-x86_64') if rosetta else (),
                                          expected='BTUSBSDKTests:'), architecture='x86_64',
                                  sanitizers='address,undefined'))
        for test in sdk_tests:
            print(test['stdout'], end='')
            print(test['stderr'], end='')
        sdk_provenance = {
            'scope': 'actual installed IOUSBHost controller, port, device and endpoint state machines with an NSObject interrupt sink; no controller interface constructed',
            'hardware_tested': False, 'os': subprocess.check_output(['sw_vers'], text=True).splitlines(),
            'sdk': manifest['sdk'], 'sdk_version': manifest['sdk_version'],
            'framework': '/System/Library/Frameworks/IOUSBHost.framework',
            'framework_bundle': {key: value for key, value in plistlib.loads(Path(
                '/System/Library/Frameworks/IOUSBHost.framework/Resources/Info.plist').read_bytes()).items()
                if key in ('CFBundleIdentifier', 'CFBundleVersion', 'CFBundleShortVersionString')},
            'runs': sdk_tests}
        (output / 'usb-sdk-tests.json').write_text(json.dumps(sdk_provenance, indent=2) + '\n')
        if not all(test['passed'] for test in sdk_tests):
            raise SystemExit('bigsurf-btusb actual SDK state machine tests failed')
        notification_tests = []
        notification_source = SOURCE / 'usb/tests/BTUSBNotificationTests.c'
        notification_sources = [SOURCE / 'BTIOKit.c', notification_source]
        notification_flags = sanitize + ['-fblocks']
        notification_native = compile_link(output, 'BTUSBNotificationTests-host', None,
                                          notification_sources, notification_flags, ['IOKit', 'CoreFoundation'], env, linker='clang')
        notification_tests.append(dict(run_test(notification_native, env, expected='BTUSBNotificationTests:'),
                                       architecture=platform.machine(), sanitizers='address,undefined'))
        if platform.machine() == 'x86_64' or rosetta:
            notification_x86 = compile_link(output, 'BTUSBNotificationTests-x86_64', TARGET,
                                           notification_sources, notification_flags, ['IOKit', 'CoreFoundation'], env, linker='clang')
            notification_tests.append(dict(run_test(notification_x86, env, ('arch', '-x86_64') if rosetta else (),
                                                   expected='BTUSBNotificationTests:'), architecture='x86_64', sanitizers='address,undefined'))
        for test in notification_tests:
            print(test['stdout'], end='')
            print(test['stderr'], end='')
        (output / 'usb-notification-tests.json').write_text(json.dumps({
            'scope': 'actual Mach receive dispatch source and production notification drain with synthetic wakeups; no IOKit service or USB controller',
            'hardware_tested': False, 'runs': notification_tests}, indent=2) + '\n')
        if not all(test['passed'] for test in notification_tests):
            raise SystemExit('bigsurf-btusb notification tests failed')
        usb_sources = CORE + [BRIDGE, SOURCE / 'BTIOKit.c', SOURCE / 'usb/BTUSBCore.c',
                              SOURCE / 'usb/BTUSBDescriptors.c', SOURCE / 'usb/BTUSBHostCI.m',
                              SOURCE / 'usb/BTUSBFlexProcess.m', SOURCE / 'usb/BTUSBFlexHID.m',
                              SOURCE / 'usb/BTUSBStall.c'] + pen + flex
        usb_binary = compile_link(output, 'bigsurf-btusb', TARGET, usb_sources, ['-O2'],
                                  ['IOKit', 'CoreFoundation', 'Foundation', 'IOUSBHost'], env, linker='clang')
        subprocess.run(['lipo', str(usb_binary), '-verify_arch', 'x86_64'], check=True)
        if subprocess.check_output(['lipo', '-archs', str(usb_binary)], text=True).split() != ['x86_64']:
            raise SystemExit('unexpected USB binary architectures')
        helper_sources = [SOURCE / 'usb/BTUSBFlexConnect.m', SOURCE / 'usb/BTUSBFlexDeviceSelect.m',
                          SOURCE / 'usb/BTUSBFlexConnectSession.m']
        helper_entitlements = SOURCE / 'usb/install/bigsurf-flex-connect.entitlements'
        helper = compile_link(output, 'bigsurf-flex-connect', TARGET, helper_sources, ['-O2'],
                              ['Foundation', 'CoreBluetooth'], env, linker='clang')
        subprocess.run(['codesign', '--force', '--sign', '-', '--identifier', 'com.apple.BluetoothSettings',
                        '--entitlements', str(helper_entitlements), str(helper)], check=True)
        subprocess.run(['codesign', '--verify', '--strict', str(helper)], check=True)
        helper_libraries = subprocess.check_output(['xcrun', 'otool', '-L', str(helper)], text=True).splitlines()[1:]
        helper_entitlement_xml = subprocess.check_output(['codesign', '-d', '--entitlements', '-', str(helper)],
                                                         text=True, stderr=subprocess.STDOUT)
        helper_identity = subprocess.check_output(['codesign', '-dvv', str(helper)], text=True,
                                                  stderr=subprocess.STDOUT)
        usb_libraries = subprocess.check_output(['xcrun', 'otool', '-L', str(usb_binary)], text=True).splitlines()[1:]
        usb_imports = sorted(line.split()[-1] for line in
                             subprocess.check_output(['xcrun', 'nm', '-u', str(usb_binary)], text=True).splitlines() if line.strip())
        print(usb_binary)
        flex_tool_sources = [SOURCE / 'flex/FlexOOB.c', SOURCE / 'usb/BTUSBFlexWatch.c', SOURCE / 'usb/BTUSBSmp.c',
                             SOURCE / 'usb/BTUSBStore.c']
        flex_tool = compile_link(output, 'bigsurf-flex-oob', TARGET, flex_tool_sources, ['-O2', '-I', str(SOURCE / 'usb')],
                                 ['IOKit', 'CoreFoundation'], env, linker='clang')
        subprocess.run(['lipo', str(flex_tool), '-verify_arch', 'x86_64'], check=True)
        print(flex_tool)
        (output / 'usb-build.json').write_text(json.dumps({
            'binary': usb_binary.name, 'architecture': 'x86_64', 'target': TARGET,
            'binary_sha256': digest(usb_binary), 'hardware_tested': False, 'installed': False,
            'tests': usb_tests, 'actual_sdk_tests': sdk_provenance, 'notification_tests': notification_tests,
            'notification_test_binaries_sha256': {path.name: digest(path) for path in sorted(output.glob('BTUSBNotificationTests-*'))},
            'binary_size': usb_binary.stat().st_size, 'compiler': manifest['compiler'],
            'sdk': manifest['sdk'], 'sdk_version': manifest['sdk_version'],
            'build_version': subprocess.check_output(['xcrun', 'vtool', '-show-build', str(usb_binary)], text=True).strip().splitlines(),
            'linked_libraries': [lib.strip() for lib in usb_libraries], 'imports': usb_imports,
            'helper': {'binary': helper.name, 'binary_sha256': digest(helper),
                       'linked_libraries': [lib.strip() for lib in helper_libraries],
                       'signing': helper_identity.strip().splitlines(),
                       'entitlements': helper_entitlement_xml.strip().splitlines()},
            'kernel_abi': manifest['kernel_abi'], 'optimization': '-O2', 'objc_arc': True,
            'warnings': WARNINGS,
            'actual_sdk_test_binaries_sha256': {path.name: digest(path) for path in sorted(output.glob('BTUSBSDKTests-*'))},
            'test_binaries_sha256': {path.name: digest(path) for path in sorted(output.glob('BTUSBTests-*'))},
            'inputs': {str(path.relative_to(ROOT)): digest(path) for path in
                       usb_sources + HEADERS + [SOURCE / 'usb/BTUSBCore.h', SOURCE / 'usb/tests/BTUSBTests.c', sdk_test_source, notification_source, Path(__file__).resolve()]
                       + [SOURCE / 'usb' / name for name in ('BTUSBFlex.h', 'BTUSBFlexWatch.h', 'BTUSBFlexHID.h',
                                                               'BTUSBFlexProcess.h', 'BTUSBFlexDeviceSelect.h',
                                                               'BTUSBFlexConnectSession.h', 'BTUSBPenObserve.h',
                                                               'BTUSBSmp.h', 'BTUSBStore.h')]
                       + helper_sources + [helper_entitlements, flex_test_source, process_sources[-1],
                                           selector_sources[-1], session_sources[-1],
                                           SOURCE / 'usb/tests/BTUSBPenObserveTests.c'] + flex_tool_sources[:1]},
            'flex_tool': {'binary': flex_tool.name, 'binary_sha256': digest(flex_tool)},
        }, indent=2) + '\n')
    if args.switch2:
        build_switch2(output, env, sanitize, rosetta)
    (output / 'SHA256SUMS').write_text(''.join(f'{digest(path)}  {path.name}\n' for path in
                                               sorted(output.iterdir()) if path.is_file() and path.suffix != '.json'
                                               and path.name != 'SHA256SUMS'))
    print(binary)


if __name__ == '__main__':
    main()
