#!/usr/bin/env python3
"""Build the BigSurfVideo userland (#112) for x86_64 macOS 14.4+; no device access.

  python3 -I tools/build-video.py --output build/video-NNN [--stages V0,V1,V2] [--jobs 6]
      [--userland build/xe-userland-video-NNN] [--shim build/xe-shim-video-NNN] [--clips DIR ...]

  python3 -I tools/build-video.py --stages E4 --va build/va-NNN --output build/video-e4-NNN
      Builds standalone FFmpeg/ffprobe VA-API encode tools against the existing VA runtime; no iHD rebuild or GPU submission.

  python3 -I tools/build-video.py --stages E6 --output build/video-e6-NNN
      Builds bin/libbsvenc_vt.dylib (software libx264/libx265 + dlopened libva h264_vaapi/hevc_vaapi) and runs real
      Rosetta/x86_64 VTCompressionSession + VTDecompressionSession round-trip and mock-VA hardware tests.

Stages (each builds into --output and runs its host tests; build.json records inputs, commands, outputs, tests):
  V0  bin/libbsvstub.dylib (the VideoToolbox stub decoder, also built into the Metal plugin by
      userspace/BigSurfMetal/build.py), bin/bsv-vtlist, tests/vtstub_test; the test registers the stub in-process
      and decodes HEVC and H.264 through VideoToolbox in both stub modes (Rosetta runs the x86_64 binaries).
  V1  lib/libvulkan_intel.dylib and lib/libdrm.2.dylib from --userland (a tools/build-xe-userland.py build with
      --video-codecs h264dec,h265dec,av1dec,vp9dec; never the graphics kits' userland), bin/bsv-probe; the probe
      runs over --shim (userspace/BigSurfXe/shim/build.py against the same userland): without HuC ANV offers
      H.264, AV1 and VP9 decode and no H.265, with BSXE_XE_SHIM_HUC=9.4.13 also H.265, and every session binds.
  V2  dav1d and FFmpeg from userspace/BigSurfVideo/sources.lock (fetched by full SHA into build/src-cache/<name>.git,
      tree checked, checked out into <output>/src/<name>); dav1d static, C only (DAV1D_OPTIONS), FFmpeg static and
      minimal with libdav1d (FFMPEG_CONFIGURE), installed into <output>/dav1d-root and <output>/ffmpeg-root;
      bin/bsv-dec linked against them. Host tests: --sw on each FATE clip of --clips matches the checksums in the
      pinned tree's tests/ref/fate, each AV1 clip (AOM_CLIPS) the MD5s of libaom's .md5 file beside it, twice with
      identical output.
  V3  bin/libbsvdec_vt.dylib (the VideoToolbox decoder for avc1/avc3/hvc1/hev1/av01/vp09, back ends sw and vulkan;
      FFmpeg from V2, so V3 runs with V2), tests/vtdec_test. Host tests: vtdec_test encode makes H.264, HEVC and HEVC
      Main 10 clips with B-frames with VideoToolbox's encoder (tests/clips-vt), bsv-dec --sw decodes them; then for
      every FATE/AOM clip and those three, vtdec_test check decodes through VTDecompressionSession with the sw back
      end (synchronous, asynchronous, temporal processing, each ended by FinishDelayedFrames; both sample
      descriptions of H.264/HEVC) and passes when every picture equals bsv-dec --sw's and the emitted frames equal
      Apple's decoder's in count and order (where VideoToolbox has an Apple decoder for the codec). vtdec_test
      stream-check compares real-time H.264 Constrained Baseline and Main in avc1/avc3 against bsv-dec --sw through
      resolution changes and IDR recovery. With --shim: the
      vulkan back end over the noop shim emits a picture for every sample (nothing executes, so the pixels are not
      checked). The field-coded H.264 clip is declined (Apple's decoder takes it); tests/VtDecTests runs the Metal
      plugin's bigsurf-metal-vtdec switch (plugin/nvmtl_vtdec.h); vtdec_test probe records VTIsHardwareDecodeSupported
      before and after the registrations (build.json vt_hardware_decode). #441 V5: tests/SurfPlanTests checks the
      vulkan back end's copy plan (vt/bsv_surfplan.c) against CoreVideo's 420v/x420 IOSurface layouts for every clip
      size and window and its refusals; over the shim each clip reads gpu-copies 1, cpu-copies 0, transfers 0 (one GPU
      copy into a kept IOSurface import, vt/bsv_surfcopy.c), BSVDEC_VT_COPY=transfer reads one V3 transfer a picture,
      and the sw checks read gpu-copies 0. #428: with the harness holding 12 pictures (a pool of 13 or more surfaces)
      every surface is imported once. #963: tests/OrderTests checks the presentation-order counts (vt/bsv_order.c)
      against a model player. #428 run W: every bsv run checks the decoder's `picture pts` lines (each
      picture's sample in decode order and its time, as the player got them); vtdec_test run --seek decodes the clip,
      then again from its second sync sample marked ResetDecoderBeforeDecoding, and every picture of the second pass
      must be its first-pass picture (bf-hevc, bf-h264 and bf-open.hevc, an open-GOP clip with CRA/RASL pictures made
      with the host ffmpeg's libx265); with 40 pictures held every held picture is unchanged when released. #696: the
      x265 HDR10 clip (HDR_CLIP, mastering display and light level only as SEI) gives every picture the SEI's values as
      its kCVImageBuffer attachments, and with --container-hdr (the description carries other values) the
      description's.
Run with python3 -I. Nothing here is built from refs/.
"""
import argparse
import hashlib
import json
import os
import platform
from pathlib import Path
import importlib.util
import re
import shutil
import subprocess

ROOT = Path(__file__).resolve().parents[1]
VIDEO = ROOT / 'userspace/BigSurfVideo'
TARGET = 'x86_64-apple-macos14.4'
WARN = ['-Wall', '-Wextra', '-Werror']
VT_FRAMEWORKS = ['-framework', 'CoreFoundation', '-framework', 'CoreMedia', '-framework', 'CoreVideo',
                 '-framework', 'VideoToolbox', '-framework', 'IOSurface']
DEFAULT_STAGES = ('V0', 'V1', 'V2', 'V3')
STAGES = (*DEFAULT_STAGES, 'E4', 'E6')
SOURCES_LOCK = VIDEO / 'sources.lock'
CACHE = ROOT / 'build/src-cache'
# FFmpeg n9.0.2 (PLAN-video.md section 5 V2): static, no programs, decoders and parsers H.264, HEVC, AV1, VP9 with
# their Vulkan hwaccels, libdav1d for AV1 in software (libavcodec's own AV1 decoder decodes only through a hwaccel), the demuxers for MP4/MOV, Matroska/WebM, IVF, OBU and raw H.264/HEVC, the file protocol.
# No autodetected dependency (VideoToolbox, zlib, iconv ...), no x86 assembly (no NASM here; the C paths are the
# bit-exact reference the assembly is tested against).
FFMPEG_CONFIGURE = ('--prefix=/opt/bigsurf-video', '--enable-static', '--disable-shared', '--enable-pic',
                    '--disable-programs', '--disable-doc', '--disable-debug', '--disable-autodetect',
                    '--disable-everything', '--disable-avdevice', '--disable-avfilter', '--disable-swscale',
                    '--disable-swresample', '--disable-network', '--disable-x86asm',
                    '--enable-decoder=h264,hevc,av1,vp9,libdav1d', '--enable-libdav1d', '--enable-parser=h264,hevc,av1,vp9',
                    '--enable-demuxer=mov,matroska,ivf,obu,h264,hevc', '--enable-protocol=file',
                    '--enable-vulkan', '--enable-hwaccel=h264_vulkan,hevc_vulkan,av1_vulkan,vp9_vulkan',
                    '--arch=x86_64', '--target-os=darwin', '--enable-cross-compile')
# E4: a standalone VA-API CLI over the existing VA runtime, not a decoder/plugin rebuild.
# libva-drm supplies the DRM display; direct FFmpeg DRM PRIME interop is not needed for raw NV12 upload.
FFMPEG_ENCODE_CONFIGURE = ('--prefix=/opt/bigsurf-video-e4', '--enable-static', '--disable-shared', '--enable-pic',
                           '--disable-programs', '--enable-ffmpeg', '--enable-ffprobe', '--disable-doc', '--disable-debug',
                           '--disable-autodetect', '--disable-everything', '--disable-avdevice', '--disable-network',
                           '--disable-swresample', '--disable-x86asm', '--disable-libdrm', '--enable-vaapi',
                           '--enable-avfilter', '--enable-swscale', '--enable-pthreads',
                           '--enable-decoder=rawvideo,h264,hevc',
                           '--enable-encoder=h264_vaapi,hevc_vaapi,av1_vaapi,rawvideo,wrapped_avframe',
                           '--enable-hwaccel=h264_vaapi', '--enable-parser=h264,hevc,av1',
                           '--enable-demuxer=rawvideo,h264,hevc',
                           '--enable-muxer=h264,hevc,ivf,rawvideo,null', '--enable-protocol=file,pipe',
                           '--enable-filter=hwupload,hwdownload,format,null,psnr,setpts,scale',
                           '--arch=x86_64', '--target-os=darwin', '--enable-cross-compile')
# E6 (#466, #772): minimal static libavcodec/libavutil for libbsvenc_vt.dylib, carrying
# software libx264/libx265 encoders (host/Rosetta round trip) and hardware h264_vaapi/hevc_vaapi
# encoders (resolved at runtime via bsv_va_dl.c so the dylib links OS libraries only).
FFMPEG_E6_CONFIGURE = ('--prefix=/opt/bigsurf-video-e6', '--enable-static', '--disable-shared', '--enable-pic',
                       '--disable-programs', '--disable-doc', '--disable-debug', '--disable-autodetect',
                       '--disable-everything', '--disable-avdevice', '--disable-avfilter', '--disable-avformat',
                       '--disable-swscale', '--disable-swresample', '--disable-network', '--disable-x86asm',
                       '--disable-libdrm', '--enable-gpl', '--enable-pthreads',
                       '--enable-vaapi', '--enable-libx264', '--enable-libx265',
                       '--enable-encoder=libx264,libx265,h264_vaapi,hevc_vaapi',
                       '--arch=x86_64', '--target-os=darwin', '--enable-cross-compile')
# FATE clips (SOURCES.txt): file, FATE test, hash column (adler32 for framecrc, md5
# for framemd5).
FATE_CLIPS = (('BA1_Sony_D.jsv', 'h264-conformance-ba1_sony_d', 'adler32'),
              ('WP_A_Toshiba_3.bit', 'hevc-conformance-WP_A_Toshiba_3', 'adler32'),
              ('WP_A_MAIN10_Toshiba_3.bit', 'hevc-conformance-WP_A_MAIN10_Toshiba_3', 'adler32'),
              ('vp90-2-00-quantizer-00.webm', 'vp9-00-quantizer-00', 'md5'),
              # fate-002: conformance windows with a left and top offset, field pictures one per sample
              ('CONFWIN_A_Sony_1.bit', 'hevc-conformance-CONFWIN_A_Sony_1', 'adler32'),
              ('CVFC1_Sony_C.jsv', 'h264-conformance-cvfc1_sony_c', 'adler32'),
              ('CVFI1_SVA_C.264', 'h264-conformance-cvfi1_sva_c', 'adler32'),
              ('vp92-2-20-10bit-yuv420.webm', 'vp9p2-20-10bit-yuv420', 'md5'))
# AV1 conformance clips (fate-002) with libaom's per-frame MD5 files beside them (FATE decodes no AV1 clip): the MD5 of
# each listed frame's planes is bsv-dec's md5 column.
AOM_CLIPS = ('av1-1-b8-02-allintra.ivf', 'av1-1-b8-01-size-226x226.ivf', 'av1-1-b10-00-quantizer-00.ivf')
# H.264 that libbsvdec_vt.dylib declines (frame_mbs_only_flag 0: fields one per sample), with the subtype to try.
DECLINE_CLIPS = (('CVFI1_SVA_C.264', 'avc1'),)
# #696: x265 HEVC Main 10 PQ in a .mov without mdcv/clli boxes; its SEI payloads as
# kCVImageBufferMasteringDisplayColorVolumeKey (P3 D65 primaries in G, B, R order, max 1000, min 0.005 cd/m2) and
# kCVImageBufferContentLightLevelInfoKey (MaxCLL 1000, MaxFALL 400) bytes, and vtdec_test --container-hdr's values.
HDR_CLIP = 'hdr10-pq-3840x2160-60fps-5s.mov'
HDR_SEI = ('33c286c41d4c0bb884d03e803d1340420098968000000032', '03e80190')
HDR_CONTAINER = ('21349baa199608fc8a4839083d13404202625a0000000032', '07d001f4')
BSV_CODECS = 6   # avc1 avc3 hvc1 hev1 av01 vp09 (vt/bsv_dec_vt.h BSV_DECVT_CODECS)
# dav1d 1.5.4 (#435 V4): static, C only (no NASM here; its assembly is checked bit-exact against the C), no tools.
DAV1D_OPTIONS = ('--buildtype=release', '--default-library=static', '--libdir=lib', '-Denable_asm=false',
                 '-Denable_tools=false', '-Denable_tests=false', '-Denable_examples=false')
SHIM_ENV = {'MESA_SHADER_CACHE_DISABLE': 'true', 'INTEL_STUB_GPU_PLATFORM': 'lnl'}


def sha(path):
    return hashlib.sha256(Path(path).read_bytes()).hexdigest()


class Build:
    def __init__(self, args):
        self.args = args
        self.out = args.output.resolve()
        self.commands, self.tests = [], {}
        self.env = {k: v for k, v in os.environ.items() if not k.startswith(('DYLD_', 'NVMTL_', 'ANV_', 'INTEL_'))}
        self.env.update(LANG='C', LC_ALL='C', ZERO_AR_DATE='1', MACOSX_DEPLOYMENT_TARGET='14.4')

    def run(self, argv, cwd=None, env=None, check=True, log=None):
        argv = [str(a) for a in argv]
        self.commands.append({'argv': argv, 'cwd': str(cwd) if cwd else None})
        p = subprocess.run(argv, cwd=cwd, env=env or self.env, capture_output=True, text=True)
        if log:
            (self.out / 'logs').mkdir(exist_ok=True)
            (self.out / 'logs' / log).write_text(p.stdout + p.stderr)
        if check and p.returncode:
            raise SystemExit(f'{Path(argv[0]).name} failed ({p.returncode}): {(p.stderr or p.stdout)[-3000:]}')
        return p

    def clang(self, sources, out, *flags, objc=False, target=TARGET):
        argv = ['xcrun', 'clang', '-target', target, '-O2', *WARN, f'-ffile-prefix-map={ROOT}=/src']
        if objc:
            argv.append('-fobjc-arc')
        self.run(argv + [*map(str, sources), '-o', out, *flags])

    def v0(self):
        b, t = self.out / 'bin', self.out / 'tests'
        b.mkdir(exist_ok=True); t.mkdir(exist_ok=True)
        stub = b / 'libbsvstub.dylib'
        self.clang([VIDEO / 'vt/bsv_stub.c'], stub, '-dynamiclib', '-install_name', '@rpath/libbsvstub.dylib', *VT_FRAMEWORKS)
        self.clang([VIDEO / 'vt/bsv_vtlist.m'], b / 'bsv-vtlist', '-framework', 'Foundation', '-framework', 'Metal',
                   '-framework', 'VideoToolbox', '-framework', 'CoreFoundation', objc=True)
        self.clang([VIDEO / 'tests/vtstub_test.c'], t / 'vtstub_test', *VT_FRAMEWORKS)
        for mode in ('session', 'factory'):
            p = self.run([t / 'vtstub_test', stub, mode], check=False, log=f'vtstub_test-{mode}.log')
            self.tests[f'vtstub_test {mode}'] = p.returncode == 0

    def e4(self):
        """Build upstream FFmpeg VA-API encoders against an existing BigSurfVA runtime; no GPU submission."""
        if not self.args.va:
            raise SystemExit('--va is required for E4 (existing build-va.py output)')
        va = self.args.va.resolve()
        prefix = va / 'root/opt/bigsurf-va'
        for path in (prefix / 'include/va/va.h', prefix / 'lib/libva.2.dylib',
                     prefix / 'lib/libva-drm.2.dylib', va / 'pc/libva.pc', va / 'pc/libva-drm.pc'):
            if not path.is_file():
                raise SystemExit(f'E4 needs existing VA runtime input: {path}')
        tool = lambda n: self.run(['xcrun', '-f', n]).stdout.strip()
        sdk = self.run(['xcrun', '--show-sdk-path']).stdout.strip()
        src, source = self.source('ffmpeg')
        build, binaries = self.out / 'ffmpeg-encode-build', self.out / 'bin'
        build.mkdir(); binaries.mkdir(exist_ok=True)
        flags = f'-target {TARGET} -isysroot {sdk} -ffile-prefix-map={self.out}=/build -ffile-prefix-map={ROOT}=/src'
        env = dict(self.env, PATH='/usr/bin:/bin:/usr/sbin:/sbin', PKG_CONFIG_LIBDIR=str(va / 'pc'))
        self.run([src / 'configure', *FFMPEG_ENCODE_CONFIGURE,
                  f'--cc={tool("clang")}', f'--ar={tool("ar")}', f'--nm={tool("nm")}', f'--ranlib={tool("ranlib")}',
                  f'--sysroot={sdk}', f'--extra-cflags={flags}', f'--extra-ldflags=-target {TARGET} -isysroot {sdk}',
                  '--pkg-config=/opt/homebrew/bin/pkg-config'], cwd=build, env=env, log='ffmpeg-e4-configure.log')
        self.run(['make', f'-j{self.args.jobs}', 'ffmpeg', 'ffprobe'], cwd=build, env=env, log='ffmpeg-e4-make.log')
        runtime_env = dict(self.env, DYLD_LIBRARY_PATH=str(prefix / 'lib'))
        for program in ('ffmpeg', 'ffprobe'):
            shutil.copy2(build / program, binaries / program)
            p = self.run([binaries / program, '-version'], env=runtime_env, check=False, log=f'e4-{program}-version.log')
            self.tests[f'E4 {program} runs against existing VA runtime'] = p.returncode == 0
        for encoder in ('h264_vaapi', 'hevc_vaapi', 'av1_vaapi'):
            p = self.run([binaries / 'ffmpeg', '-hide_banner', '-h', f'encoder={encoder}'],
                         env=runtime_env, check=False, log=f'e4-{encoder}-help.log')
            self.tests[f'E4 {encoder} CLI available (no media submission)'] = p.returncode == 0 and f'Encoder {encoder}' in p.stdout
        cfg = (build / 'config_components.h').read_text()
        self.tests['E4 H264 VA-API decode and hwdownload compiled (no hardware decode)'] = all(
            f'#define CONFIG_{name} 1' in cfg for name in ('H264_VAAPI_HWACCEL', 'HWDOWNLOAD_FILTER', 'IVF_MUXER'))
        self.e4_timing(prefix, runtime_env)
        self.vaapi_ffmpeg = {'source': source, 'configure': FFMPEG_ENCODE_CONFIGURE, 'va_build': str(va),
                             'acceptance': 'Host CLI/data-flow only; hardware encode/decode acceptance is the Surface run.'}

    def e4_timing(self, prefix, runtime_env):
        """Native RAM input and real vaSyncBuffer call timing, never a media submission on the host."""
        tools = ROOT / 'userspace/BigSurfVA/tools'
        binaries, libraries, tests = (self.out / name for name in ('bin', 'lib', 'tests'))
        libraries.mkdir(exist_ok=True); tests.mkdir(exist_ok=True)
        shutil.copy2(ROOT / 'tools/video-decode-check.sh', binaries / 'video-decode-check.sh')
        feeder, interposer = binaries / 'bsv-ram-feed', libraries / 'libva-sync-time.dylib'
        self.clang([tools / 'ram-feed.c'], feeder, '-std=gnu17')
        self.clang([tools / 'va-sync-time.c'], interposer, '-std=gnu17', '-dynamiclib',
                   '-install_name', '@rpath/libva-sync-time.dylib', '-I', prefix / 'include',
                   '-L', prefix / 'lib', '-lva', '-lpthread')
        payload = 'BigSurf RAM input' * 16384
        fixture = tests / 'e4-ram-input.txt'
        fixture.write_text(payload)
        p = self.run([feeder, fixture, '--', '/bin/cat'], check=False)
        self.tests['E4 RAM feeder delivers the complete preloaded input'] = p.returncode == 0 and p.stdout == payload
        p = self.run([feeder, fixture, '--', '/usr/bin/false'], check=False, log='e4-ram-child-failure.log')
        self.tests['E4 RAM feeder preserves child failure'] = p.returncode == 1
        blocked = tests / 'e4-blocked-child.c'
        blocked.write_text('''#include <unistd.h>
int main(void) { for (;;) pause(); }
''')
        self.clang([blocked], tests / 'e4-blocked-child')
        p = self.run([feeder, '--timeout-seconds', '1', fixture, '--', tests / 'e4-blocked-child'],
                     check=False, log='e4-ram-timeout.log')
        self.tests['E4 RAM feeder bounds a blocked child'] = p.returncode == 124
        probe = tests / 'e4-sync-probe.c'
        probe.write_text('''#include <stddef.h>
#include <va/va.h>
int main(void) { return vaSyncBuffer(NULL, 0, 0) == VA_STATUS_ERROR_INVALID_DISPLAY ? 0 : 1; }
''')
        self.clang([probe], tests / 'e4-sync-probe', '-I', prefix / 'include', '-L', prefix / 'lib', '-lva')
        p = self.run([tests / 'e4-sync-probe'], env=dict(runtime_env, DYLD_INSERT_LIBRARIES=str(interposer)),
                     check=False, log='e4-sync-forward.log')
        self.tests['E4 timing interposer preserves invalid-display result (no GPU)'] = p.returncode == 0

    def e6_va_headers(self):
        """Populate <output>/e6-va-include/va from pinned libva without running meson."""
        inc = self.out / 'e6-va-include'
        (inc / 'va').mkdir(parents=True)
        va_src, va_meta = self.source('libva')
        meson_txt = (va_src / 'meson.build').read_text()
        ver = {k: re.search(rf'^va_api_{k}_version\s*=\s*(\d+)', meson_txt, re.M)[1]
               for k in ('major', 'minor', 'micro')}
        api_ver = f'{ver["major"]}.{ver["minor"]}.{ver["micro"]}'
        for h in sorted((va_src / 'va').glob('*.h')) + [va_src / 'va/drm/va_drm.h']:
            shutil.copy2(h, inc / 'va' / h.name)
        vh = (va_src / 'va/va_version.h.in').read_text()
        for k, v in (('@VA_API_MAJOR_VERSION@', ver['major']), ('@VA_API_MINOR_VERSION@', ver['minor']),
                     ('@VA_API_MICRO_VERSION@', ver['micro']), ('@VA_API_VERSION@', api_ver)):
            vh = vh.replace(k, v)
        (inc / 'va/va_version.h').write_text(vh)
        return inc, api_ver, va_meta

    def e6_deps_for(self, arch, tool, sdk, va_inc, api_ver):
        """Build static bsv_va_dl.a, libx264.a, libx265.a, and FFmpeg encoders for `arch`."""
        target = f'{arch}-apple-macos14.4'
        deps = self.out / f'e6-deps-{arch}'
        lib, pc = deps / 'lib', deps / 'lib/pkgconfig'
        pc.mkdir(parents=True)

        va_dl_obj = deps / 'bsv_va_dl.o'
        va_dl_lib = lib / 'libbsv_va_dl.a'
        self.clang([VIDEO / 'vt/bsv_va_dl.c'], va_dl_obj, '-c', '-std=gnu17', '-fPIC', '-I', va_inc, target=target)
        self.run([tool('ar'), 'rcs', va_dl_lib, va_dl_obj])
        for name, desc in (('libva', 'libva core'), ('libva-drm', 'libva DRM')):
            (pc / f'{name}.pc').write_text(
                f'prefix={deps}\nlibdir=${{prefix}}/lib\nincludedir={va_inc}\n'
                f'Name: {name}\nDescription: {desc}\nVersion: {api_ver}\n'
                f'Libs: -L${{libdir}} -lbsv_va_dl\nCflags: -I${{includedir}}\n')

        common_flags = f'-target {target} -isysroot {sdk} -ffile-prefix-map={self.out}=/build -ffile-prefix-map={ROOT}=/src'
        x264_src, x264_meta = self.source('x264')
        x264_build = self.out / f'e6-x264-{arch}'
        x264_build.mkdir()
        x264_host = 'aarch64-apple-darwin' if arch == 'arm64' else 'x86_64-apple-darwin'
        x264_env = dict(self.env, PATH='/usr/bin:/bin:/usr/sbin:/sbin',
                        CC=f'{tool("clang")} {common_flags}', AR=tool('ar'), RANLIB=tool('ranlib'))
        self.run([x264_src / 'configure', f'--host={x264_host}', f'--prefix={deps}',
                  '--enable-static', '--disable-cli', '--enable-pic', '--disable-asm', '--disable-opencl',
                  '--bit-depth=8', '--chroma-format=420'], cwd=x264_build, env=x264_env, log=f'e6-x264-{arch}-configure.log')
        self.run(['make', f'-j{self.args.jobs}', 'install-lib-static'], cwd=x264_build, env=x264_env, log=f'e6-x264-{arch}-make.log')

        x265_src, x265_meta = self.source('x265')
        cml = x265_src / 'source/CMakeLists.txt'
        txt = cml.read_text()
        if '#cmake_policy(SET CMP0025 OLD)' not in txt:
            for old, new in (('cmake_policy(SET CMP0025 OLD)', '#cmake_policy(SET CMP0025 OLD)'),
                             ('cmake_policy(SET CMP0054 OLD)', '#cmake_policy(SET CMP0054 OLD)'),
                             ('if(${CMAKE_CXX_COMPILER_ID} STREQUAL "Clang")', 'if(CMAKE_CXX_COMPILER_ID MATCHES "Clang")')):
                txt = txt.replace(old, new)
            cml.write_text(txt)
        x265_build = self.out / f'e6-x265-{arch}'
        cm_env = dict(self.env, PATH='/opt/homebrew/bin:/usr/bin:/bin:/usr/sbin:/sbin')
        self.run(['cmake', '-S', x265_src / 'source', '-B', x265_build, '-G', 'Ninja',
                  '-DCMAKE_BUILD_TYPE=Release', f'-DCMAKE_OSX_ARCHITECTURES={arch}',
                  f'-DCMAKE_SYSTEM_PROCESSOR={arch}', '-DCMAKE_OSX_DEPLOYMENT_TARGET=14.4',
                  f'-DCMAKE_OSX_SYSROOT={sdk}', f'-DCMAKE_C_COMPILER={tool("clang")}',
                  f'-DCMAKE_CXX_COMPILER={tool("clang++")}', f'-DCMAKE_C_FLAGS={common_flags}',
                  f'-DCMAKE_CXX_FLAGS={common_flags}', f'-DCMAKE_INSTALL_PREFIX={deps}',
                  '-DENABLE_SHARED=OFF', '-DENABLE_CLI=OFF', '-DENABLE_ASSEMBLY=OFF',
                  '-DCMAKE_POLICY_VERSION_MINIMUM=3.5'],
                 env=cm_env, log=f'e6-x265-{arch}-cmake.log')
        self.run(['ninja', '-C', x265_build, f'-j{self.args.jobs}', 'install'], env=cm_env, log=f'e6-x265-{arch}-ninja.log')

        ff_src, ff_meta = self.source('ffmpeg')
        ff_build, ff_root = self.out / f'ffmpeg-e6-{arch}', self.out / f'ffmpeg-e6-root-{arch}'
        ff_build.mkdir()
        ff_cfg = tuple(f'--arch={arch}' if opt.startswith('--arch=') else opt for opt in FFMPEG_E6_CONFIGURE)
        ff_env = dict(self.env, PATH='/usr/bin:/bin:/usr/sbin:/sbin', PKG_CONFIG_LIBDIR=str(pc))
        self.run([ff_src / 'configure', *ff_cfg,
                  f'--cc={tool("clang")}', f'--cxx={tool("clang++")}', f'--ar={tool("ar")}',
                  f'--nm={tool("nm")}', f'--ranlib={tool("ranlib")}', f'--sysroot={sdk}',
                  f'--extra-cflags={common_flags} -I{va_inc}',
                  f'--extra-ldflags=-target {target} -isysroot {sdk} -L{lib}',
                  '--extra-libs=-lc++',
                  '--pkg-config=/opt/homebrew/bin/pkg-config', '--pkg-config-flags=--static'],
                 cwd=ff_build, env=ff_env, log=f'ffmpeg-e6-{arch}-configure.log')
        self.run(['make', f'-j{self.args.jobs}'], cwd=ff_build, env=ff_env, log=f'ffmpeg-e6-{arch}-make.log')
        self.run(['make', 'install', f'DESTDIR={ff_root}'], cwd=ff_build, env=ff_env, log=f'ffmpeg-e6-{arch}-install.log')
        cfg = (ff_build / 'config_components.h').read_text()
        enabled = sorted(m.group(1).lower() for m in re.finditer(r'#define CONFIG_(\w+_ENCODER) 1', cfg))
        return deps, ff_root / 'opt/bigsurf-video-e6', {'ffmpeg': dict(ff_meta, configure=ff_cfg, enabled=enabled),
                                                        'x264': x264_meta, 'x265': x265_meta}

    def e6_link_set(self, arch, deps, ff_prefix, va_inc, out_bin, out_test):
        target = f'{arch}-apple-macos14.4'
        out_bin.mkdir(parents=True, exist_ok=True); out_test.mkdir(parents=True, exist_ok=True)
        library = out_bin / 'libbsvenc_vt.dylib'
        static_libs = [
            ff_prefix / 'lib/libavcodec.a', ff_prefix / 'lib/libavutil.a',
            deps / 'lib/libx264.a', deps / 'lib/libx265.a', deps / 'lib/libbsv_va_dl.a',
        ]
        self.clang([VIDEO / 'vt/bsv_enc_vt.c', *static_libs], library,
                   '-std=gnu17', '-dynamiclib', '-install_name', '@rpath/libbsvenc_vt.dylib',
                   '-Wl,-exported_symbol,_BSVEncVT_API', '-Wl,-exported_symbol,_BSVEncVT_CreateInstance',
                   '-I', ff_prefix / 'include', '-I', deps / 'include', '-I', va_inc,
                   '-lc++', '-lm', '-lpthread', *VT_FRAMEWORKS, target=target)
        mock_va = out_test / 'libbsv_mock_va.dylib'
        self.clang([VIDEO / 'tests/bsv_mock_va.c'], mock_va, '-std=gnu17', '-dynamiclib',
                   '-install_name', '@rpath/libbsv_mock_va.dylib', '-I', va_inc, '-lpthread', target=target)
        harness = out_test / 'vtenc_test'
        self.clang([VIDEO / 'tests/vtenc_test.c'], harness, '-std=gnu17',
                   '-I', va_inc, '-lm', *VT_FRAMEWORKS, target=target)
        vtlist = out_bin / 'bsv-vtlist'
        self.clang([VIDEO / 'vt/bsv_vtlist.m'], vtlist, '-framework', 'Foundation', '-framework', 'Metal',
                   '-framework', 'VideoToolbox', '-framework', 'CoreFoundation', objc=True, target=target)
        for item in (library, mock_va, harness, vtlist):
            self.run(['codesign', '-s', '-', '--force', item])
        return library, mock_va, harness, vtlist

    def e6(self):
        # Opt-in VideoToolbox encoder stage (#466, #771, #772): cross-compile and statically
        # verify the production x86_64 deliverables, and run real VTCompressionSession +
        # VTDecompressionSession round-trip and mock-VA tests on the host's native arch.
        tool = lambda n: self.run(['xcrun', '-f', n]).stdout.strip()
        sdk = self.run(['xcrun', '--show-sdk-path']).stdout.strip()
        va_inc, api_ver, va_meta = self.e6_va_headers()
        deps_x86, ff_x86, meta_x86 = self.e6_deps_for('x86_64', tool, sdk, va_inc, api_ver)
        b, t = self.out / 'bin', self.out / 'tests'
        lib_x86, mock_x86, test_x86, vtlist_x86 = self.e6_link_set('x86_64', deps_x86, ff_x86, va_inc, b, t)

        otool = self.run(['xcrun', 'otool', '-L', lib_x86]).stdout.splitlines()[1:]
        deps_linked = [line.split(' (')[0].strip() for line in otool if line.strip()]
        os_only = all(d == '@rpath/libbsvenc_vt.dylib' or d.startswith(('/usr/lib/', '/System/Library/'))
                      for d in deps_linked)
        exports = set(self.run(['xcrun', 'nm', '-gU', '-j', lib_x86]).stdout.split())
        uuids = {}
        cs_ok = True
        for item in (lib_x86, vtlist_x86, mock_x86, test_x86):
            u = self.run(['xcrun', 'dwarfdump', '--uuid', item]).stdout.strip()
            uuids[str(item.relative_to(self.out))] = u
            cs = self.run(['codesign', '--verify', '--verbose=2', item], check=False)
            cs_ok = cs_ok and cs.returncode == 0 and 'x86_64' in u
        self.e6_sources = dict(meta_x86, libva=va_meta, uuids=uuids, host_test_arch=platform.machine())
        self.tests['E6 x86_64 libbsvenc_vt.dylib links OS libraries only, exact exports, valid UUIDs and codesign'] = (
            os_only and exports == {'_BSVEncVT_API', '_BSVEncVT_CreateInstance'} and cs_ok)

        host_arch = platform.machine()
        if host_arch != 'x86_64':
            deps_h, ff_h, _ = self.e6_deps_for(host_arch, tool, sdk, va_inc, api_ver)
            host_dir = t / f'host-{host_arch}'
            run_lib, run_mock, run_test, run_vtlist = self.e6_link_set(
                host_arch, deps_h, ff_h, va_inc, host_dir / 'bin', host_dir / 'tests')
            gate_dir = host_dir / 'tests'
        else:
            run_lib, run_mock, run_test, run_vtlist = lib_x86, mock_x86, test_x86, vtlist_x86
            gate_dir = t

        vtenc_gate = gate_dir / 'VtEncTests'
        self.clang([ROOT / 'userspace/BigSurfMetal/tests/VtEncTests.c'], vtenc_gate,
                   target=f'{host_arch}-apple-macos14.4')
        self.tests['VtEncTests: bigsurf-metal-vtenc / NVMTL_VTENC decision, WindowServer exclusion, and VA defaults'] = (
            self.run([vtenc_gate], check=False, log='VtEncTests.log').returncode == 0)

        p = self.run([run_test, '--diagnostic', run_lib], check=False, log='vtenc_test-diagnostic.log')
        self.tests['E6 diagnostic encoder lifecycle (no backend)'] = p.returncode == 0

        p = self.run([run_test, '--backend', 'sw', run_lib], check=False, log='vtenc_test-sw.log')
        self.tests['E6 software libavcodec round trip + parsec_session_contract (avc1 + hvc1, RealTime, AllowFrameReordering, GOP, ForceKeyFrame, bitrate reconfig, IOSurface 32BGRA/420v)'] = p.returncode == 0

        fake_drm = t / 'mock-renderD128'
        fake_drm.write_bytes(b'mock-drm')
        p = self.run([run_test, '--backend', 'va', '--va-lib', run_mock, '--drm-device', fake_drm, run_lib],
                     check=False, log='vtenc_test-va.log')
        self.tests['E6 libva hardware backend over mock VA + parsec_session_contract (avc1 + hvc1 parameter packing, CBR/HRD, MaxAllowedFrameQP, GOP, ForceKeyFrame, reconfig, fault cleanup)'] = p.returncode == 0
        fake_drm.unlink()

        p = self.run([run_test, '--backend', 'va-missing', '--va-lib', run_mock, run_lib],
                     check=False, log='vtenc_test-va-missing.log')
        self.tests['E6 libva backend refuses cleanly when DRM render node is absent'] = p.returncode == 0

        p_def = self.run([run_vtlist, '--no-metal'], check=False, log='vtenc-list-default.log')
        self.tests['E6 default bsv-vtlist excludes encoder unless opted in'] = (
            p_def.returncode == 0 and 'org.bigsurf.videoencoder.' not in p_def.stdout)

        p_diag = self.run([run_vtlist, '--no-metal', '--encoder-diagnostic', run_lib],
                          check=False, log='vtenc-list-diag.log')
        p_sw = self.run([run_vtlist, '--no-metal', '--encoder', run_lib, '--encoder-backend', 'sw'],
                        check=False, log='vtenc-list-sw.log')
        p_va = self.run([run_vtlist, '--no-metal', '--encoder', run_lib, '--encoder-backend', 'va',
                         '--va-lib', run_mock], check=False, log='vtenc-list-va.log')
        self.tests['E6 explicit diagnostic and backend listings (none, sw, va)'] = (
            p_diag.returncode == 0 and 'org.bigsurf.videoencoder.diagnostic.avc1' in p_diag.stdout and
            p_sw.returncode == 0 and 'EncoderID=org.bigsurf.videoencoder.avc1' in p_sw.stdout and
            'EncoderID=org.bigsurf.videoencoder.hvc1' in p_sw.stdout and
            p_va.returncode == 0 and 'IsHardwareAccelerated=1' in p_va.stdout)
        if host_arch != 'x86_64':
            shutil.rmtree(t / f'host-{host_arch}')

    def userland(self):
        u = self.args.userland
        if not u:
            raise SystemExit('--userland is required for V1 and V2')
        u = u.resolve()
        rec = json.loads((u / 'build.json').read_text())
        if rec.get('pass') is not True or not rec.get('identity', {}).get('video_codecs'):
            raise SystemExit(f'{u} is not a passing userland build with --video-codecs')
        return u, rec

    def v1(self):
        u, _ = self.userland()
        b, lib = self.out / 'bin', self.out / 'lib'
        b.mkdir(exist_ok=True); lib.mkdir(exist_ok=True)
        for name in ('libvulkan_intel.dylib', 'libdrm.2.dylib'):
            (lib / name).write_bytes((u / 'stage/lib' / name).read_bytes())
        self.vk_include = u / 'src/mesa/include'
        self.clang([VIDEO / 'dec/bsv_probe.c'], b / 'bsv-probe', '-std=gnu17', '-I', self.vk_include,
                   '-Wl,-rpath,@executable_path/../lib')
        if not self.args.shim:
            raise SystemExit('--shim is required for V1')
        shim = self.args.shim.resolve() / 'libbsxe_xe_noop_drm_shim.dylib'
        for huc in ('', '9.4.13'):
            env = dict(self.env, **SHIM_ENV, DYLD_INSERT_LIBRARIES=str(shim))
            if huc:
                env['BSXE_XE_SHIM_HUC'] = huc
            p = self.run([b / 'bsv-probe', lib / 'libvulkan_intel.dylib'], env=env, check=False,
                         log=f'bsv-probe-huc-{huc or "none"}.log')
            exts = next((l.split()[2:] for l in p.stdout.splitlines() if l.startswith('video extensions:')), [])
            want = {'VK_KHR_video_decode_h264', 'VK_KHR_video_decode_av1', 'VK_KHR_video_decode_vp9'}
            h265 = 'VK_KHR_video_decode_h265' in exts
            self.tests[f'bsv-probe shim huc={huc or "none"}'] = p.returncode == 0 and want <= set(exts) and h265 == bool(huc)

    def source(self, name):
        """A sources.lock row fetched by full SHA, checked against commit and tree, checked out into <output>/src/name."""
        memo = getattr(self, '_sources_checked_out', None)
        if memo is None:
            memo = self._sources_checked_out = {}
        if name in memo:
            return memo[name]
        spec = importlib.util.spec_from_file_location('build_xe_userland', ROOT / 'tools/build-xe-userland.py')
        bxu = importlib.util.module_from_spec(spec); spec.loader.exec_module(bxu)
        rows = [l.split('\t') for l in SOURCES_LOCK.read_text().splitlines() if l and not l.startswith('#')]
        row = next(dict(zip(('kind', 'name', 'url', 'commit', 'tree'), r)) for r in rows if r[:2] == ['source', name])
        shared_repo = CACHE / (name + '.git')
        have_shared = (shared_repo / 'HEAD').is_file() and bxu.git(
            ['--git-dir', str(shared_repo), 'cat-file', '-e', row['commit'] + '^{commit}'],
            env=bxu.git_env(CACHE), check=False).returncode == 0
        if have_shared:
            got = bxu.fetch_source(row, CACHE)
        else:
            # Never write into a symlinked shared build/src-cache from a worktree: fetch into
            # <output>/src-cache, seeding from a local fixed-input checkout when available.
            local_cache = self.out / 'src-cache'
            local_seed = next((d / 'src' / name for d in sorted((ROOT / 'build').glob('hecate-x86-deps-*'))
                               if (d / 'src' / name / '.git').exists() and bxu.git(
                                   ['--git-dir', str(d / 'src' / name / '.git'), 'cat-file', '-e', row['commit'] + '^{commit}'],
                                   env=bxu.git_env(d), check=False).returncode == 0), None)
            got = bxu.fetch_source(row, local_cache, allow_file=bool(local_seed),
                                   url=str(local_seed) if local_seed else None)
        if got['commit'] != row['commit'] or got['tree'] != row['tree']:
            raise SystemExit(f'{name} cache holds {got["commit"]} tree {got["tree"]}, not the lock')
        src = self.out / 'src' / name
        bxu.checkout_source(got['repo'], row['commit'], src, self.out / 'src' / f'.index-{name}')
        res = (src, {'commit': row['commit'], 'tree': row['tree'], 'fetched': got['fetched']})
        memo[name] = res
        return res

    def dav1d(self, tool, sdk):
        src, self.dav1d_source = self.source('dav1d')
        q = lambda v: "'" + str(v).replace('\\', '\\\\').replace("'", "\\'") + "'"
        ql = lambda vs: '[' + ', '.join(q(v) for v in vs) + ']'
        cflags = ['-target', TARGET, '-isysroot', sdk, f'-ffile-prefix-map={self.out}=/build', f'-ffile-prefix-map={ROOT}=/src']
        cross = self.out / 'dav1d-cross.ini'
        cross.write_text('\n'.join([
            '[binaries]', f'c = {ql([tool("clang")])}', f'ar = {q(tool("ar"))}', f'strip = {q(tool("strip"))}', "pkg-config = 'false'",
            '[properties]', 'needs_exe_wrapper = false',
            '[built-in options]', f'c_args = {ql(cflags)}', f'c_link_args = {ql(["-target", TARGET, "-isysroot", sdk])}',
            '[host_machine]', "system = 'darwin'", "cpu_family = 'x86_64'", "cpu = 'x86_64'", "endian = 'little'"]) + '\n')
        build, root = self.out / 'dav1d-build', self.out / 'dav1d-root'
        env = dict(self.env, PATH='/opt/homebrew/bin:/usr/bin:/bin:/usr/sbin:/sbin')
        self.run(['meson', 'setup', build, src, '--cross-file', cross, f'--prefix={root}', *DAV1D_OPTIONS], env=env, log='dav1d-setup.log')
        self.run(['ninja', '-C', build, f'-j{self.args.jobs}'], env=env, log='dav1d-ninja.log')
        self.run(['meson', 'install', '-C', build, '--no-rebuild', '--quiet'], env=env, log='dav1d-install.log')
        return root

    def ffmpeg(self):
        tool = lambda n: self.run(['xcrun', '-f', n]).stdout.strip()
        sdk = self.run(['xcrun', '--show-sdk-path']).stdout.strip()
        dav1d = self.dav1d(tool, sdk)
        self.dav1d_lib = dav1d / 'lib/libdav1d.a'
        src, self.ffmpeg_source = self.source('ffmpeg')
        build, root = self.out / 'ffmpeg-build', self.out / 'ffmpeg-root'
        build.mkdir()
        cflags = f'-target {TARGET} -isysroot {sdk} -I{self.vk_include} -ffile-prefix-map={self.out}=/build -ffile-prefix-map={ROOT}=/src'
        env = dict(self.env, PATH='/usr/bin:/bin:/usr/sbin:/sbin', PKG_CONFIG_LIBDIR=str(dav1d / 'lib/pkgconfig'))
        self.run([src / 'configure', *FFMPEG_CONFIGURE, f'--cc={tool("clang")}', f'--ar={tool("ar")}', f'--nm={tool("nm")}',
                  f'--ranlib={tool("ranlib")}', f'--sysroot={sdk}', f'--extra-cflags={cflags}',
                  '--pkg-config=/opt/homebrew/bin/pkg-config', '--pkg-config-flags=--static',
                  f'--extra-ldflags=-target {TARGET} -isysroot {sdk}'], cwd=build, env=env, log='ffmpeg-configure.log')
        self.run(['make', f'-j{self.args.jobs}'], cwd=build, env=env, log='ffmpeg-make.log')
        self.run(['make', 'install', f'DESTDIR={root}'], cwd=build, env=env, log='ffmpeg-install.log')
        cfg = (build / 'config_components.h').read_text()
        enabled = sorted(m.group(1).lower() for m in re.finditer(r'#define CONFIG_(\w+_(?:DECODER|HWACCEL|DEMUXER|PARSER)) 1', cfg))
        self.ffmpeg_enabled = enabled
        return root / 'opt/bigsurf-video'

    def v2(self):
        if not hasattr(self, 'vk_include'):
            self.vk_include = self.userland()[0] / 'src/mesa/include'
        prefix = self.ffmpeg()
        b = self.out / 'bin'
        b.mkdir(exist_ok=True)
        libs = [prefix / 'lib' / f'lib{n}.a' for n in ('avformat', 'avcodec', 'avutil')] + [self.dav1d_lib]
        self.ffmpeg_prefix = prefix
        self.clang([VIDEO / 'dec/bsv_dec.c', VIDEO / 'dec/bsv_vk.c', *libs], b / 'bsv-dec', '-std=gnu17', '-I', prefix / 'include',
                   '-I', self.vk_include, '-lm', '-Wl,-rpath,@executable_path/../lib')
        if not self.args.clips:
            raise SystemExit('--clips is required for V2')
        refs = self.out / 'src/ffmpeg/tests/ref/fate'
        checks = [(name, f'FATE {test}', [l.split(',')[-1].strip() for l in (refs / test).read_text().splitlines() if l and not l.startswith('#')],
                   6 if kind == 'adler32' else 7) for name, test, kind in FATE_CLIPS]
        checks += [(name, f'libaom {name}.md5', [l.split()[0] for l in self.clip(name + '.md5').read_text().splitlines() if l.strip()], 7)
                   for name in AOM_CLIPS]
        for name, label, want, col in checks:
            runs = []
            for k in (1, 2):
                out = self.out / 'tests' / f'{name}.sw{k}.sums'
                out.parent.mkdir(exist_ok=True)
                p = self.run([b / 'bsv-dec', '--sw', self.clip(name), out], check=False, log=f'bsv-dec-sw-{name}-{k}.log')
                lines = [l for l in out.read_text().splitlines() if not l.startswith('#')] if p.returncode == 0 else []
                runs.append(lines)
            got = [l.split()[col] for l in runs[0]]
            if label.startswith('libaom'):
                got = got[:len(want)]   # libaom's files list the first frames
            self.tests[f'bsv-dec --sw {name} == {label} ({len(want)} frames)'] = bool(want) and got == want
            self.tests[f'bsv-dec --sw {name} stable across two runs'] = bool(runs[0]) and runs[0] == runs[1]
            # The hardware path over the noop shim (PLAN V2 offline): ANV's Xe2 video command emission, sessions,
            # every frame submitted and downloaded; nothing executes, so the pixels are not checked.
            icd = self.out / 'lib/libvulkan_intel.dylib'
            if self.args.shim and icd.is_file():
                out = self.out / 'tests' / f'{name}.vk-shim.sums'
                env = dict(self.env, **SHIM_ENV, BSXE_XE_SHIM_HUC='9.4.13',
                           DYLD_INSERT_LIBRARIES=str(self.args.shim.resolve() / 'libbsxe_xe_noop_drm_shim.dylib'))
                p = self.run([b / 'bsv-dec', '--vk', icd, self.clip(name), out], env=env, check=False, log=f'bsv-dec-vk-shim-{name}.log')
                frames = [l for l in out.read_text().splitlines() if not l.startswith('#')] if p.returncode == 0 else []
                self.tests[f'bsv-dec --vk {name} over the noop shim: every frame'] = len(frames) == len(runs[0]) > 0

    def clip(self, name):
        for d in self.args.clips:
            if (d / name).is_file():
                return d.resolve() / name
        raise SystemExit(f'{name} is in none of --clips')

    def v3(self):
        prefix = getattr(self, 'ffmpeg_prefix', None)
        if not prefix:
            raise SystemExit('V3 links the FFmpeg V2 builds: run --stages V2,V3 (or all)')
        b, t = self.out / 'bin', self.out / 'tests'
        lib = lambda *n: [prefix / 'lib' / f'lib{x}.a' for x in n] + [self.dav1d_lib]
        inc = ['-std=gnu17', '-I', prefix / 'include', '-I', self.vk_include, '-lm']
        dec = b / 'libbsvdec_vt.dylib'
        self.clang([VIDEO / 'vt/bsv_dec_vt.c', VIDEO / 'vt/bsv_nal.c', VIDEO / 'dec/bsv_vk.c', VIDEO / 'vt/bsv_surfplan.c',
                    VIDEO / 'vt/bsv_surfcopy.c', *lib('avcodec', 'avutil')], dec, '-dynamiclib',
                   '-install_name', '@rpath/libbsvdec_vt.dylib', '-Wl,-exported_symbol,_BSVDecVT_API',
                   '-Wl,-rpath,@loader_path/../lib', *inc, *VT_FRAMEWORKS)
        harness = t / 'vtdec_test'
        self.clang([VIDEO / 'tests/vtdec_test.c', VIDEO / 'vt/bsv_nal.c', *lib('avformat', 'avcodec', 'avutil')], harness, *inc,
                   '-Wl,-rpath,@executable_path/../lib', *VT_FRAMEWORKS)
        # #441 V5: the copy plan against CoreVideo's own pool-buffer layouts.
        plan = t / 'SurfPlanTests'
        self.clang([VIDEO / 'tests/SurfPlanTests.c', VIDEO / 'vt/bsv_surfplan.c'], plan, '-std=gnu17', *VT_FRAMEWORKS)
        p = self.run([plan], check=False, log='SurfPlanTests.log')
        self.tests['SurfPlanTests: V5 copy plan == CoreVideo 420v/x420 layouts per clip size and window; refusals'] = p.returncode == 0
        # #963: the presentation-order counts against a model player fed the wallpaper's 240/120/60 hierarchical stream.
        order = t / 'OrderTests'
        self.clang([VIDEO / 'tests/OrderTests.c', VIDEO / 'vt/bsv_order.c'], order, '-std=gnu17')
        p = self.run([order], check=False, log='OrderTests.log')
        self.tests['OrderTests: steps back, repeats, drops, seeks and surface reuse counted as the model player showed them'] = p.returncode == 0
        # The Metal plugin's registration switch (bigsurf-metal-vtdec), compiled from the plugin's own header.
        gate = t / 'VtDecTests'
        self.clang([ROOT / 'userspace/BigSurfMetal/tests/VtDecTests.c'], gate)
        self.tests['VtDecTests: bigsurf-metal-vtdec / NVMTL_VTDEC decision and ANV_DEBUG'] = self.run([gate], check=False).returncode == 0
        declined = {n for n, _ in DECLINE_CLIPS}
        clips = [(self.clip(n), t / f'{n}.sw1.sums') for n in [n for n, _, _ in FATE_CLIPS] + list(AOM_CLIPS) if n not in declined]
        # Field-coded H.264: libbsvdec_vt.dylib declines the session and Apple's decoder delivers every sample.
        for n, sub in DECLINE_CLIPS:
            out = t / 'vtdec' / f'{n}.{sub}.sync.bsv-declined.rec'
            out.parent.mkdir(exist_ok=True)
            p = self.run([harness, 'run', '--decoder', 'bsv', '--lib', dec, '--backend', 'sw', '--mode', 'sync', '--subtype', sub,
                          self.clip(n), out], check=False, log=f'vtdec_test-decline-{n}.log')
            end = next((l for l in out.read_text().splitlines() if l.startswith('# end ')), '') if out.is_file() else ''
            f = dict(zip(end.split()[2::2], end.split()[3::2]))
            head = next((l for l in out.read_text().splitlines() if l.startswith('# vtdec_test run ')), '') if out.is_file() else ''
            samples = head.split(' samples ')[1].split()[0] if ' samples ' in head else '-'
            self.tests[f'vtdec_test {n} {sub}: declined (field coding), Apple decodes every sample'] = (
                p.returncode == 1 and 'took no session' in p.stderr and 'frame_mbs_only_flag 0' in p.stderr
                and f.get('bsv-sessions') == '0' and f.get('pictures') == samples and f.get('errors') == '0')
        enc = t / 'clips-vt'
        enc.mkdir(exist_ok=True)
        for kind, ext in (('h264', 'h264'), ('hevc', 'hevc'), ('hevc10', 'hevc')):
            clip = enc / f'bf-{kind}.{ext}'
            p = self.run([harness, 'encode', kind, 60, clip], check=False, log=f'vtdec_test-encode-{kind}.log')
            self.tests[f'vtdec_test encode {kind}: 60 frames with B-frames'] = p.returncode == 0
            sums = t / f'{clip.name}.sw1.sums'
            p = self.run([b / 'bsv-dec', '--sw', clip, sums], check=False, log=f'bsv-dec-sw-{clip.name}.log')
            self.tests[f'bsv-dec --sw {clip.name}'] = p.returncode == 0
            if p.returncode == 0:
                clips.append((clip, sums))
        # What VideoToolbox reports as hardware decode before and after the registrations (Safari's AV1/VP9 gate).
        p = self.run([harness, 'probe', '--lib', dec], check=False, log='vtdec_test-probe.log')
        self.probe = [l for l in p.stdout.splitlines() if l.startswith('VTIsHardwareDecodeSupported')]
        self.tests[f'vtdec_test probe: {BSV_CODECS} codecs registered'] = p.returncode == 0
        p = self.run([harness, 'stream-check', '--lib', dec, '--backend', 'sw'], check=False, log='vtdec_test-stream-check.log')
        self.tests['vtdec_test stream-check: real-time H.264 resize and IDR recovery match bsv-dec --sw'] = p.returncode == 0
        for clip, sums in clips:
            p = self.run([harness, 'check', '--lib', dec, '--backend', 'sw', '--gpu-copies', '0', clip, sums, t / 'vtdec'], check=False,
                         log=f'vtdec_test-check-sw-{clip.name}.log')
            self.tests[f'vtdec_test check sw {clip.name}: pictures == bsv-dec --sw, frames == Apple'] = p.returncode == 0
        # #428: a session nobody ends (the app quit with its player open) still writes its end line at exit, an idle
        # session writes an idle line, and the ring (written every 16 pictures here) holds every picture once.
        for clip, _ in clips:
            if clip.name not in ('bf-hevc10.hevc', 'bf-h264.h264'):
                continue
            sub = 'hvc1' if clip.suffix == '.hevc' else 'avc1'
            for end in ('idle', 'exit'):
                out = t / 'vtdec' / f'{clip.name}.{sub}.async.bsv-end-{end}.rec'
                p = self.run([harness, 'run', '--decoder', 'bsv', '--lib', dec, '--backend', 'sw', '--mode', 'async', '--subtype', sub,
                              '--end', end, clip, out], env=dict(self.env, BSVDEC_VT_RING='16'), check=False,
                             log=f'vtdec_test-end-{end}-{clip.name}.log')
                what = ('idle line, then one end line' if end == 'idle' else 'no invalidate: end line and exit note at exit')
                self.tests[f'vtdec_test end {end} {clip.name}: {what}, ring lines == pictures'] = (
                    p.returncode == 0 and f'vtdec_test {end}: 1 ' in p.stderr and 'FAIL' not in p.stderr)
        # #428 run W: a player that seeks back to a sync sample (or loops) marks the next sample
        # ResetDecoderBeforeDecoding; every picture after it must be the one the first pass gave (a CRA's RASL pictures
        # may be dropped). bf-open.hevc has CRA key frames with RASL pictures (libx265 open GOP: VideoToolbox's encoder
        # makes IDR key frames only); the decoder's `picture pts` lines must state every picture's sample and time.
        seek_clips = [enc / 'bf-hevc.hevc', enc / 'bf-h264.h264']
        ffmpeg = shutil.which('ffmpeg')
        openc = enc / 'bf-open.hevc'
        if ffmpeg:
            p = self.run([ffmpeg, '-hide_banner', '-v', 'error', '-y', '-f', 'lavfi', '-i', 'testsrc2=size=320x240:rate=30', '-frames:v', '72',
                          '-pix_fmt', 'yuv420p', '-c:v', 'libx265', '-x265-params',
                          'keyint=24:min-keyint=24:open-gop=1:bframes=3:scenecut=0:log-level=error', '-f', 'hevc', openc],
                         check=False, log='ffmpeg-x265-bf-open.log')
            if p.returncode == 0:
                seek_clips.append(openc)
        self.tests['bf-open.hevc: an open-GOP clip (libx265 through the host ffmpeg) for the seek check'] = openc in seek_clips
        for clip in seek_clips:
            sub = 'hvc1' if clip.suffix == '.hevc' else 'avc1'
            for mode in ('sync', 'temporal'):
                out = t / 'vtdec' / f'{clip.name}.{sub}.{mode}.bsv-seek.rec'
                p = self.run([harness, 'run', '--decoder', 'bsv', '--lib', dec, '--backend', 'sw', '--mode', mode, '--subtype', sub, '--seek',
                              clip, out], check=False, log=f'vtdec_test-seek-{mode}-{clip.name}.log')
                end = next((l for l in out.read_text().splitlines() if l.startswith('# end ')), '') if out.is_file() else ''
                f = dict(zip(end.split()[2::2], end.split()[3::2]))
                self.tests[f'vtdec_test seek {mode} {clip.name}: after ResetDecoderBeforeDecoding every picture is its first-pass picture'] = (
                    p.returncode == 0 and f.get('seek-bad') == '0' and int(f.get('seek-same', '0')) > 0)
        # A player holding 40 pictures (deeper than the 32 kept imports): every held picture is unchanged when released.
        clip = enc / 'bf-hevc10.hevc'
        out = t / 'vtdec' / f'{clip.name}.hvc1.temporal.bsv-hold40.rec'
        p = self.run([harness, 'run', '--decoder', 'bsv', '--lib', dec, '--backend', 'sw', '--mode', 'temporal', '--subtype', 'hvc1',
                      '--hold', '40', clip, out], check=False, log=f'vtdec_test-hold40-{clip.name}.log')
        end = next((l for l in out.read_text().splitlines() if l.startswith('# end ')), '') if out.is_file() else ''
        f = dict(zip(end.split()[2::2], end.split()[3::2]))
        self.tests[f'vtdec_test hold 40 {clip.name}: every held picture unchanged at release'] = (
            p.returncode == 0 and f.get('held-checked') == '60' and f.get('held-changed') == '0')
        # #696: the stream's SEI where the description has none; the description's values where it has them.
        clip = self.clip(HDR_CLIP)
        for tag, extra, (mdcv, cll) in (('sei', [], HDR_SEI), ('container', ['--container-hdr'], HDR_CONTAINER)):
            out = t / 'vtdec' / f'{clip.name}.hvc1.sync.bsv-hdr-{tag}.rec'
            p = self.run([harness, 'run', '--decoder', 'bsv', '--lib', dec, '--backend', 'sw', '--mode', 'sync', '--subtype', 'hvc1',
                          *extra, clip, out], check=False, log=f'vtdec_test-hdr-{tag}.log')
            want = f'vtdec_test colour: mastering 300 of 300 pictures {mdcv}, light level 300 of 300 pictures {cll}, 0 differ'
            line = 'mastering yes, light level yes (' + ('picture VUI); mastering from SEI' if tag == 'sei' else 'format description and picture VUI)\n')
            self.tests[f'vtdec_test hdr {tag} {clip.name}: every picture carries the {tag} mastering display and light level'] = (
                p.returncode == 0 and want in p.stderr and line in p.stderr)
        icd = self.out / 'lib/libvulkan_intel.dylib'
        if self.args.shim and icd.is_file():
            env = dict(self.env, **SHIM_ENV, BSXE_XE_SHIM_HUC='9.4.13',
                       DYLD_INSERT_LIBRARIES=str(self.args.shim.resolve() / 'libbsxe_xe_noop_drm_shim.dylib'))
            for clip, _ in clips:
                sub = ('avc3' if clip.name == 'CVFC1_Sony_C.jsv' else 'av01' if clip.name.startswith('av1-') else 'vp09' if clip.suffix == '.webm'
                       else 'avc1' if clip.suffix in ('.jsv', '.h264', '.264') else 'hvc1')
                out = t / 'vtdec' / f'{clip.name}.{sub}.async.bsv-vk-shim.rec'
                p = self.run([harness, 'run', '--decoder', 'bsv', '--lib', dec, '--backend', 'vulkan', '--icd', icd,
                              '--mode', 'async', '--subtype', sub, clip, out], env=env, check=False,
                             log=f'vtdec_test-vk-shim-{clip.name}.log')
                end = next((l for l in out.read_text().splitlines() if l.startswith('# end ')), '') if out.is_file() else ''
                f = dict(zip(end.split()[2::2], end.split()[3::2]))
                self.tests[f'vtdec_test vulkan back end {clip.name} over the noop shim: a picture for every sample'] = (
                    p.returncode == 0 and f.get('bsv-sessions') == '1' and f.get('pictures') == f.get('bsv-samples') != '0')
                # V5: every picture through one GPU copy into a kept import, none through FFmpeg's transfer or the CPU.
                self.tests[f'vtdec_test vulkan back end {clip.name} over the noop shim: gpu-copies 1, cpu-copies 0, transfers 0'] = (
                    p.returncode == 0 and f.get('gpu-copies') == '1' and f.get('cpu-copies') == '0' and f.get('transfers') == '0'
                    and 0 < int(f.get('imports', '0')) <= int(f.get('surfaces', '0')))
            # #428: a client holding 12 pictures makes the pool cycle 13 or more surfaces; each is imported once
            # (8 kept imports missed on every picture of such a pool, an import and an eviction per picture).
            clip = enc / 'bf-hevc10.hevc'
            out = t / 'vtdec' / f'{clip.name}.hvc1.async.bsv-vk-shim-hold12.rec'
            p = self.run([harness, 'run', '--decoder', 'bsv', '--lib', dec, '--backend', 'vulkan', '--icd', icd, '--mode', 'async',
                          '--subtype', 'hvc1', '--hold', '12', clip, out], env=env, check=False,
                         log=f'vtdec_test-vk-shim-hold12-{clip.name}.log')
            end = next((l for l in out.read_text().splitlines() if l.startswith('# end ')), '') if out.is_file() else ''
            f = dict(zip(end.split()[2::2], end.split()[3::2]))
            self.tests[f'vtdec_test vulkan back end {clip.name} --hold 12 over the noop shim: one import per pool surface'] = (
                p.returncode == 0 and f.get('pictures') == '60' and f.get('gpu-copies') == '1' and int(f.get('surfaces', '0')) > 12
                and f.get('imports') == f.get('surfaces'))
            # The V3 transfer stays the fallback: BSVDEC_VT_COPY=transfer takes it for every picture (here the cropped
            # clip, whose window V3 downloads and copies out on the CPU).
            clip = self.clip('CONFWIN_A_Sony_1.bit')
            out = t / 'vtdec' / f'{clip.name}.hvc1.async.bsv-vk-shim-transfer.rec'
            p = self.run([harness, 'run', '--decoder', 'bsv', '--lib', dec, '--backend', 'vulkan', '--icd', icd, '--mode', 'async',
                          '--subtype', 'hvc1', clip, out], env=dict(env, BSVDEC_VT_COPY='transfer'), check=False,
                         log=f'vtdec_test-vk-shim-transfer-{clip.name}.log')
            end = next((l for l in out.read_text().splitlines() if l.startswith('# end ')), '') if out.is_file() else ''
            f = dict(zip(end.split()[2::2], end.split()[3::2]))
            self.tests[f'vtdec_test vulkan back end {clip.name} BSVDEC_VT_COPY=transfer: the V3 transfer for every picture'] = (
                p.returncode == 0 and f.get('transfers') == f.get('bsv-pictures') != '0' and f.get('imports') == '0'
                and f.get('cpu-copies') == '1')

    def record(self):
        inputs = {str(p.relative_to(ROOT)): sha(p) for p in sorted(VIDEO.rglob('*'))
                  if p.is_file() and '__pycache__' not in p.parts}
        inputs['tools/build-video.py'] = sha(Path(__file__))
        if hasattr(self, 'vaapi_ffmpeg'):
            for name in ('ram-feed.c', 'va-sync-time.c'):
                path = ROOT / 'userspace/BigSurfVA/tools' / name
                inputs[str(path.relative_to(ROOT))] = sha(path)
        if hasattr(self, 'e6_sources'):
            for rel in ('userspace/BigSurfMetal/plugin/nvmtl_vtenc.h', 'userspace/BigSurfMetal/tests/VtEncTests.c'):
                inputs[rel] = sha(ROOT / rel)
        files = {str(p.relative_to(self.out)): sha(p) for p in sorted(self.out.rglob('*'))
                 if p.is_file() and p.name != 'build.json'
                 and p.relative_to(self.out).parts[0] in ('bin', 'lib', 'tests')}
        archs = {}
        for name in files:
            p = self.out / name
            if p.parent.name in ('bin', 'tests') and os.access(p, os.X_OK) or p.suffix == '.dylib':
                archs[name] = self.run(['xcrun', 'lipo', '-archs', p]).stdout.strip()
        extra = {}
        if hasattr(self, 'ffmpeg_source'):
            extra = {'ffmpeg': dict(self.ffmpeg_source, configure=FFMPEG_CONFIGURE, enabled=self.ffmpeg_enabled),
                     'dav1d': dict(self.dav1d_source, options=DAV1D_OPTIONS)}
        if hasattr(self, 'vaapi_ffmpeg'):
            extra['vaapi_ffmpeg'] = self.vaapi_ffmpeg
        if hasattr(self, 'e6_sources'):
            extra['e6_encoder'] = self.e6_sources
        if hasattr(self, 'probe'):
            extra['vt_hardware_decode'] = self.probe
        result = {'schema': 1, 'pass': all(self.tests.values()), 'stages': self.stages, 'target': TARGET, **extra,
                  'clang': self.run(['xcrun', 'clang', '--version']).stdout.splitlines()[0],
                  'inputs': inputs, 'commands': self.commands, 'tests': self.tests, 'archs': archs, 'files': files}
        (self.out / 'build.json').write_text(json.dumps(result, indent=2) + '\n')
        return result

    def main(self):
        self.stages = [s for s in self.args.stages.split(',') if s]
        if not self.stages or any(s not in STAGES for s in self.stages):
            raise SystemExit(f'--stages takes a list of {",".join(STAGES)}')
        if self.out.exists():
            raise SystemExit('output must be new')
        self.out.mkdir(parents=True)
        for s in STAGES:
            if s in self.stages:
                getattr(self, s.lower())()
        r = self.record()
        print(json.dumps({'pass': r['pass'], 'tests': r['tests']}, indent=1))
        return 0 if r['pass'] else 1


def main():
    p = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    p.add_argument('--output', type=Path, required=True)
    p.add_argument('--stages', default=','.join(DEFAULT_STAGES))
    p.add_argument('--jobs', type=int, default=6)
    p.add_argument('--userland', type=Path)
    p.add_argument('--va', type=Path, help='existing build-va.py output for E4 VA-API FFmpeg CLI')
    p.add_argument('--shim', type=Path)
    p.add_argument('--clips', type=Path, nargs='+', help='directories with FATE clips (containing SOURCES.txt)')
    return Build(p.parse_args()).main()


if __name__ == '__main__':
    raise SystemExit(main())
