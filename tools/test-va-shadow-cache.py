#!/usr/bin/env python3
"""Compile iHD's patched production surface lifecycle against small CPU/GPU doubles.

Use --media-driver <media-driver source tree>. No GPU/device access; no source imports.
"""
import argparse
from pathlib import Path
import subprocess
import tempfile

ROOT = Path(__file__).resolve().parents[1]


def main():
    p = argparse.ArgumentParser(description=__doc__)
    p.add_argument('--media-driver', type=Path, required=True)
    args = p.parse_args()
    source = (args.media_driver / 'media_softlet/linux/common/ddi/media_libva_util_next.cpp').read_text()
    names = ['BigSurfKeepHwShadow', 'FreeSurface', 'FreeBuffer', 'LockSurface', 'LockSurfaceInternal',
             'UnlockSurface', 'CreateShadowResource', 'SwizzleSurfaceByHW']
    functions = []
    for name in names:
        token = ('static bool ' if name == 'BigSurfKeepHwShadow' else 'MediaLibvaUtilNext::') + name + '('
        start = source.index(token)
        start = source.rfind('\n', 0, start) + 1
        end = source.index('\n}', start) + 2
        functions.append(source[start:end])
    interface = (args.media_driver / 'media_softlet/linux/common/ddi/media_libva_interface_next.cpp').read_text()
    start = interface.index('uint32_t MediaLibvaInterfaceNext::MapBuffer2LockFlags(')
    functions.append(interface[start:interface.index('\n}', start) + 2])
    with tempfile.TemporaryDirectory(prefix='bigsurf-va-shadow-') as tmp:
        tmp = Path(tmp)
        (tmp / 'shadow_cache_production.inc').write_text('\n\n'.join(functions) + '\n')
        exe = tmp / 'ShadowCacheTests'
        subprocess.run(['xcrun', 'clang++', '-std=c++17', '-Wall', '-Wextra', '-Werror',
                        '-Wno-unused-parameter', '-I', str(tmp),
                        str(ROOT / 'userspace/BigSurfVA/tests/ShadowCacheTests.cpp'), '-o', str(exe)], check=True)
        subprocess.run([str(exe)], check=True)


if __name__ == '__main__':
    main()
