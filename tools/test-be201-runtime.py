#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
"""Run standalone BE201 host tests on macOS using Apple Clang, ASan and UBSan."""
import argparse
import os
from pathlib import Path
import re
import subprocess
import tempfile


def link_production_fixture(destination, root=None):
    """Compile exact ItlMld member bodies, substituting only host OS/device boundaries."""
    source = (root or ROOT) / 'kexts/BigSurfWiFi/src/ItlMld.cpp'
    text = source.read_text()
    members = ('command', 'configureRuntime', 'queryMcc', 'queueMcc', 'serviceMcc', 'regulatoryDisconnect',
               'watchdogAction', 'armWatchdog', 'ensureFastWatchdog', 'scan', 'newState', 'stateAction', 'portSupplicant', 'deauthenticateSupplicant',
               'drainSupplicantData', 'disable', 'powerDown', 'powerUp', 'enable', 'connectionLost', 'finishConnectionLoss', 'finishSupplicantOperation',
               'fail', 'keySupplicant', 'eapolSupplicant', 'beforeSupplicantKey', 'afterSupplicantKey', 'sendKey', 'mac', 'link', 'authenticate', 'configureRates',
               'restartRuntime', 'associate', 'configureStation', 'protectSession', 'cancelSession', 'abortScan',
               'activateRuntime', 'radioSupplicant', 'radioStatus', 'scanSupplicant', 'receiveData', 'deliverData',
               'publishLink', 'roamAction', 'linkStatus', 'roamInPlace', 'clearSupplicantState', 'removeBaid',
               'nodeChannel', 'negotiate', 'attachFirmware', 'requestStatistics', 'publishConnectedScans', 'scanStopped',
               'publishPowerSave')
    if (source.parent / "MldResources.hpp").is_file():
        members += ("publishOwnership",)
    if (source.parent / "MlAssociation.hpp").is_file():
        members += ("selectCapabilities",)
    if (source.parent / "MlRsnKeys.hpp").is_file():
        members += ("mlKeySupplicant", "finishKey", "transmitRobust")
    pieces = []
    for name in members:
        matches = list(re.finditer(r'^(?:Error|void|bool|int) ItlMld::' + name + r'\([^\n]*\)(?: const)? \{\n.*?^\}', text, re.M | re.S))
        if len(matches) != 1:
            raise SystemExit('Expected one complete production member: ' + name)
        match = matches[0]
        line = text.count('\n', 0, match.start()) + 1
        pieces.append(f'#line {line} "{source}"\n' + match.group() + '\n')
    (destination / 'ItlMldLinkProduction.inc').write_text('\n'.join(pieces))
    header = (source.parent / 'ItlMld.hpp').read_text()
    operation = re.findall(r'^    struct SupplicantOperation \{\n.*?^    \};', header, re.M | re.S)
    if len(operation) != 1:
        raise SystemExit('Expected exact production outer operation guard')
    (destination / 'ItlMldOperationProduction.inc').write_text(operation[0] + '\n')


def extract_production_members(source, class_name, members, destination):
    """Extract complete member bodies so host doubles replace only kernel boundaries."""
    text = source.read_text()
    pieces = []
    for name in members:
        pattern = (r'^(?:[A-Za-z_][A-Za-z0-9_:<>]*(?:\s*\*)?|void) ' + re.escape(class_name) +
                   r'::' + re.escape(name) + r'\([^\n]*\)(?: const)? \{\n.*?^\}')
        matches = list(re.finditer(pattern, text, re.M | re.S))
        if len(matches) != 1:
            raise SystemExit('Expected one complete production member: ' + class_name + '::' + name)
        match = matches[0]
        line = text.count('\n', 0, match.start()) + 1
        pieces.append(f'#line {line} "{source}"\n' + match.group() + '\n')
    destination.write_text('\n'.join(pieces))


ROOT = Path(__file__).resolve().parent.parent

# Explicit clean-room suite lists; external-asset tests in tests/ require
# fetched firmware blobs or build/be201-wifi-deps and are excluded here.
SUITES = {
    'bluetooth': (
        'BluetoothTeardownProductionTests',
        'BluetoothTopResetProductionTests',
        'ControllerTopResetProductionTests',
        'DebugContextTests',
        'InterruptModeTests',
        'NativeTopResetLinkTests',
        'PowerTransitionTests',
        'RuntimeCoreTests',
        'SharedResetTests',
        'TopResetSafetyTests',
    ),
    'wifi': (
        'BiosPowerTests',
        'BiosSarTests',
        'BlockAckTests',
        'BootDmaProductionTests',
        'CcmpKeysTests',
        'DriverTopResetProductionTests',
        'EventOutputTests',
        'FirmwareBootProductionTests',
        'FirmwareStartTests',
        'LinkQualityProductionTests',
        'LinkSequenceTests',
        'MccPolicyTests',
        'NegotiationTests',
        'RxFrameTests',
        'SixGhzTests',
        'StandbyPowerTests',
        'SupplicantAssociationTests',
        'SupplicantAuthTests',
        'SupplicantChannelTests',
        'SupplicantDataTests',
        'SupplicantDisconnectTests',
        'SupplicantEapolTests',
        'SupplicantRecoveryTests',
        'SupplicantRoamTests',
        'SupplicantScanTests',
        'SupplicantSecurityTests',
        'ThermalTests',
        'TopResetProductionTests',
        'TopResetTests',
        'TopResetWorkloopProductionTests',
        'TxCommandTests',
    ),
}


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--target', choices=('bluetooth', 'wifi', 'all'), default='all')
    parser.add_argument('--test', action='append', help='Run only this test stem (repeatable)')
    args = parser.parse_args()
    targets = ('bluetooth', 'wifi') if args.target == 'all' else (args.target,)
    folders = {'bluetooth': ROOT / 'kexts/BigSurfBluetooth', 'wifi': ROOT / 'kexts/BigSurfWiFi'}
    tests = []
    for target in targets:
        for stem in SUITES[target]:
            path = folders[target] / 'tests' / f'{stem}.cpp'
            if not path.is_file():
                raise SystemExit(f"Missing {target} suite: {path}")
            tests.append(path)
    tests.sort()
    if args.test:
        unknown = set(args.test) - {test.stem for test in tests}
        if unknown:
            raise SystemExit('Unknown tests for selected target: ' + ', '.join(sorted(unknown)))
        tests = [test for test in tests if test.stem in args.test]
    if not tests:
        raise SystemExit('No runtime tests found')
    env = dict(os.environ, ASAN_OPTIONS='detect_leaks=0:halt_on_error=1',
               UBSAN_OPTIONS='halt_on_error=1')
    sanitizer = 'address,undefined'
    checks = 0
    with tempfile.TemporaryDirectory(prefix='bigsurf-runtime-tests-') as temp:
        env['TMPDIR'] = temp
        for test in tests:
            binary = Path(temp) / test.stem
            commands = [['xcrun', 'clang++', '-std=c++17', '-Wall', '-Wextra', '-Werror',
                         '-fsanitize=' + sanitizer, '-fno-omit-frame-pointer',
                         '-I', str(test.parent.parent), '-I', str(test.parent.parent / 'src'), str(test), '-o', str(binary)], [str(binary)]]
            if test.stem == 'LinkSequenceTests':
                link_production_fixture(Path(temp))
                commands[0][2:2] = ['-I', str(temp)]
            if test.stem == 'BootDmaProductionTests':
                shim = Path(temp) / 'BootDmaProductionTests-shims'
                for rel in ('IOKit/IOBufferMemoryDescriptor.h', 'IOKit/IODMACommand.h',
                            'IOKit/IOMapper.h', 'IOKit/IOLib.h',
                            'libkern/libkern.h', 'libkern/OSByteOrder.h', 'mach/mach_types.h'):
                    header = shim / rel
                    header.parent.mkdir(parents=True, exist_ok=True)
                    header.write_text('#pragma once\n')
                boot_dma_source = ROOT / 'kexts/BigSurfWiFi/src/BootDma.cpp'
                commands[0][2:2] = ['-I', str(shim)]
            if test.stem == 'FirmwareBootProductionTests':
                boot_source = ROOT / 'kexts/BigSurfWiFi/src/FirmwareBoot.cpp'
                transport_source = ROOT / 'kexts/BigSurfWiFi/src/MldTransport.cpp'
                boot_include = Path(temp) / 'FirmwareBootProduction.inc'
                extract_production_members(boot_source, 'MldTransport', ('bootFirmware',), boot_include)
                helpers = Path(temp) / 'FirmwareBootHelpers.inc'
                extract_production_members(transport_source, 'MldTransport',
                    ('topResetPrepared', 'recordTopReset', 'observeTopFatal'), helpers)
                boot_include.write_text(helpers.read_text() + '\n' + boot_include.read_text())
                commands[0][2:2] = ['-I', str(temp)]
            if test.stem == 'TopResetProductionTests':
                source = ROOT / 'kexts/BigSurfWiFi/src/MldTransport.cpp'
                extract_production_members(source, 'MldTransport',
                    ('releaseTopResetPeer', 'topResetRequired', 'topResetPrepared',
                     'topResetPendingCompletion', 'recordTopReset', 'topResetFailed',
                     'topResetHandshakeFailed', 'uniqueTopResetPeer', 'prepareTopResetPeer',
                     'abortTopResetPeer', 'finishTopReset', 'abandonTopResetAttempt', 'observeTopFatal',
                     'requestTopReset', 'cancelDriverTopReset', 'lastTopResetJointSucceeded', 'startFirmware'),
                    Path(temp) / 'MldTransportTopResetProduction.inc')
                commands[0][2:2] = ['-I', str(temp)]
            if test.stem == 'LinkQualityProductionTests':
                source = ROOT / 'kexts/BigSurfWiFi/src/BigSurfWiFi.cpp'
                extract_production_members(source, 'BigSurfWiFi', ('setLinkStatus',),
                    Path(temp) / 'BigSurfWiFiLinkProduction.inc')
                commands[0][2:2] = ['-I', str(temp)]
            if test.stem == 'TopResetWorkloopProductionTests':
                source = ROOT / 'kexts/BigSurfWiFi/src/MldTransport.cpp'
                extract_production_members(source, 'MldTransport',
                    ('selectInterruptMode', 'verifyRegisteredInterrupt', 'activateTransport',
                     'interruptAction', 'pollAction', 'processRxLocked', 'stopAndQuiesce',
                     'observeTopFatal', 'finishTopReset', 'topResetFailed'),
                    Path(temp) / 'MldTransportWorkloopProduction.inc')
                commands[0][2:2] = ['-I', str(temp)]
            if test.stem == 'BluetoothTeardownProductionTests':
                source = ROOT / 'kexts/BigSurfBluetooth/BigSurfBluetooth.cpp'
                extract_production_members(source, 'BigSurfBluetooth',
                    ('message', 'releaseResources', 'beginOperation', 'endOperation'),
                    Path(temp) / 'BigSurfBluetoothTeardownProduction.inc')
                commands[0][2:2] = ['-I', str(temp)]
            if test.stem == 'ControllerTopResetProductionTests':
                source = ROOT / 'kexts/BigSurfBluetooth/Controller.cpp'
                extract_production_members(source, 'BigSurfBTController',
                    ('stopHardware', 'prepareTopReset', 'restoreTopResetPciState', 'completeTopReset', 'abortTopReset'),
                    Path(temp) / 'ControllerTopResetProduction.inc')
                commands[0][2:2] = ['-I', str(temp)]
            if test.stem == 'BluetoothTopResetProductionTests':
                source = ROOT / 'kexts/BigSurfBluetooth/BigSurfBluetooth.cpp'
                extract_production_members(source, 'BigSurfBluetooth',
                    ('requestPower', 'setPowerState', 'message', 'transportFailed', 'submitPacket'),
                    Path(temp) / 'BigSurfBluetoothTopResetProduction.inc')
                commands[0][2:2] = ['-I', str(temp)]
            subprocess.run(commands[0], env=env, check=True)
            result = subprocess.run(commands[1], env=env, check=True, stdout=subprocess.PIPE, text=True)
            print(result.stdout, end='', flush=True)
            verdict = re.match(r'PASS ' + re.escape(test.stem) + r' checks=([1-9][0-9]*)\b', result.stdout)
            if not verdict:
                raise SystemExit('Missing positive test verdict for ' + test.stem)
            checks += int(verdict.group(1))
    print(f'Passed {len(tests)} suites, {checks} checks under ASan and UBSan.')


if __name__ == '__main__':
    main()
