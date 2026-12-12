# SPDX-License-Identifier: GPL-2.0-or-later
"""Unpack a pinned local Mesa archive for an offline compiler build.

Run once per clean output directory. Meson configures the generated sources
in a separate build directory. The source of SurfinAir must stay in place.
"""
import argparse
import hashlib
from pathlib import Path
import runpy
import tarfile

REVISION = 'bbeb2dca9feed6ac88d71234a9dc5ae8aeed4275'
SHA256 = '25178f8133ac55a44188a6f51507b3cb458968c1946b3c692746bb6feb0bda2c'


def main():
    """Check the tarball, create an isolated source tree and register the host targets."""
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('archive', type=Path)
    parser.add_argument('output', type=Path)
    args = parser.parse_args()
    with args.archive.open('rb') as stream:
        if hashlib.file_digest(stream, 'sha256').hexdigest() != SHA256:
            parser.error('expected the GitLab Mesa archive at ' + REVISION)
        stream.seek(0)
        args.output.mkdir()
        with tarfile.open(fileobj=stream, mode='r:gz') as archive:
            archive.extractall(args.output, filter='data')

    # Meson's NIR targets and generated headers are internal to the Mesa build.
    tree = args.output / ('mesa-' + REVISION)
    targets = runpy.run_path(str(Path(__file__).with_name('bsn_build.py')))
    subdir = tree / 'src/bigsurf'
    subdir.mkdir()
    (subdir / 'meson.build').write_text(targets['frontend_targets']())
    with (tree / 'meson.build').open('a') as project:
        project.write("\nsubdir('src/bigsurf')\n")
    targets['write_identity'](tree, REVISION, ['meson.build', 'src/bigsurf/meson.build'])
    print(tree)


if __name__ == '__main__':
    main()
