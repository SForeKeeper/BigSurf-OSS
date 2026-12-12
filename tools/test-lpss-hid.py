#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
"""Run the owned HID satellite's portable protocol and policy tests."""
import argparse
import os
from pathlib import Path
import subprocess
import tempfile
ROOT=Path(__file__).resolve().parents[1]
env=dict(os.environ,TMPDIR='/tmp')
parser = argparse.ArgumentParser(description=__doc__)
parser.add_argument('--swift-only', action='store_true', help='run only the touch and pen Swift suites')
args = parser.parse_args()
with tempfile.TemporaryDirectory(prefix='bigsurf-hid-',dir='/tmp') as directory:
    if not args.swift_only:
        for source in sorted((ROOT/'drivers/LPSS/HID').glob('*Tests.cpp')):
            binary=Path(directory)/source.stem
            subprocess.run(['xcrun','clang++','-std=c++14','-Wall','-Wextra','-Werror',
                '-fsanitize=address,undefined',str(source),'-o',str(binary)],check=True,env=env)
            subprocess.run([str(binary)],check=True,env=env)
        # Only offline entry points. The regular session tools can open devices.
        session = ROOT / 'drivers/LPSS/HID/Session'
        common = ['xcrun', 'clang++', '-Wall', '-Wextra', '-Werror']
        helper = [*common, '-std=c++14', '-fblocks', '-framework', 'IOKit',
                  '-framework', 'ApplicationServices']
        receiver = [*common, '-std=c++17', '-fobjc-arc', '-Wno-deprecated-declarations',
                    '-framework', 'AppKit', '-framework', 'Foundation']
        for filename, flags, arguments in [
            ('ContactProbe.cpp', helper, ['--self-test']),
            ('PenSession.cpp', helper, ['--self-test']),
            ('PenAppKitTests.mm', [*helper, '-framework', 'AppKit'], []),
            ('TouchReceiver.mm', receiver, ['--self-test']),
        ]:
            binary = Path(directory) / Path(filename).stem
            subprocess.run([*flags, str(session / filename), '-o', str(binary)], check=True, env=env)
            subprocess.run([str(binary), *arguments], check=True, env=env)
        # Virtual touch client probe offline self-test.
        binary=Path(directory)/'VirtualTouchProbeSelfTest'
        subprocess.run(['xcrun','clang++','-std=c++14','-fblocks','-Wall','-Wextra','-Werror',
            '-fsanitize=address,undefined','-framework','IOKit','-framework','ApplicationServices',
            str(ROOT/'drivers/LPSS/HID/Session/VirtualTouchProbe.cpp'),'-o',str(binary)],check=True,env=env)
        subprocess.run([str(binary),'--self-test'],check=True,env=env)
    # on-screen keyboard policy (userspace/BigSurfTouch).
    keyboard=ROOT/'userspace/BigSurfTouch'
    binary=Path(directory)/'KeyboardPolicyTests'
    subprocess.run(['xcrun','swiftc','-swift-version','5','-parse-as-library',str(keyboard/'KeyboardPolicy.swift'),
        str(keyboard/'tests/KeyboardPolicyTests.swift'),'-o',str(binary)],check=True,env=env)
    subprocess.run([str(binary)],check=True,env=env)
    # shell actions and VoiceOver profile policy (userspace/BigSurfTouch).
    binary=Path(directory)/'ShellPolicyTests'
    subprocess.run(['xcrun','swiftc','-swift-version','5','-parse-as-library',str(keyboard/'ShellPolicy.swift'),
        str(keyboard/'tests/ShellPolicyTests.swift'),'-o',str(binary)],check=True,env=env)
    subprocess.run([str(binary)],check=True,env=env)
    # Touch A5/A7 binding message word, action table, action vocabulary.
    binary=Path(directory)/'BindingPolicyTests'
    subprocess.run(['xcrun','swiftc','-swift-version','5','-parse-as-library',str(keyboard/'ShellPolicy.swift'),
        str(keyboard/'BindingPolicy.swift'),str(keyboard/'SystemLayout.swift'),str(keyboard/'tests/BindingPolicyTests.swift'),'-o',str(binary)],check=True,env=env)
    subprocess.run([str(binary)],check=True,env=env)
    # Slim Pen BLE top-button gesture and evidence-selection policy.
    binary=Path(directory)/'PenButtonPolicyTests'
    subprocess.run(['xcrun','swiftc','-swift-version','5','-parse-as-library',str(keyboard/'PenButtonPolicy.swift'),
        str(keyboard/'tests/PenButtonPolicyTests.swift'),'-o',str(binary)],check=True,env=env)
    subprocess.run([str(binary)],check=True,env=env)
    # production IOHID wrapper cancellation, mapping and reconnect ownership.
    binary=Path(directory)/'PenButtonAgentTests'
    subprocess.run(['xcrun','swiftc','-swift-version','5','-parse-as-library',str(keyboard/'PenButtonPolicy.swift'),
        str(keyboard/'PenButtonAgent.swift'),str(keyboard/'tests/PenButtonAgentTests.swift'),
        '-framework','AppKit','-framework','IOKit','-o',str(binary)],check=True,env=env)
    subprocess.run([str(binary)],check=True,env=env)
    # ShellAgent action resolution: absent/default and captured session eligibility.
    binary=Path(directory)/'PenButtonActionChannelTests'
    subprocess.run(['xcrun','swiftc','-swift-version','5','-parse-as-library',str(keyboard/'ShellPolicy.swift'),
        str(keyboard/'BindingPolicy.swift'),str(keyboard/'SystemLayout.swift'),str(keyboard/'PenButtonPolicy.swift'),
        str(keyboard/'PenButtonActionChannel.swift'),str(keyboard/'tests/PenButtonActionChannelTests.swift'),'-o',str(binary)],check=True,env=env)
    subprocess.run([str(binary)],check=True,env=env)
    # scroll direction per device kind (userspace/BigSurfTouch/ScrollDirection.swift).
    binary=Path(directory)/'ScrollPolicyTests'
    subprocess.run(['xcrun','swiftc','-swift-version','5','-parse-as-library',str(keyboard/'ScrollDirection.swift'),
        str(keyboard/'tests/ScrollPolicyTests.swift'),'-o',str(binary)],check=True,env=env)
    subprocess.run([str(binary)],check=True,env=env)
    # panel refresh rate plan (userspace/BigSurfTouch/PanelRefresh.swift).
    binary=Path(directory)/'PanelRefreshTests'
    subprocess.run(['xcrun','swiftc','-swift-version','5','-parse-as-library',str(keyboard/'PanelRefresh.swift'),
        str(keyboard/'tests/PanelRefreshTests.swift'),'-o',str(binary)],check=True,env=env)
    subprocess.run([str(binary)],check=True,env=env)
    # Ace frame meter arithmetic (userspace/BigSurfTouch/FrameMeterCore.swift).
    binary=Path(directory)/'FrameMeterTests'
    subprocess.run(['xcrun','swiftc','-swift-version','5','-parse-as-library',str(keyboard/'FrameMeterCore.swift'),
        str(keyboard/'tests/FrameMeterTests.swift'),'-o',str(binary)],check=True,env=env)
    subprocess.run([str(binary)],check=True,env=env)
