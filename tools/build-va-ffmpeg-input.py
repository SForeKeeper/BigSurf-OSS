#!/usr/bin/env python3
"""Build zero-copy FFmpeg VA-API input binaries and run host tests (#781).

Accepts either a build-video.py VA-API encode directory (ffmpeg-encode-build/)
or a linked FFmpeg static prefix (such as build/hecate-x86-deps-va-001), and
either a direct /opt/bigsurf-va prefix or a build-va.py kit directory. Run with
python3 -I. Creates a new output directory only and never modifies input prefixes.
"""
import argparse
import json
import os
from pathlib import Path
import shutil
import subprocess


def resolve_ffmpeg(raw: Path):
    ff = raw.resolve()
    if (ff / 'ffmpeg-encode-build/libavcodec/libavcodec.a').is_file():
        inc = ['-I' + str(ff / 'src/ffmpeg'), '-I' + str(ff / 'ffmpeg-encode-build')]
        lib_dir = ff / 'ffmpeg-encode-build'
        avlibs = [lib_dir / 'libavcodec/libavcodec.a', lib_dir / 'libavutil/libavutil.a']
        extra = []
        return inc, avlibs, extra

    prefix = ff / 'prefix' if (ff / 'prefix/lib/libavcodec.a').is_file() else ff
    if not (prefix / 'lib/libavcodec.a').is_file() or not (prefix / 'include/libavcodec/avcodec.h').is_file():
        raise SystemExit(f'missing FFmpeg static build or prefix under: {ff}')
    inc = ['-I' + str(prefix / 'include')]
    avlibs = [prefix / 'lib/libavcodec.a', prefix / 'lib/libavutil.a']
    extra = []
    for companion in ('libSvtAv1Enc.a', 'libx264.a', 'libx265.a'):
        archive = prefix / 'lib' / companion
        if archive.is_file():
            avlibs.append(archive)
    if len(avlibs) > 2:
        extra.extend(['-lc++', '-framework', 'VideoToolbox', '-framework', 'CoreServices'])
    return inc, avlibs, extra


def resolve_va(raw: Path) -> Path:
    va = raw.resolve()
    if (va / 'root/opt/bigsurf-va/include/va/va.h').is_file():
        va = va / 'root/opt/bigsurf-va'
    if not (va / 'include/va/va.h').is_file() or not (va / 'lib/libva.2.dylib').is_file():
        raise SystemExit(f'missing VA headers/libraries under: {va}')
    return va


def main():
    p = argparse.ArgumentParser(description=__doc__)
    p.add_argument('--ffmpeg-build', type=Path, required=True)
    p.add_argument('--va-prefix', type=Path, required=True)
    p.add_argument('--output', type=Path, required=True)
    p.add_argument('--xe-shim', type=Path, default=None,
                   help='optional xe_noop_drm_shim build directory to build/run genuine iHD submission checks')
    p.add_argument('--skip-host-tests', action='store_true',
                   help='relink only when test/owner/input sources are unchanged')
    p.add_argument('--compile-only', action='store_true',
                   help='compile all test and production binaries without executing them (e.g. cross-arch builds)')
    a = p.parse_args()

    repo = Path(__file__).resolve().parents[1]
    out = a.output.resolve()
    out.mkdir(parents=True, exist_ok=False)
    tmp = out / '.tmp'
    tmp.mkdir()

    ff_inc, avlibs, ff_extra = resolve_ffmpeg(a.ffmpeg_build)
    va = resolve_va(a.va_prefix)
    src = repo / 'userspace/BigSurfVA/input'

    archs = subprocess.run(['xcrun', 'lipo', '-archs', str(avlibs[0])],
                           capture_output=True, text=True, check=True).stdout.split()
    arch = 'arm64' if archs == ['arm64'] else 'x86_64'

    common = ['xcrun', 'clang', '-target', f'{arch}-apple-macos14.4', '-O2', '-g',
              '-Wall', '-Wextra', '-Werror', '-I' + str(src), '-I' + str(va / 'include'), *ff_inc]
    libs = ['-L' + str(va / 'lib'), '-lva-drm', '-lva', '-ldrm', '-lpthread', '-lm', '-lbsm',
            '-framework', 'CoreFoundation', '-framework', 'CoreVideo', '-framework', 'CoreMedia',
            *ff_extra, '-Wl,-rpath,' + str(va / 'lib')]

    base_env = dict(os.environ, TMPDIR=str(tmp), DYLD_LIBRARY_PATH=str(va / 'lib'))

    def run(args, extra_env=None):
        env = dict(base_env, **(extra_env or {}))
        with (out / 'build.log').open('a') as log:
            log.write('+ ' + ' '.join(map(str, args)) + '\n')
            log.flush()
            subprocess.run(list(map(str, args)), check=True, stdout=log, stderr=subprocess.STDOUT, env=env)

    production = [src / name for name in ('bva_ffmpeg.c', 'bva_ffmpeg_owner.c', 'bva_input.c')]

    if not a.skip_host_tests:
        run(common + [src / 'tests/CaptureTransportTests.c', src / 'bva_capture_transport.c',
                      src / 'bva_capture_mach.c', '-lbsm', '-framework', 'IOSurface',
                      '-framework', 'CoreFoundation', '-o', out / 'CaptureTransportTests'])
        if not a.compile_only:
            run([out / 'CaptureTransportTests'])

        run(common + [src / 'tests/FfmpegOwnerTests.c', src / 'bva_ffmpeg_owner.c',
                      *avlibs, *libs, '-o', out / 'FfmpegOwnerTests'])
        if not a.compile_only:
            run([out / 'FfmpegOwnerTests'])

        run(common + [src / 'tests/InputTests.c', src / 'bva_input.c', src / 'bva_iosurface.c',
                      '-framework', 'IOSurface', '-framework', 'CoreFoundation', '-o', out / 'InputTests'])
        if not a.compile_only:
            run([out / 'InputTests'])

        mock_drv = out / 'mock_drv_video.so'
        run(common + ['-I' + str(src / 'tests'), src / 'tests/MockVaDriver.c', '-dynamiclib',
                      '-install_name', '@rpath/mock_drv_video.so', '-L' + str(va / 'lib'), '-lva',
                      '-o', mock_drv])
        run(common + ['-I' + str(src / 'tests'), src / 'tests/FfmpegPipelineTests.c',
                      *production, src / 'bva_iosurface.c', mock_drv, *avlibs, *libs,
                      '-framework', 'IOSurface', '-Wl,-rpath,' + str(out),
                      '-o', out / 'FfmpegPipelineTests'])
        if not a.compile_only:
            run([out / 'FfmpegPipelineTests'],
                extra_env={'LIBVA_DRIVERS_PATH': str(out), 'LIBVA_DRIVER_NAME': 'mock'})

        if a.xe_shim is not None:
            shim_dylib = a.xe_shim.resolve() / 'libbsxe_xe_noop_drm_shim.dylib'
            dri_dir = va / 'lib/dri'
            if not shim_dylib.is_file() or not (dri_dir / 'iHD_drv_video.so').is_file():
                raise SystemExit(f'--xe-shim requires {shim_dylib} and {dri_dir / "iHD_drv_video.so"}')
            run(common + [src / 'tests/FfmpegIhdShimTests.c', *production, src / 'bva_iosurface.c',
                          *avlibs, *libs, '-framework', 'IOSurface', '-o', out / 'FfmpegIhdShimTests'])
            if not a.compile_only:
                report_path = out / 'ihd-shim-report.json'
                run([out / 'FfmpegIhdShimTests', '/dev/dri/renderD128'],
                    extra_env={
                        'DYLD_INSERT_LIBRARIES': str(shim_dylib),
                        'LIBVA_DRIVERS_PATH': str(dri_dir),
                        'LIBVA_DRIVER_NAME': 'iHD',
                        'MESA_SHADER_CACHE_DISABLE': 'true',
                        'INTEL_STUB_GPU_PLATFORM': 'lnl',
                        'BSXE_XE_SHIM_FAKE': 'engines=rcs0+bcs0+ccs0+vcs0+vecs0',
                        'BSXE_XE_SHIM_REPORT': str(report_path),
                    })
                rep = json.loads(report_path.read_text())
                cmds = {c['name']: c for c in rep.get('commands', [])}
                if rep.get('opens_refused') or any(c.get('errnos') for c in cmds.values()):
                    raise SystemExit(f'iHD shim test reported refused opens or ioctl errors: {report_path}')
                if cmds.get('XE_VM_BIND', {}).get('count', 0) < 2 or cmds.get('XE_EXEC', {}).get('count', 0) < 2:
                    raise SystemExit(f'iHD shim test did not record expected VM_BIND/XE_EXEC activity: {report_path}')

    run(common + production + [src / 'bva_ffmpeg_generated.c', src / 'bva_iosurface.c',
                               *avlibs, *libs, '-framework', 'IOSurface', '-o', out / 'ffmpeg-generated'])
    # 2732x2048 H.264 encode timing from memory (upload or user-pointer input, #780).
    run(common + [repo / 'userspace/BigSurfVA/tools/enc780-ipad.c', src / 'bva_input.c', *avlibs, *libs,
                  '-o', out / 'enc780-ipad'])
    # The receiver has no ScreenCaptureKit calls; only SurfaceGUI captures.
    objects = []
    for source in production + [src / 'bva_iosurface.c', src / 'bva_capture_transport.c', src / 'bva_capture_mach.c']:
        obj = out / (source.stem + '.o')
        run(common + ['-c', source, '-o', obj])
        objects.append(obj)
    run(common + ['-fobjc-arc', '-fblocks', src / 'bva_capture_ffmpeg.m', *objects, *avlibs, *libs,
                  '-framework', 'Foundation', '-framework', 'IOSurface',
                  '-framework', 'CoreGraphics', '-o', out / 'capture-ffmpeg'])
    run(common + [repo / 'userspace/BigSurfVA/tools/va-sync-time.c', '-dynamiclib',
                  '-install_name', '@rpath/libva-sync-time.dylib', *libs, '-o', out / 'libva-sync-time.dylib'])

    shutil.rmtree(tmp, ignore_errors=True)
    print(out)


if __name__ == '__main__':
    main()
