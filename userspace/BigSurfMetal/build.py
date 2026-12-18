#!/usr/bin/env python3
"""Build BigSurf's headless Metal bundle and translator from pinned local sources; no device access."""
import argparse
import hashlib
import json
import os
from pathlib import Path
import plistlib
import re
import shutil
import subprocess

HERE = Path(__file__).resolve().parent
ROOT = HERE.parents[1]
VIDEO = ROOT / 'userspace/BigSurfVideo'
RUST = ROOT / 'build/bigsurfmetal-toolchain'
TARGET = 'x86_64-apple-darwin'
MIN_OS = '14.4'
LIBDRM_OPTIONS = ('-Dbuildtype=release', '-Dintel=disabled', '-Damdgpu=disabled', '-Dradeon=disabled',
                  '-Dnouveau=disabled', '-Dvmwgfx=disabled', '-Domap=disabled', '-Dexynos=disabled',
                  '-Dtegra=disabled', '-Detnaviv=disabled', '-Dcairo-tests=disabled', '-Dman-pages=disabled',
                  '-Dvalgrind=disabled', '-Dtests=false', '-Dinstall-test-programs=false')


def sha(path):
    return hashlib.sha256(Path(path).read_bytes()).hexdigest()


# The address-lowering cache key's salt (PLAN-rest R2): the plugin sources that shape a lowered module.
AL_SALT_SOURCES = ('nvmtl_addr_post.h', 'nvmtl_readonly_metadata.h', 'nvmtl_physical_bounds.h', 'nvmtl_independent_helpers.h')


def al_salt():
    h = hashlib.sha256()
    for name in AL_SALT_SOURCES:
        h.update(name.encode() + b'\0' + (HERE / 'plugin' / name).read_bytes())
    return h.hexdigest()


def tree_digest(tree):
    h = hashlib.sha256()
    for path in sorted(tree.rglob('*')):
        rel = path.relative_to(tree).as_posix().encode()
        if path.is_symlink(): h.update(b'l\0' + rel + b'\0' + os.readlink(path).encode() + b'\n')
        elif path.is_file(): h.update(b'f\0' + rel + b'\0' + (b'x' if os.access(path, os.X_OK) else b'-') + bytes.fromhex(sha(path)) + b'\n')
    return h.hexdigest()


VTDEC = 'libbsvdec_vt.dylib'
VTENC = 'libbsvenc_vt.dylib'
SYSTEM_LIBS = ('/usr/lib/', '/System/Library/')


def check_video(video, base, icd_sha):
    """The VideoToolbox decoder (#428, #435) of a tools/build-video.py build, checked against the userland the plugin is
    built from. NVMTLDevice.m nvmtl_vtdec_load hands the decoder the plugin's own ICD (nvmtl_icd_lib_path), so the video
    build must have been made against this very ICD (build-video.py V1 copies it into lib/ and records its hash), and the
    ICD must come from a --video-codecs userland: ANV offers no video queue otherwise. The plugin compiles against
    bsv_dec_vt.h (BSV_DECVT_API_VERSION), so the decoder must have been built from the same header. Returns the record."""
    record = json.loads((video / 'build.json').read_text())
    if record.get('pass') is not True or 'V3' not in record.get('stages', ()):
        raise SystemExit('video build must have passed with stage V3')
    for name in (VTDEC, 'bsv-vtlist'):
        if sha(video / 'bin' / name) != record.get('files', {}).get('bin/' + name):
            raise SystemExit(f'video build {name} differs from its build record')
    if not base.get('identity', {}).get('video_codecs'):
        raise SystemExit('the decoder runs on the plugin ICD: the userland must be a --video-codecs build')
    if record['files'].get('lib/libvulkan_intel.dylib') != icd_sha:
        raise SystemExit('video build was made against another ICD than this userland\'s')
    header = 'userspace/BigSurfVideo/vt/bsv_dec_vt.h'
    if record.get('inputs', {}).get(header) != sha(ROOT / header):
        raise SystemExit('video build was made from another bsv_dec_vt.h than the plugin')
    return record


def check_video_enc(video_enc):
    """The VideoToolbox encoder (#466, #773) of a tools/build-video.py stage E6 build. Unlike the Vulkan decoder, the
    encoder dlopens libva on demand and shares no ICD with the plugin, so its passing E6 build record, binary hashes
    and matching bsv_enc_vt.h interface header are checked."""
    record = json.loads((video_enc / 'build.json').read_text())
    if record.get('pass') is not True or 'E6' not in record.get('stages', ()):
        raise SystemExit('video encoder build must have passed with stage E6')
    for name in (VTENC, 'bsv-vtlist'):
        if sha(video_enc / 'bin' / name) != record.get('files', {}).get('bin/' + name):
            raise SystemExit(f'video encoder build {name} differs from its build record')
    header = 'userspace/BigSurfVideo/vt/bsv_enc_vt.h'
    if record.get('inputs', {}).get(header) != sha(ROOT / header):
        raise SystemExit('video encoder build was made from another bsv_enc_vt.h than the plugin')
    return record


def system_only(otool_l, name):
    """Refuses a binary that links anything outside the OS: the bundle carries no FFmpeg or dav1d (V2 links them in)."""
    deps = [line.split(' (')[0].strip() for line in otool_l.splitlines()[1:] if line.strip()]
    foreign = [d for d in deps if d != '@rpath/' + name and not d.startswith(SYSTEM_LIBS)]
    if foreign:
        raise SystemExit(f'{name} links {", ".join(foreign)}, which the kit does not carry')


def rpaths(otool_l):
    lines = otool_l.splitlines()
    return [lines[i + 2].split()[1] for i, l in enumerate(lines) if l.strip() == 'cmd LC_RPATH' and i + 2 < len(lines)]


def add_decoder(video, macos, output, run):
    decoder = macos / VTDEC
    shutil.copyfile(video / 'bin' / VTDEC, decoder)
    system_only(run(['xcrun', 'otool', '-L', decoder]), VTDEC)
    for r in rpaths(run(['xcrun', 'otool', '-l', decoder])):
        run(['xcrun', 'install_name_tool', '-delete_rpath', r, decoder])
    vtlist = output / 'bsv-vtlist'
    shutil.copyfile(video / 'bin/bsv-vtlist', vtlist)
    vtlist.chmod(0o755)
    system_only(run(['xcrun', 'otool', '-L', vtlist]), 'bsv-vtlist')
    return decoder, vtlist


def add_encoder(video_enc, macos, output, run):
    encoder = macos / VTENC
    shutil.copyfile(video_enc / 'bin' / VTENC, encoder)
    system_only(run(['xcrun', 'otool', '-L', encoder]), VTENC)
    for r in rpaths(run(['xcrun', 'otool', '-l', encoder])):
        run(['xcrun', 'install_name_tool', '-delete_rpath', r, encoder])
    vtlist = output / 'bsv-vtlist'
    shutil.copyfile(video_enc / 'bin/bsv-vtlist', vtlist)
    vtlist.chmod(0o755)
    system_only(run(['xcrun', 'otool', '-L', vtlist]), 'bsv-vtlist')
    return encoder, vtlist


def build(userland, output, video=None, video_enc=None):
    userland, output = userland.resolve(), output.resolve()
    video = video.resolve() if video else None
    video_enc = video_enc.resolve() if video_enc else None
    if output.exists() or output == HERE or output.is_relative_to(HERE) or output.is_relative_to(userland) \
            or (video and output.is_relative_to(video)) or (video_enc and output.is_relative_to(video_enc)):
        raise SystemExit('output must be new and outside source and userland')
    lock = json.loads((HERE / 'sources.json').read_text())
    for name, expected in lock['files'].items():
        if sha(HERE / name) != expected:
            raise SystemExit(f'vendored input changed: {name}')
    base = json.loads((userland / 'build.json').read_text())
    if base.get('pass') is not True:
        raise SystemExit('userland build must have passed')
    include = userland / 'src/mesa/include'
    icd = userland / 'stage/lib/libvulkan_intel.dylib'
    if sha(icd) != base['artifacts']['files']['lib/libvulkan_intel.dylib']['sha256']:
        raise SystemExit('userland ICD differs from its build record')
    if tree_digest(userland / 'src/libdrm') != base['patched']['libdrm']['tree_sha256']:
        raise SystemExit('userland libdrm source differs from its build record')
    if tree_digest(userland / 'src/mesa') != base['patched']['mesa']['tree_sha256']:
        raise SystemExit('userland mesa source differs from its build record')
    if not (include / 'vulkan/vulkan.h').is_file():
        raise SystemExit('userland build lacks Vulkan headers')
    video_record = check_video(video, base, sha(icd)) if video else None
    if video_enc is None and video_record and 'E6' in video_record.get('stages', ()):
        video_enc = video
    video_enc_record = check_video_enc(video_enc) if video_enc else None
    output.mkdir(parents=True)
    env = dict(os.environ, RUSTUP_HOME=str(RUST / 'rustup'), CARGO_HOME=str(RUST / 'cargo'),
               MACOSX_DEPLOYMENT_TARGET=MIN_OS, TMPDIR='/private/tmp', CARGO_PROFILE_RELEASE_STRIP='none',
               CARGO_PROFILE_RELEASE_BUILD_OVERRIDE_DEBUG='true')
    env['PATH'] = str(RUST / 'cargo/bin') + ':/usr/bin:/bin:/usr/sbin:/sbin'
    env['RUSTFLAGS'] = f'--remap-path-prefix={ROOT}=/src --remap-path-prefix={output}=/build'
    env.update(PATH=str(ROOT / 'build/xe-userland-venv/bin') + ':/opt/homebrew/opt/meson/bin:/opt/homebrew/opt/ninja/bin:/opt/homebrew/opt/pkgconf/bin:' + env['PATH'],
               ZERO_AR_DATE='1', LANG='C', LC_ALL='C')
    commands = []
    def run(argv, cwd=None, data=None):
        argv = [str(a) for a in argv]
        commands.append({'argv': argv, 'cwd': str(cwd) if cwd else None})
        p = subprocess.run(argv, cwd=cwd, env=env, capture_output=True, text=True, input=data)
        if p.returncode:
            raise RuntimeError(f'{argv[0]} failed ({p.returncode}): {p.stderr[-5000:]}')
        return p.stdout
    version = run([RUST / 'cargo/bin/rustc', '--version']).strip()
    cargo_version = run([RUST / 'cargo/bin/cargo', '--version']).strip()
    clang_version = run(['xcrun', 'clang', '--version']).splitlines()[0]
    rust_bin = RUST / 'rustup/toolchains/1.90.0-aarch64-apple-darwin/bin'
    tool_hashes = {n: sha(rust_bin / n) for n in ('rustc', 'cargo')}
    if not version.startswith('rustc 1.90.0 '):
        raise RuntimeError(f'expected Rust 1.90.0, found {version}')
    bundle = output / 'BigSurfMTLDriver.bundle/Contents'
    macos = bundle / 'MacOS'
    macos.mkdir(parents=True)
    (bundle / 'Info.plist').write_bytes(plistlib.dumps({'CFBundleIdentifier': 'org.bigsurf.BigSurfMTLDriver',
        'CFBundleExecutable': 'BigSurfMTLDriver', 'CFBundleName': 'BigSurfMTLDriver',
        'CFBundlePackageType': 'BNDL', 'CFBundleVersion': '1', 'NSPrincipalClass': 'BigSurfMTLDevice',
        'LSMinimumSystemVersion': MIN_OS}, sort_keys=True))
    plugin = macos / 'BigSurfMTLDriver'
    run(['xcrun', 'clang', '-target', f'x86_64-apple-macos{MIN_OS}', '-bundle', '-fobjc-arc', '-O2',
         '-Wno-protocol', '-Wno-incomplete-implementation', f'-ffile-prefix-map={ROOT}=/src',
         f'-DNVMTL_AL_SALT="{al_salt()}"',
         '-I', include, HERE / 'plugin/NVMTLDevice.m', '-o', plugin, '-framework', 'Foundation',
         '-framework', 'Metal', '-framework', 'IOSurface', '-framework', 'IOKit', '-framework', 'CoreFoundation'])
    # libbsvstub.dylib (#112 V0): the VideoToolbox stub decoder the plugin's Intel branch dlopens when switched on.
    stub = macos / 'libbsvstub.dylib'
    run(['xcrun', 'clang', '-target', f'x86_64-apple-macos{MIN_OS}', '-dynamiclib', '-O2', '-Wall', '-Wextra', '-Werror',
         f'-ffile-prefix-map={ROOT}=/src', '-install_name', '@rpath/libbsvstub.dylib', VIDEO / 'vt/bsv_stub.c', '-o', stub,
         '-framework', 'CoreFoundation', '-framework', 'CoreMedia', '-framework', 'CoreVideo', '-framework', 'VideoToolbox'])
    # bigsurf-shaderfill runs beside the plugin it dlopens (PLAN-precompile 3.2); the LaunchDaemon starts it.
    filler = macos / 'bigsurf-shaderfill'
    run(['xcrun', 'clang', '-target', f'x86_64-apple-macos{MIN_OS}', '-fobjc-arc', '-O2', '-Wall', '-Wextra', '-Werror',
         f'-ffile-prefix-map={ROOT}=/src', HERE / 'fill/shaderfill.m', '-o', filler, '-framework', 'Foundation',
         '-framework', 'Metal', '-framework', 'IOKit', '-framework', 'CoreFoundation'])
    drm_source = output / 'libdrm-source'
    shutil.copytree(userland / 'src/libdrm', drm_source, symlinks=True)
    shutil.copyfile(HERE / 'diagnostics/bs_drm_diag.h', drm_source / 'bs_drm_diag.h')
    shutil.copyfile(HERE / 'plugin/nvmtl_log_open.h', drm_source / 'nvmtl_log_open.h')
    for patch_name in ('9003-libdrm-bigsurf-accel.patch', '9004-libdrm-windowserver-diagnostic.patch', '9005-libdrm-denied-node-fallback.patch'):
        run(['/usr/bin/patch', '-p1', '-i', HERE / 'patches' / patch_name], cwd=drm_source)
    meson = output / 'meson'
    meson.mkdir()
    for n in ('cross-x86_64.ini', 'native.ini'):
        text = (userland / 'meson' / n).read_text()
        # The work directory the userland was built in, as its ini files name it: a clone or worktree at another path
        # than the userland's own checkout still finds and replaces it.
        found = re.search(r"(/[^\s,'\"=]*?/xe-userland\.work)", text)
        previous_work = found.group(1) if found else str(ROOT / 'build/xe-userland.work')
        (meson / n).write_text(text.replace(previous_work, str(output)))
    drm_build = output / 'libdrm-build'
    run(['meson', 'setup', drm_build, drm_source, '--cross-file', meson / 'cross-x86_64.ini',
         '--native-file', meson / 'native.ini', '--prefix=/opt/bigsurf-xe', '--libdir=lib', *LIBDRM_OPTIONS])
    run(['ninja', '-C', drm_build])
    run(['meson', 'install', '-C', drm_build, '--no-rebuild', '--quiet', '--destdir', output / 'root'])
    drm = macos / 'libdrm.2.dylib'
    shutil.copyfile(output / 'root/opt/bigsurf-xe/lib/libdrm.2.dylib', drm)
    run(['xcrun', 'install_name_tool', '-id', '@rpath/libdrm.2.dylib', drm])
    bundled_icd = macos / 'libvulkan_intel.dylib'
    shutil.copyfile(icd, bundled_icd)
    run(['xcrun', 'install_name_tool', '-add_rpath', '@loader_path', bundled_icd])
    # --video (#428, #435): the decoder beside the plugin (NVMTLDevice.m nvmtl_vtdec_load dlopens it there) and
    # bsv-vtlist beside the bundle for the Surface check (it creates the Metal device, so the plugin registers first).
    # FFmpeg and dav1d are linked in and the ICD is dlopened by the path the plugin passes, so nothing else comes along;
    # the decoder's @loader_path/../lib rpath (build-video.py's lib/) resolves to nothing in the bundle and is dropped.
    decoder, vtlist = add_decoder(video, macos, output, run) if video else (None, None)
    encoder, enc_vtlist = add_encoder(video_enc, macos, output, run) if video_enc else (None, None)
    if enc_vtlist:
        vtlist = enc_vtlist
    # #105 N6.3: the AIR->NIR frontend of the same userland build, beside the ICD (the plugin dlopens it there under a
    # nir route only), and the build id that ICD accepts (plugin/nvmtl_bsn_lib.h). A userland without one gives a kit
    # without one, which is still a valid kit (bigsurf_shader_compiler=nir then logs the missing library).
    frontend = None
    frontend_src = userland / 'stage/lib/libbigsurf_air2nir.dylib'
    if frontend_src.is_file():
        record = base['artifacts']['files'].get('lib/libbigsurf_air2nir.dylib', {})
        if sha(frontend_src) != record.get('sha256'):
            raise SystemExit('userland frontend library differs from its build record')
        build_id = base.get('bsn_build_id', '')
        if not re.fullmatch(r'[0-9a-f]{40}\+[0-9a-f]{16}', build_id):
            raise SystemExit('userland build record names no bsn_build_id for its frontend library')
        frontend = macos / 'libbigsurf_air2nir.dylib'
        shutil.copyfile(frontend_src, frontend)
        (bundle / 'Resources').mkdir(exist_ok=True)
        (bundle / 'Resources/libbigsurf_air2nir.build-id').write_text(build_id + '\n')
        shutil.copytree(HERE / 'fill/a32-records-v1', bundle / 'Resources/a32-records-v1')
    shutil.rmtree(drm_source); shutil.rmtree(drm_build); shutil.rmtree(output / 'root'); shutil.rmtree(meson)
    wrapper = HERE / 'vendor/nullmoth/translator/wrapper/Cargo.toml'
    target_dir = output / 'cargo-target'
    run([RUST / 'cargo/bin/cargo', 'rustc', '--locked', '--release', '--lib', '--manifest-path', wrapper,
         '--target', TARGET, '--target-dir', target_dir, '--',
         '-C', 'link-arg=-Wl,-install_name,@rpath/libnvmtl_translate.dylib'])
    translator = macos / 'libnvmtl_translate.dylib'
    shutil.copyfile(target_dir / TARGET / 'release/libnvmtl_translate.dylib', translator)
    shutil.rmtree(target_dir)
    backend_probe = output / 'backend-probe'
    run(['xcrun', 'clang', '-target', f'x86_64-apple-macos{MIN_OS}', '-O2', '-Wall', '-Wextra', '-Werror',
         HERE / 'tests/backend_probe.c', '-o', backend_probe])
    # drawbench drives the bundle's Vulkan draw path over the xe DRM shim (tests/drawbench.c; PLAN-drawpath section 4).
    drawbench = output / 'drawbench'
    run(['xcrun', 'clang', '-target', f'x86_64-apple-macos{MIN_OS}', '-O2', '-Wall', '-Wextra', '-Werror',
         HERE / 'tests/drawbench.c', '-o', drawbench, '-framework', 'CoreFoundation'])
    census = {}
    for binary in (plugin, filler, stub, translator, drm, bundled_icd, backend_probe, drawbench) + tuple(b for b in (frontend, decoder, encoder, vtlist) if b):
        census[binary.name] = {'sha256': sha(binary),
            'archs': run(['xcrun', 'lipo', '-archs', binary]).strip(),
            'dependencies': run(['xcrun', 'otool', '-L', binary]),
            'load_commands': run(['xcrun', 'otool', '-l', binary]),
            'undefined': run(['xcrun', 'nm', '-u', binary])}
        if census[binary.name]['archs'] != 'x86_64':
            raise RuntimeError(f'{binary.name} is not x86_64')
        if 'minos 14.4' not in census[binary.name]['load_commands']:
            raise RuntimeError(f'{binary.name} does not target macOS 14.4')
    inputs = {str(p.relative_to(HERE)): sha(p) for p in sorted((HERE / 'plugin').rglob('*')) if p.is_file()}
    inputs.update({'BigSurfVideo/' + str(p.relative_to(VIDEO)): sha(p) for p in sorted((VIDEO / 'vt').glob('bsv_*.[ch]'))})
    crumb = ROOT / 'kexts/BigSurfXe/glue/include/bsxe_tdr_crumb.h'   # #731: nvmtl_tdr_crumb.h includes it
    inputs[str(crumb.relative_to(ROOT))] = sha(crumb)
    inputs.update({'sources.json': sha(HERE / 'sources.json'), 'NOTICE': sha(HERE / 'NOTICE'),
                   'build.py': sha(HERE / 'build.py'), 'fill/shaderfill.m': sha(HERE / 'fill/shaderfill.m'), 'tests/backend_probe.c': sha(HERE / 'tests/backend_probe.c'), 'tests/drawbench.c': sha(HERE / 'tests/drawbench.c'), 'userland-build.json': sha(userland / 'build.json'),
                   '9003.patch': sha(HERE / 'patches/9003-libdrm-bigsurf-accel.patch'),
                   '9004.patch': sha(HERE / 'patches/9004-libdrm-windowserver-diagnostic.patch'),
                   '9005.patch': sha(HERE / 'patches/9005-libdrm-denied-node-fallback.patch'),
                   'bs_drm_diag.h': sha(HERE / 'diagnostics/bs_drm_diag.h'), 'bsn.h': sha(HERE.parent / 'SurfinAir/frontend/bsn.h'), 'vulkan.h': sha(include / 'vulkan/vulkan.h'), 'vulkan_core.h': sha(include / 'vulkan/vulkan_core.h')})
    result = {'schema': 1, 'pass': True, 'target': TARGET, 'macos_min': MIN_OS, 'al_salt': al_salt(), 'rust': version,
              'cargo': cargo_version, 'clang': clang_version, 'rust_tool_hashes': tool_hashes,
              'userland_icd_sha256': sha(icd), 'inputs': inputs, 'commands': commands, 'census': census,
              'rust_env': {k: env[k] for k in ('RUSTFLAGS', 'MACOSX_DEPLOYMENT_TARGET', 'CARGO_PROFILE_RELEASE_STRIP',
                                               'CARGO_PROFILE_RELEASE_BUILD_OVERRIDE_DEBUG')},
              'files': {str(p.relative_to(output)): sha(p) for p in sorted(output.rglob('*')) if p.is_file()}}
    if video:
        result['video'] = {'build_sha256': sha(video / 'build.json'), 'decoder_source_sha256': video_record['files']['bin/' + VTDEC],
                           'vtlist_source_sha256': video_record['files'].get('bin/bsv-vtlist'),
                           'icd_sha256': video_record['files']['lib/libvulkan_intel.dylib'],
                           'video_codecs': base['identity']['video_codecs'], 'stages': video_record['stages']}
    if video_enc:
        result['video_enc'] = {'build_sha256': sha(video_enc / 'build.json'),
                               'encoder_source_sha256': video_enc_record['files']['bin/' + VTENC],
                               'vtlist_source_sha256': video_enc_record['files'].get('bin/bsv-vtlist'),
                               'stages': video_enc_record['stages']}
    (output / 'build.json').write_text(json.dumps(result, indent=2) + '\n')
    return result


def main():
    p = argparse.ArgumentParser(description=__doc__)
    p.add_argument('--userland', type=Path, required=True)
    p.add_argument('--output', type=Path, required=True)
    p.add_argument('--video', type=Path, help='a tools/build-video.py build (stage V3, and optionally E6) against the same '
                   '--video-codecs userland: its libbsvdec_vt.dylib (and libbsvenc_vt.dylib when E6 is present) goes into the bundle')
    p.add_argument('--video-enc', type=Path, help='a tools/build-video.py stage E6 build: its libbsvenc_vt.dylib goes into '
                   'the bundle alongside libbsvdec_vt.dylib (bigsurf-metal-vtenc=N switches it on)')
    a = p.parse_args()
    build(a.userland, a.output, a.video, a.video_enc)

if __name__ == '__main__':
    main()
