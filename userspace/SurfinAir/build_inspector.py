#!/usr/bin/env python3
"""Build the read-only AIR inventory tool against the selected LLVM installation."""
import argparse
import hashlib
import json
from pathlib import Path
import shlex
import subprocess


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--llvm', type=Path, default=Path('/opt/homebrew/opt/llvm'))
    parser.add_argument('--output', type=Path, required=True)
    args = parser.parse_args()
    args.output.mkdir(parents=True, exist_ok=True)
    source = Path(__file__).resolve().with_name('inspect_air.cpp')
    config = args.llvm/'bin/llvm-config'
    flags = shlex.split(subprocess.check_output([config, '--cxxflags', '--ldflags', '--libs',
                                                'core', 'bitreader', 'support', '--system-libs'], text=True))
    executable = args.output.resolve()/'bigsurf-inspect-air'
    argv = [str(args.llvm/'bin/clang++'), str(source), '-o', str(executable), *flags]
    with (args.output/'build.log').open('wb') as log:
        subprocess.run(argv, stdout=log, stderr=subprocess.STDOUT, check=True)
    record = {'argv': argv, 'llvm': subprocess.check_output([config, '--version'], text=True).strip(),
              'source_sha256': hashlib.sha256(source.read_bytes()).hexdigest(),
              'executable_sha256': hashlib.sha256(executable.read_bytes()).hexdigest()}
    (args.output/'build.json').write_text(json.dumps(record, indent=2)+'\n')
    print(executable)


if __name__ == '__main__':
    main()
