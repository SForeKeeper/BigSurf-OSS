#!/usr/bin/env python3
"""Run focused portable Type Cover tests with address/undefined sanitizers."""
from pathlib import Path
import os
import subprocess
import tempfile
import sys
if not __debug__:
    raise SystemExit('host checks require Python assertions')
os.environ['UBSAN_OPTIONS'] = 'halt_on_error=1'
os.environ['ASAN_OPTIONS'] = 'halt_on_error=1'
ROOT = Path(__file__).resolve().parent.parent
sources = sorted((ROOT/'drivers/TypeCover/tests').rglob('*.cpp'))
if not sources: raise SystemExit('no Type Cover host tests found')
env = os.environ.copy()
env['TMPDIR'] = '/tmp'
with tempfile.TemporaryDirectory(prefix='bigsurf-typecover-',dir='/tmp') as temporary:
    for index, source in enumerate(sources):
        binary = Path(temporary)/str(index)
        stubs = source.parent/'stubs'
        includes = ['-I', str(stubs)] if stubs.is_dir() else []
        subprocess.run(['c++','-std=c++14','-Wall','-Wextra','-Werror','-fsanitize=address,undefined',*includes,str(source),'-o',str(binary)],check=True,env=env)
        subprocess.run([str(binary)],check=True,env=env)
        print('PASS:', source.relative_to(ROOT),flush=True)
for source in sorted((ROOT/'drivers/TypeCover/tests').rglob('*.py')):
    subprocess.run([sys.executable,'-I',str(source)],check=True,env=env)
print('PASS:',len(sources),'Type Cover executables plus HID pairing and legacy battery checks')
