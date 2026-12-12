#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
"""Build and run Audio host suites with Clang, ASan and UBSan."""

import argparse
import os
from pathlib import Path
import subprocess
import tempfile

AUDIO = Path(__file__).resolve().parents[1] / 'drivers' / 'Audio'
SUITES = {
    'acpi': ['tests/AcpiTests.cpp', 'AcpiProperties.cpp'],
    'hda': ['tests/HdaTests.cpp', 'HdaController.cpp', 'AcpiProperties.cpp'],
    'sof': ['tests/SofTests.cpp', 'SofDsp.cpp', 'HdaStream.cpp'],
    'sof-capture-topology': ['tests/SofCaptureTopologyTests.cpp', 'SofCaptureTopology.cpp'],
    'sof-playback-topology': ['tests/SofPlaybackTopologyTests.cpp', 'SofPlaybackTopology.cpp'],
    'sof-tone-bins': ['tests/SofToneTests.cpp'],
    'sof-output-controls': ['tests/SofOutputControlsTests.cpp'],
    'sof-playback-stream': ['tests/SofPlaybackStreamTests.cpp', 'SofPlaybackStream.cpp', 'SofPlaybackTopology.cpp',
                            'SofCaptureTopology.cpp', 'SofMicDma.cpp', 'SofMicStream.cpp', 'SofDsp.cpp',
                            'HdaStream.cpp', 'SdwStream.cpp', 'SoundWire.cpp', 'Rt1320.cpp'],
    'sof-drc-library': ['tests/SofDrcLibraryTests.cpp', 'SofDrcLibrary.cpp', 'SofDsp.cpp', 'HdaStream.cpp'],
    'sof-mic-stream': ['tests/SofMicStreamTests.cpp', 'SofMicStream.cpp', 'SofCaptureTopology.cpp', 'SofMicDma.cpp',
                       'SofDsp.cpp', 'HdaStream.cpp', 'SdwStream.cpp', 'SoundWire.cpp', 'Rt1320.cpp'],
    'sdw': ['tests/SdwTests.cpp', 'SoundWire.cpp', 'Rt1320.cpp'],
    'amp': ['tests/AmpTests.cpp', 'SoundWire.cpp', 'Rt1320.cpp'],
    'capture': ['tests/CaptureTests.cpp', 'SoundWire.cpp', 'Rt1320.cpp', 'SdwStream.cpp', 'HdaStream.cpp', 'Capture.cpp'],
    'speaker': ['tests/SpeakerTests.cpp', 'SoundWire.cpp', 'Rt1320.cpp', 'SdwStream.cpp', 'HdaStream.cpp', 'Capture.cpp',
                'OutputStage.cpp', 'Speaker.cpp'],
    'device': ['tests/DeviceTests.cpp', 'SoundWire.cpp', 'Rt1320.cpp', 'SdwStream.cpp', 'HdaStream.cpp', 'Capture.cpp',
               'OutputStage.cpp', 'Speaker.cpp'],
    'output': ['tests/OutputStageTests.cpp', 'OutputStage.cpp'],
    'log': ['tests/LogRingTests.cpp'],
    'erase': ['tests/EraseTests.cpp', 'SoundWire.cpp', 'Rt1320.cpp', 'SdwStream.cpp', 'HdaStream.cpp', 'Capture.cpp',
              'OutputStage.cpp', 'Speaker.cpp'],
    'hang': ['tests/HangTests.cpp', 'SoundWire.cpp', 'Rt1320.cpp', 'SdwStream.cpp', 'HdaStream.cpp', 'Capture.cpp',
             'OutputStage.cpp', 'Speaker.cpp'],
    'ceiling': ['tests/CeilingTests.cpp', 'SoundWire.cpp', 'Rt1320.cpp', 'SdwStream.cpp', 'HdaStream.cpp', 'Capture.cpp',
                'OutputStage.cpp', 'Speaker.cpp'],
    'power': ['tests/PowerTests.cpp', 'SoundWire.cpp', 'Rt1320.cpp', 'SdwStream.cpp', 'HdaStream.cpp', 'Capture.cpp',
              'OutputStage.cpp', 'Speaker.cpp', 'Power.cpp', 'HdaController.cpp', 'AcpiProperties.cpp'],
}


def main():
    argparse.ArgumentParser(description=__doc__).parse_args()
    env = os.environ.copy()
    for key in ('ASAN_OPTIONS', 'UBSAN_OPTIONS'):
        env[key] = ':'.join(filter(None, (env.get(key), 'halt_on_error=1')))

    with tempfile.TemporaryDirectory(prefix='bigsurf-audio-') as directory:
        for name, sources in SUITES.items():
            print(f'[{name}]', flush=True)
            binary = Path(directory) / name
            subprocess.run(['clang++', '-std=c++17', '-pthread', '-Wall', '-Wextra', '-Werror',
                            '-fsanitize=address,undefined', '-fno-sanitize-recover=all',
                            *[str(AUDIO / s) for s in sources], '-o', str(binary)], check=True, env=env)
            subprocess.run([str(binary)], check=True, env=env)
    print(f'{len(SUITES)} Audio host suites passed.')


if __name__ == '__main__':
    main()
