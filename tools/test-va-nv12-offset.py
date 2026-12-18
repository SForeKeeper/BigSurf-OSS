#!/usr/bin/env python3
"""CPU-only #777 production builder/GMM/MOS and real CoreVideo input test.
Run with -I against a VA kit. No GPU or source-kit mutation.
"""
import argparse
import os
from pathlib import Path
import shutil
import subprocess


def function(text, name):
    start = text.index(name)
    brace = text.index('{', start)
    depth = 1
    end = brace + 1
    while depth:
        depth += (text[end] == '{') - (text[end] == '}')
        end += 1
    return text[start:end] + '\n'


def main():
    p = argparse.ArgumentParser(description=__doc__)
    p.add_argument('--va-build', type=Path, required=True)
    p.add_argument('--output', type=Path, required=True)
    p.add_argument('--apply-offset-patch', action='store_true', help='test the next patch on a private copy of existing source')
    a = p.parse_args()
    repo = Path(__file__).resolve().parents[1]
    out = a.output.resolve()
    out.mkdir(parents=True, exist_ok=False)
    kit = a.va_build.resolve()
    prefix = kit / 'root/opt/bigsurf-va'
    source = kit / 'src/media-driver'

    def run(args, env=None):
        with (out / 'test.log').open('a') as log:
            log.write('+ ' + ' '.join(map(str, args)) + '\n')
            log.flush()
            subprocess.run(list(map(str, args)), check=True, stdout=log, stderr=subprocess.STDOUT, env=env)

    ddi = 'media_softlet/linux/common/ddi/media_libva_util_next.cpp'
    if a.apply_offset_patch:
        copy = out / 'source'
        dest = copy / ddi
        dest.parent.mkdir(parents=True)
        shutil.copyfile(source / ddi, dest)
        run(['patch', '--batch', '--force', '-p1', '-d', copy, '-i', repo / 'userspace/BigSurfVA/patches/media-driver/0007-Preserve-linear-external-NV12-plane-byte-offsets.patch'])
        text = dest.read_text()
    else:
        text = (source / ddi).read_text()
    (out / 'builder.inc').write_text(function(text, 'VAStatus MediaLibvaUtilNext::GenerateGmmParamsForNoneCompressionExternalSurface('))
    (out / 'plane_offsets.inc').write_text(function(text, 'static void ApplyExternalNv12PlaneOffsets('))
    mos = (source / 'media_softlet/linux/common/os/mos_interface.cpp').read_text()
    (out / 'resource.inc').write_text(function(mos, 'MOS_STATUS MosInterface::GetResourceInfo('))
    adapter = repo / 'userspace/BigSurfVA/input'
    common = ['-arch', 'x86_64', '-g', '-O2', '-Wall', '-Wextra', '-Werror', '-I' + str(adapter), '-I' + str(prefix / 'include')]
    objects = []
    for name in ('bva_input', 'bva_iosurface'):
        obj = out / (name + '.o')
        run(['clang', '-std=gnu11', *common, '-c', adapter / (name + '.c'), '-o', obj])
        objects.append(obj)
    # Read installed pkg-config include flags, replacing its deployment prefix.
    pc = (prefix / 'lib/pkgconfig/igdgmm.pc').read_text().replace('/opt/bigsurf-va', str(prefix))
    variables = {'prefix': str(prefix)}
    for line in pc.splitlines():
        if '=' in line and not line.startswith(('Cflags:', 'Libs:')):
            key, value = line.split('=', 1)
            if key != 'prefix':
                for k, v in variables.items():
                    value = value.replace('${' + k + '}', v)
                variables[key] = value
    flags = next(line.split(':', 1)[1] for line in pc.splitlines() if line.startswith('Cflags:'))
    for k, v in variables.items():
        flags = flags.replace('${' + k + '}', v)
    binary = out / 'Nv12OffsetTests'
    run(['clang++', '-std=c++17', *common, '-D__linux__',
         *[flag.replace('-I', '-isystem', 1) if flag.startswith('-I') else flag for flag in flags.split()], '-I' + str(out),
         adapter / 'tests/Nv12OffsetTests.mm', *objects, '-L' + str(prefix / 'lib'), '-ligdgmm',
         '-framework', 'CoreVideo', '-framework', 'IOSurface', '-framework', 'Foundation', '-o', binary])
    run([binary], env=dict(os.environ, DYLD_LIBRARY_PATH=str(prefix / 'lib')))
    print(out / 'test.log')


if __name__ == '__main__':
    main()
