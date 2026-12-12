#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
"""Run portable button resource/debounce tests; no hardware or IOKit coverage."""
import os
from pathlib import Path
import subprocess
import tempfile
ROOT = Path(__file__).resolve().parents[1]
env = dict(os.environ, TMPDIR='/tmp')
with tempfile.TemporaryDirectory(prefix='bigsurf-buttons-', dir='/tmp') as directory:
    binary = Path(directory)/'buttons'
    subprocess.run(['xcrun', 'clang++', '-std=c++14', '-Wall', '-Wextra', '-Werror',
                    '-fsanitize=address,undefined', str(ROOT/'drivers/LPSS/Buttons/ButtonTests.cpp'),
                    '-o', str(binary)], check=True, env=env)
    subprocess.run([str(binary)], check=True, env=env)
print('PASS: synthetic button resource pairs, truncations, mismatch rejection, debounce and release')
