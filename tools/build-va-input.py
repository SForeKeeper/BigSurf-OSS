#!/usr/bin/env python3
"""Build #461 input tests and existing hevcencode against an existing VA kit.

Does not modify that kit or tools/build-va.py. No hardware access. The separate
output contains patched libva-utils hevcencode, not a different encode engine.
Run Python with -I when source paths refer to fetched source material.
"""
import argparse
from pathlib import Path
import platform
import shutil
import subprocess


LOG = None


def run(args, check=True):
    command = '+ ' + ' '.join(map(str, args))
    print(command, flush=True)
    result = subprocess.run(list(map(str, args)), stdout=subprocess.PIPE,
                            stderr=subprocess.STDOUT, text=True)
    print(result.stdout, end='', flush=True)
    if LOG:
        with LOG.open('a') as stream:
            stream.write(command + '\n' + result.stdout)
    if check:
        result.check_returncode()
    return result


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--va-build', type=Path, required=True)
    parser.add_argument('--output', type=Path, required=True)
    parser.add_argument('--cc', default='clang')
    parser.add_argument('--skip-host-tests', action='store_true',
                        help='only rebuild tools when production test inputs are unchanged')
    args = parser.parse_args()
    repo = Path(__file__).resolve().parents[1]
    kit = args.va_build.resolve()
    out = args.output.resolve()
    out.mkdir(parents=True, exist_ok=False)
    global LOG
    LOG = out / 'build.log'
    src = kit / 'src/libva-utils'
    root = kit / 'root/opt/bigsurf-va'
    common = kit / 'build/libva-utils/common/libcommon.a'
    adapter = repo / 'userspace/BigSurfVA/input'
    apple = platform.system() == 'Darwin'
    cflags = [args.cc, '-std=gnu11', '-g', '-O2', '-Wall', '-Wextra', '-I' + str(adapter),
              '-I' + str(root / 'include')]
    if apple:
        cflags += ['-arch', 'x86_64', '-mmacosx-version-min=14.4']
    frameworks = ['-framework', 'IOSurface', '-framework', 'CoreFoundation', '-lbsm'] if apple else []
    production = [adapter / 'bva_input.c', adapter / 'bva_hevc_input.c']
    if apple:
        production += [adapter / 'bva_iosurface.c', adapter / 'bva_capture_transport.c', adapter / 'bva_capture_mach.c']
    if apple and not args.skip_host_tests:
        run(cflags + ['-Werror', adapter / 'tests/InputTests.c', adapter / 'bva_input.c',
                      adapter / 'bva_iosurface.c'] + frameworks + ['-o', out / 'InputTests'])
        run([out / 'InputTests'])
        run(cflags + ['-Werror', adapter / 'tests/HevcInputTests.c'] + production +
            frameworks + ['-o', out / 'HevcInputTests'])
        run([out / 'HevcInputTests'])
    # Capture belongs to SurfaceGUI. Only build the isolated encoder receiver;
    # the former child-owned ScreenCaptureKit launcher is not part of new kits.
    # Only source text is copied/patched; no configure scripts from the source
    # directory are run. Existing compiled display glue selects the same DRM path.
    patched = out / 'src/encode'
    patched.mkdir(parents=True)
    shutil.copyfile(src / 'encode/hevcencode.c', patched / 'hevcencode.c')
    for patch in sorted((repo / 'userspace/BigSurfVA/patches/libva-utils').glob('*.patch')):
        # This focused build copies only hevcencode; the full VA builder also
        # applies sibling patches for H.264/AV1.
        if 'a/encode/hevcencode.c' in patch.read_text():
            command = ['patch', '--batch', '--force', '-p1', '-d', out / 'src', '-i', patch]
            # --force suppresses patch's automatic reversal heuristics. A kit
            # may hold pristine OR already-patched sources; skip only when the
            # explicit reverse dry-run confirms that every hunk is applied.
            if run(command + ['--dry-run'], check=False).returncode == 0:
                run(command)
            elif run(command + ['--dry-run', '-R'], check=False).returncode == 0:
                message = f'Confirmed already applied: {patch.name}\n'
                print(message, end='', flush=True)
                with LOG.open('a') as stream:
                    stream.write(message)
            else:
                raise SystemExit(f'patch neither applies nor reverses cleanly: {patch}')
    suffix = '.dylib' if apple else '.so'
    libs = [root / ('lib/lib' + name + suffix) for name in ('va', 'va-drm', 'drm')]
    encode_compile = cflags + ['-Wno-unused-parameter', '-Wno-sign-compare', '-DHAVE_VA_DRM=1',
                               '-I' + str(src / 'common'), patched / 'hevcencode.c']
    encode_link = [common] + libs + ['-lpthread', '-lm', '-Wl,-rpath,' + str(root / 'lib')]
    # Ordinary full-kit builds must not acquire an undeclared adapter dependency.
    run(encode_compile + encode_link + ['-o', out / 'hevcencode-default'])
    run(encode_compile + ['-DBIGSURF_VA_INPUT=1'] + production + encode_link +
        frameworks + ['-o', out / 'hevcencode'])


if __name__ == '__main__':
    main()
