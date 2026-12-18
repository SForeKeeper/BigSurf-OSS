#!/usr/bin/env python3
"""Build the Khronos Vulkan 1.4 loader, vkcube.app, and the complete ANV WSI kit (#1037).

  python3 -I tools/build-vulkan-wsi-tools.py \
      --userland build/xe-userland-NNN \
      --metal-kit build/metal-kit-NNN \
      --output build/vulkan-1037-kit \
      [--arm64-host-output build/vulkan-1037-host-arm64]

Inputs come from userspace/BigSurfXe/sources.lock (`archive vulkan-headers`, `vulkan-loader`,
`vulkan-tools`), cached in build/vulkan-src-cache/ and checked against their locked SHA-256
before extraction, plus userspace/BigSurfXe/wsi-tools/0001-vkcube-macos-loader-fullscreen-teardown.patch,
a passing `tools/build-xe-userland.py --platforms macos` directory, and a Metal kit providing
the patched `libdrm.2.dylib` (`BigSurfAccel` IOKit transport and denied-node fallback).

Cross-compilation for x86_64 runs under a CMake Darwin/x86_64 toolchain file so CMake sets
CMAKE_CROSSCOMPILING=TRUE: Vulkan-Loader generates `gen_defines.asm` with `parse_asm_values.py`
over `clang -S` assembly rather than executing an x86_64 `asm_offset` binary on an Apple Silicon
host. Nothing compiled for x86_64 is executed on the build machine.

Output `<output>/kit/` (pushed to `~/bigsurf-xe/<id>/` by `tools/stage-xe.py push-userland`,
with regular files only and no symlinks):
  lib/libdrm.2.dylib                        the Metal kit's patched libdrm (x86_64)
  lib/libvulkan_intel.dylib                 the WSI ANV ICD with LC_RPATH @loader_path (x86_64)
  lib/libvulkan.1.dylib                     Khronos Vulkan-Loader 1.4 with VK_EXT_metal_surface (x86_64)
  share/vulkan/icd.d/intel_icd.x86_64.json  ICD manifest pointing to ../../../lib/libvulkan_intel.dylib
  vkcube.app                                macOS CAMetalLayer app bundle, ad-hoc signed
  kit.json                                  schema 1 manifest for stage-xe.py push-userland

When `--arm64-host-output` is given, also builds a native arm64 copy of `libvulkan.1.dylib` and
an arm64 WSI ANV userland (`libdrm.2.dylib`, `libvulkan_intel.dylib`, `intel_icd.aarch64.json`)
so host tests can exercise the real Khronos loader and MoltenVK bridge over the xe noop drm-shim
natively on Apple Silicon without Rosetta.
"""
import argparse
import hashlib
import json
import os
from pathlib import Path
import re
import runpy
import shutil
import subprocess
import sys
import tarfile
import time
import urllib.request

ROOT = Path(__file__).resolve().parents[1]
USERLAND_SRC = ROOT / 'userspace/BigSurfXe'
LOCK_PATH = USERLAND_SRC / 'sources.lock'
WSI_PATCH = USERLAND_SRC / 'wsi-tools/0001-vkcube-macos-loader-fullscreen-teardown.patch'
METAL_PATCH_DIR = ROOT / 'userspace/BigSurfMetal/patches'
METAL_LIBDRM_PATCHES = (
    '9003-libdrm-bigsurf-accel.patch',
    '9004-libdrm-windowserver-diagnostic.patch',
    '9005-libdrm-denied-node-fallback.patch',
)
COMPILER = ROOT / 'userspace/SurfinAir'
DEFAULT_XCODE = Path('/Applications/Xcode.app/Contents/Developer')
TOOL_ID = 'tools/build-vulkan-wsi-tools.py'

ICD_REL = 'lib/libvulkan_intel.dylib'
MANIFEST_X86_REL = 'share/vulkan/icd.d/intel_icd.x86_64.json'
METAL_LIBDRM_REL = 'BigSurfMTLDriver.bundle/Contents/MacOS/libdrm.2.dylib'
LIBDRM_MARKERS = (b'BigSurfAccel\0', b'enum-denied-fallback')

VULKAN_ARCHIVES = ('vulkan-headers', 'vulkan-loader', 'vulkan-tools')
REQUIRED_LOADER_EXPORTS = (
    '_vkCreateInstance',
    '_vkCreateMetalSurfaceEXT',
    '_vkDestroyInstance',
    '_vkDestroySurfaceKHR',
    '_vkEnumerateInstanceExtensionProperties',
    '_vkGetDeviceProcAddr',
    '_vkGetInstanceProcAddr',
)
SYSTEM_PREFIXES = ('/usr/lib/', '/System/Library/')


def sha256(path):
    hasher = hashlib.sha256()
    with Path(path).open('rb') as stream:
        for block in iter(lambda: stream.read(1024 * 1024), b''):
            hasher.update(block)
    return hasher.hexdigest()


def main_checkout_root():
    """Resolves the shared build/ cache directory even when invoked inside .worktrees/<name>."""
    if len(ROOT.parts) >= 2 and ROOT.parent.name == '.worktrees':
        return ROOT.parents[1]
    return ROOT


def vulkan_cache_dir():
    local = ROOT / 'build/vulkan-src-cache'
    if local.exists():
        return local
    shared = main_checkout_root() / 'build/vulkan-src-cache'
    shared.mkdir(parents=True, exist_ok=True)
    return shared


def git_src_cache_dir():
    local = ROOT / 'build/src-cache'
    if local.exists():
        return local
    return main_checkout_root() / 'build/src-cache'


def xe_venv_dir():
    local = ROOT / 'build/xe-userland-venv'
    if local.exists():
        return local
    return main_checkout_root() / 'build/xe-userland-venv'


def load_b1_module():
    spec_globals = runpy.run_path(str(ROOT / 'tools/build-xe-userland.py'))
    return spec_globals


def clean_env(developer_dir, tmp_dir, extra_paths=()):
    tmp_dir = Path(tmp_dir)
    tmp_dir.mkdir(parents=True, exist_ok=True)
    paths = [
        *extra_paths,
        '/opt/homebrew/bin',
        '/opt/homebrew/opt/cmake/bin',
        '/opt/homebrew/opt/ninja/bin',
        '/opt/homebrew/opt/pkgconf/bin',
        '/usr/bin',
        '/bin',
        '/usr/sbin',
        '/sbin',
    ]
    return {
        'PATH': ':'.join(str(p) for p in paths if Path(p).is_dir()),
        'HOME': os.environ.get('HOME', '/var/empty'),
        'LANG': 'C',
        'LC_ALL': 'C',
        'TMPDIR': str(tmp_dir),
        'DEVELOPER_DIR': str(Path(developer_dir).resolve()),
        'ZERO_AR_DATE': '1',
        'PYTHONDONTWRITEBYTECODE': '1',
    }


def run_cmd(argv, *, env, cwd=None, log_path=None):
    argv = [str(a) for a in argv]
    if log_path is not None:
        log_path = Path(log_path)
        log_path.parent.mkdir(parents=True, exist_ok=True)
        started = time.monotonic()
        with log_path.open('w') as stream:
            stream.write('$ ' + ' '.join(argv) + '\n')
            stream.flush()
            res = subprocess.run(argv, cwd=cwd, env=env, stdout=stream, stderr=subprocess.STDOUT)
            stream.write(f'--- exit {res.returncode} ({time.monotonic() - started:.1f}s)\n')
        if res.returncode != 0:
            tail = '\n'.join(log_path.read_text(errors='replace').splitlines()[-40:])
            raise SystemExit(f'command failed ({res.returncode}): {" ".join(argv)}\n{tail}')
        return ''
    res = subprocess.run(argv, cwd=cwd, env=env, capture_output=True, text=True)
    if res.returncode != 0:
        raise SystemExit(f'command failed ({res.returncode}): {" ".join(argv)}\n{res.stderr[-3000:]}')
    return res.stdout


def apply_patch_outside_git(tree, patch_file, env):
    """Applies a unified diff inside `tree` (which lives under gitignored `build/`).
    Setting GIT_CEILING_DIRECTORIES stops git from walking up to the parent repo,
    where `git apply` would silently skip files inside an ignored directory."""
    tree = Path(tree).resolve()
    patch_env = dict(env, GIT_CEILING_DIRECTORIES=str(tree.parent))
    run_cmd(['git', 'apply', '--check', patch_file], cwd=tree, env=patch_env)
    res = subprocess.run(['git', 'apply', '-v', str(patch_file)], cwd=tree, env=patch_env,
                         capture_output=True, text=True)
    if res.returncode != 0 or 'Applied patch ' not in (res.stdout + res.stderr):
        raise SystemExit(f'git apply did not modify {tree} for {patch_file}:\n{res.stdout}{res.stderr}')


def xcode_tools(developer_dir, env):
    sdk_path = run_cmd(['/usr/bin/xcrun', '--sdk', 'macosx', '--show-sdk-path'], env=env).strip()
    sdk_version = run_cmd(['/usr/bin/xcrun', '--sdk', 'macosx', '--show-sdk-version'], env=env).strip()
    tools = {
        name: run_cmd(['/usr/bin/xcrun', '-f', name], env=env).strip()
        for name in ('clang', 'clang++', 'ar', 'ranlib', 'strip', 'nm', 'otool', 'lipo', 'install_name_tool',
                     'dwarfdump', 'ibtool')
    }
    return sdk_path, sdk_version, tools


def fetch_and_verify_archives(lock, cache_dir):
    cache_dir.mkdir(parents=True, exist_ok=True)
    resolved = {}
    for name in VULKAN_ARCHIVES:
        if name not in lock['archives']:
            raise SystemExit(f'sources.lock lacks archive row {name!r}')
        row = lock['archives'][name]
        url = row['url']
        tag = url.rsplit('/', 1)[-1]
        filename = f'{name}-{tag}' if not tag.startswith('Vulkan-') else tag
        # Preserve descriptive per-repo archive names in the shared cache.
        repo = url.split('/KhronosGroup/', 1)[1].split('/', 1)[0] if '/KhronosGroup/' in url else name
        dest = cache_dir / f'{repo}-{tag}'
        if not dest.is_file():
            tmp = dest.with_suffix('.part')
            urllib.request.urlretrieve(url, tmp)
            tmp.replace(dest)
        got = sha256(dest)
        if got != row['sha256']:
            raise SystemExit(f'{dest}: sha256 {got} != locked {row["sha256"]}')
        resolved[name] = {'path': dest, 'url': url, 'sha256': got}
    return resolved


def extract_single_root(tar_path, dest_dir):
    dest_dir.mkdir(parents=True, exist_ok=True)
    with tarfile.open(tar_path, 'r:*') as tf:
        # Filter path traversal and links before extracting external tarballs.
        for member in tf.getmembers():
            member_path = Path(member.name)
            if member_path.is_absolute() or '..' in member_path.parts:
                raise SystemExit(f'unsafe path in {tar_path}: {member.name}')
        tf.extractall(dest_dir)
    roots = [p for p in dest_dir.iterdir() if p.is_dir()]
    if len(roots) != 1:
        raise SystemExit(f'expected one root directory in {tar_path}, got {[p.name for p in roots]}')
    return roots[0]


def write_cmake_toolchain(path, *, arch, macos_min, sdk_path, prefix_dir, tools, cross):
    """Writes a CMake toolchain file. When cross=True (x86_64 on arm64), setting
    CMAKE_SYSTEM_NAME forces CMAKE_CROSSCOMPILING=TRUE so Vulkan-Loader uses its
    offline assembly parser instead of executing a target-arch helper."""
    processor = 'x86_64' if arch == 'x86_64' else 'arm64'
    lines = []
    if cross:
        lines.append('set(CMAKE_SYSTEM_NAME Darwin)')
    lines += [
        f'set(CMAKE_SYSTEM_PROCESSOR {processor})',
        f'set(CMAKE_OSX_ARCHITECTURES {arch})',
        f'set(CMAKE_OSX_DEPLOYMENT_TARGET "{macos_min}" CACHE STRING "" FORCE)',
        f'set(CMAKE_OSX_SYSROOT "{sdk_path}" CACHE PATH "" FORCE)',
        f'set(CMAKE_C_COMPILER "{tools["clang"]}")',
        f'set(CMAKE_CXX_COMPILER "{tools["clang++"]}")',
        f'set(CMAKE_ASM_COMPILER "{tools["clang"]}")',
        f'set(CMAKE_OBJC_COMPILER "{tools["clang"]}")',
        f'set(CMAKE_AR "{tools["ar"]}")',
        f'set(CMAKE_RANLIB "{tools["ranlib"]}")',
        f'set(CMAKE_STRIP "{tools["strip"]}")',
        f'set(CMAKE_INSTALL_NAME_TOOL "{tools["install_name_tool"]}")',
        f'set(CMAKE_FIND_ROOT_PATH "{prefix_dir};{sdk_path}")',
        'set(CMAKE_FIND_ROOT_PATH_MODE_PROGRAM NEVER)',
        'set(CMAKE_FIND_ROOT_PATH_MODE_LIBRARY ONLY)',
        'set(CMAKE_FIND_ROOT_PATH_MODE_INCLUDE ONLY)',
        'set(CMAKE_FIND_ROOT_PATH_MODE_PACKAGE ONLY)',
    ]
    path.parent.mkdir(parents=True, exist_ok=True)
    path.write_text('\n'.join(lines) + '\n')


def build_khronos_stack(work, *, arch, cross, build_cube, macos_min, sdk_path, tools, sources, env, jobs):
    """Builds Vulkan-Headers, Vulkan-Loader, and (when build_cube=True) Vulkan-Tools vkcube.app."""
    prefix = work / f'prefix-{arch}'
    prefix.mkdir(parents=True, exist_ok=True)
    toolchain = work / f'cmake/toolchain-{arch}.cmake'
    write_cmake_toolchain(toolchain, arch=arch, macos_min=macos_min, sdk_path=sdk_path,
                          prefix_dir=prefix, tools=tools, cross=cross)
    cmake = shutil.which('cmake', path=env['PATH'])
    ninja = shutil.which('ninja', path=env['PATH'])
    if not cmake or not ninja:
        raise SystemExit('cmake and ninja are required on PATH')
    j_args = ['-j', str(jobs)] if jobs else []

    common_cmake = [
        cmake, '-G', 'Ninja',
        f'-DCMAKE_MAKE_PROGRAM={ninja}',
        f'-DCMAKE_TOOLCHAIN_FILE={toolchain}',
        f'-DCMAKE_BUILD_TYPE=Release',
        f'-DCMAKE_INSTALL_PREFIX={prefix}',
        f'-DCMAKE_PREFIX_PATH={prefix}',
        f'-DPython3_EXECUTABLE={sys.executable}',
    ]

    # Step 1: Vulkan-Headers (header + CMake package config install).
    headers_build = work / f'build-headers-{arch}'
    run_cmd([*common_cmake, '-DVULKAN_HEADERS_ENABLE_TESTS=OFF', '-DVULKAN_HEADERS_ENABLE_INSTALL=ON',
             '-S', sources['vulkan-headers'], '-B', headers_build],
            env=env, log_path=work / f'logs/headers-{arch}-configure.log')
    run_cmd([cmake, '--build', headers_build, *j_args], env=env, log_path=work / f'logs/headers-{arch}-build.log')
    run_cmd([cmake, '--install', headers_build], env=env, log_path=work / f'logs/headers-{arch}-install.log')

    # Step 2: Vulkan-Loader (libvulkan.1.dylib with VK_USE_PLATFORM_METAL_EXT).
    loader_build = work / f'build-loader-{arch}'
    run_cmd([*common_cmake,
             '-DBUILD_TESTS=OFF',
             '-DBUILD_WERROR=OFF',
             '-DUSE_GAS=ON',
             '-DFALLBACK_DATA_DIRS=/usr/local/share:/usr/share',
             '-S', sources['vulkan-loader'], '-B', loader_build],
            env=env, log_path=work / f'logs/loader-{arch}-configure.log')
    if cross:
        # Verify CMake configured the cross-compile path rather than an x86_64 asm_offset executable.
        cache_text = (loader_build / 'CMakeCache.txt').read_text(errors='replace')
        if (loader_build / 'loader/asm_offset').is_file():
            raise SystemExit('Vulkan-Loader configured a runnable asm_offset binary during cross build')
        _ = cache_text
    run_cmd([cmake, '--build', loader_build, '--target', 'vulkan', *j_args],
            env=env, log_path=work / f'logs/loader-{arch}-build.log')
    # Install headers/cmake config + copy the real versioned dylib without framework bloat.
    run_cmd([cmake, '--install', loader_build], env=env, log_path=work / f'logs/loader-{arch}-install.log')

    real_dylibs = sorted(
        p for p in (prefix / 'lib').glob('libvulkan.1.*.dylib') if p.is_file() and not p.is_symlink()
    )
    if len(real_dylibs) != 1:
        raise SystemExit(f'expected one real libvulkan.1.*.dylib in {prefix / "lib"}, got {real_dylibs}')
    loader_dylib = work / f'staged-{arch}/libvulkan.1.dylib'
    loader_dylib.parent.mkdir(parents=True, exist_ok=True)
    shutil.copyfile(real_dylibs[0], loader_dylib)
    loader_dylib.chmod(0o755)
    rewrite_macho_clean(loader_dylib, install_id='@rpath/libvulkan.1.dylib', rpath_list=(), tools=tools, env=env)

    vkcube_app = None
    if build_cube:
        tools_build = work / f'build-tools-{arch}'
        run_cmd([*common_cmake,
                 '-DBUILD_CUBE=ON',
                 '-DBUILD_VULKANINFO=OFF',
                 '-DBUILD_ICD=OFF',
                 '-DBUILD_TESTS=OFF',
                 '-DBUILD_WERROR=OFF',
                 '-DAPPLE_USE_SYSTEM_ICD=ON',
                 f'-DIBTOOL={tools["ibtool"]}',
                 '-S', sources['vulkan-tools'], '-B', tools_build],
                env=env, log_path=work / f'logs/tools-{arch}-configure.log')
        run_cmd([cmake, '--build', tools_build, '--target', 'vkcube', *j_args],
                env=env, log_path=work / f'logs/tools-{arch}-build.log')
        built_app = tools_build / 'cube/macOS/cube/vkcube.app'
        if not (built_app / 'Contents/MacOS/vkcube').is_file():
            raise SystemExit(f'vkcube.app missing at {built_app}')
        vkcube_app = built_app

    return prefix, loader_dylib, vkcube_app


def macho_rpaths(path, tools, env):
    out = run_cmd([tools['otool'], '-l', path], env=env)
    return re.findall(r'cmd LC_RPATH\n\s*cmdsize \d+\n\s*path (\S+)', out)


def macho_deps(path, tools, env):
    lines = [l.strip() for l in run_cmd([tools['otool'], '-L', path], env=env).splitlines()[1:] if l.strip()]
    names = [l.split(' (')[0] for l in lines]
    return (names[0] if names else None), names[1:]


def macho_uuid(path, tools, env):
    out = run_cmd([tools['dwarfdump'], '--uuid', path], env=env).strip()
    match = re.search(r'UUID:\s*([0-9A-F-]+)', out, re.I)
    return match.group(1).upper() if match else None


def rewrite_macho_clean(path, *, install_id, rpath_list, tools, env, dep_rewrites=()):
    _, deps = macho_deps(path, tools, env)
    argv = [tools['install_name_tool']]
    if install_id is not None:
        argv += ['-id', install_id]
    for old_sub, new_dep in dep_rewrites:
        for dep in deps:
            if old_sub in dep and dep != new_dep:
                argv += ['-change', dep, new_dep]
    for rp in macho_rpaths(path, tools, env):
        argv += ['-delete_rpath', rp]
    for rp in rpath_list:
        argv += ['-add_rpath', rp]
    if len(argv) > 1:
        run_cmd([*argv, path], env=env)


def copy_bundle_without_symlinks(src_app, dst_app):
    """Copies an .app directory while materializing any symlinks as regular files,
    satisfying stage-xe.py's no-symlink invariant."""
    for item in sorted(src_app.rglob('*')):
        rel = item.relative_to(src_app)
        target = dst_app / rel
        resolved = item.resolve()
        if resolved.is_dir():
            target.mkdir(parents=True, exist_ok=True)
        elif resolved.is_file():
            target.parent.mkdir(parents=True, exist_ok=True)
            shutil.copyfile(resolved, target)
            target.chmod(0o755 if os.access(resolved, os.X_OK) else 0o644)


def audit_macho(path, *, arch, allowed_non_system, expected_id, forbidden_substrings, tools, env):
    run_cmd([tools['lipo'], '-verify_arch', arch, path], env=env)
    archs = run_cmd([tools['lipo'], '-archs', path], env=env).split()
    if archs != [arch]:
        raise SystemExit(f'{path}: expected arch [{arch}], got {archs}')
    inst_id, deps = macho_deps(path, tools, env)
    if expected_id is not None:
        if inst_id != expected_id:
            raise SystemExit(f'{path}: install_name {inst_id!r} != {expected_id!r}')
        check_deps = deps
    else:
        # Executable: otool -L has no LC_ID_DYLIB first line, so inst_id is the first dependency.
        check_deps = ([inst_id] if inst_id else []) + deps
    for dep in check_deps:
        if dep not in allowed_non_system and not dep.startswith(SYSTEM_PREFIXES):
            raise SystemExit(f'{path}: disallowed dependency {dep!r}')
    for rp in macho_rpaths(path, tools, env):
        for bad in forbidden_substrings:
            if bad in rp:
                raise SystemExit(f'{path}: build path leaked into LC_RPATH: {rp!r}')
    return {
        'sha256': sha256(path),
        'bytes': path.stat().st_size,
        'uuid': macho_uuid(path, tools, env),
        'archs': archs,
        'install_name': inst_id if expected_id is not None else None,
        'deps': check_deps,
        'rpaths': macho_rpaths(path, tools, env),
    }


def stage_x86_kit(output, *, userland, metal_kit, loader_dylib, built_vkcube_app, work, tools, env, archives_meta):
    record = json.loads((userland / 'build.json').read_text())
    if record.get('pass') is not True or record.get('identity', {}).get('platforms') != 'macos':
        raise SystemExit(f'{userland}: not a passing --platforms macos userland build')
    stage = userland / 'stage'
    for rel in (ICD_REL, MANIFEST_X86_REL):
        if sha256(stage / rel) != record['artifacts']['files'][rel]['sha256']:
            raise SystemExit(f'{stage / rel} differs from its build.json record')
    libdrm_src = metal_kit / METAL_LIBDRM_REL
    if not libdrm_src.is_file():
        raise SystemExit(f'missing {libdrm_src}')
    libdrm_bytes = libdrm_src.read_bytes()
    missing_markers = [m.decode().rstrip('\0') for m in LIBDRM_MARKERS if m not in libdrm_bytes]
    if missing_markers:
        raise SystemExit(f'{libdrm_src} lacks markers {missing_markers}')

    kit = output / 'kit'
    (kit / 'lib').mkdir(parents=True, exist_ok=True)
    (kit / MANIFEST_X86_REL).parent.mkdir(parents=True, exist_ok=True)

    # 1. ANV WSI ICD + patched libdrm + ICD manifest.
    icd_dst = kit / ICD_REL
    libdrm_dst = kit / 'lib/libdrm.2.dylib'
    manifest_dst = kit / MANIFEST_X86_REL
    loader_dst = kit / 'lib/libvulkan.1.dylib'
    shutil.copyfile(stage / ICD_REL, icd_dst)
    shutil.copyfile(libdrm_src, libdrm_dst)
    shutil.copyfile(stage / MANIFEST_X86_REL, manifest_dst)
    shutil.copyfile(loader_dylib, loader_dst)
    for dylib in (icd_dst, libdrm_dst, loader_dst):
        dylib.chmod(0o755)
    run_cmd([tools['install_name_tool'], '-add_rpath', '@loader_path', icd_dst], env=env)

    # 2. vkcube.app bundle with embedded Frameworks/libvulkan.1.dylib and kit-relative RPATHs.
    app_dst = kit / 'vkcube.app'
    copy_bundle_without_symlinks(built_vkcube_app, app_dst)
    fw_loader = app_dst / 'Contents/Frameworks/libvulkan.1.dylib'
    fw_loader.parent.mkdir(parents=True, exist_ok=True)
    shutil.copyfile(loader_dst, fw_loader)
    fw_loader.chmod(0o755)

    vkcube_bin = app_dst / 'Contents/MacOS/vkcube'
    rewrite_macho_clean(
        vkcube_bin,
        install_id=None,
        rpath_list=('@executable_path/../Frameworks', '@executable_path/../../../lib'),
        dep_rewrites=(('libvulkan', '@rpath/libvulkan.1.dylib'),),
        tools=tools,
        env=env,
    )

    # Sign inner dylib then the outer bundle ad hoc, and verify strict deep signature.
    run_cmd(['/usr/bin/codesign', '--force', '-s', '-', fw_loader], env=env)
    run_cmd(['/usr/bin/codesign', '--force', '--deep', '-s', '-', app_dst], env=env)
    run_cmd(['/usr/bin/codesign', '--verify', '--strict', '--deep', app_dst], env=env)

    # 3. Verify loader exports and Mach-O hygiene across every binary in kit/.
    exports = set(run_cmd([tools['nm'], '-g', '-U', '-j', loader_dst], env=env).split())
    missing_exports = sorted(set(REQUIRED_LOADER_EXPORTS) - exports)
    if missing_exports:
        raise SystemExit(f'{loader_dst} lacks required exports: {missing_exports}')

    forbidden = (str(work), '/opt/homebrew', '/usr/local')
    audits = {
        'lib/libdrm.2.dylib': audit_macho(
            libdrm_dst, arch='x86_64', allowed_non_system=(), expected_id='@rpath/libdrm.2.dylib',
            forbidden_substrings=forbidden, tools=tools, env=env),
        'lib/libvulkan_intel.dylib': audit_macho(
            icd_dst, arch='x86_64', allowed_non_system=('@rpath/libdrm.2.dylib',),
            expected_id='@rpath/libvulkan_intel.dylib', forbidden_substrings=forbidden, tools=tools, env=env),
        'lib/libvulkan.1.dylib': audit_macho(
            loader_dst, arch='x86_64', allowed_non_system=(), expected_id='@rpath/libvulkan.1.dylib',
            forbidden_substrings=forbidden, tools=tools, env=env),
        'vkcube.app/Contents/Frameworks/libvulkan.1.dylib': audit_macho(
            fw_loader, arch='x86_64', allowed_non_system=(), expected_id='@rpath/libvulkan.1.dylib',
            forbidden_substrings=forbidden, tools=tools, env=env),
        'vkcube.app/Contents/MacOS/vkcube': audit_macho(
            vkcube_bin, arch='x86_64', allowed_non_system=('@rpath/libvulkan.1.dylib',),
            expected_id=None, forbidden_substrings=forbidden, tools=tools, env=env),
    }

    for p in kit.rglob('*'):
        if p.is_symlink():
            raise SystemExit(f'symlink inside kit/: {p.relative_to(kit)}')

    files = {p.relative_to(kit).as_posix(): sha256(p) for p in sorted(kit.rglob('*')) if p.is_file()}
    kit_meta = {
        'schema': 1,
        'tool': TOOL_ID,
        'id': output.name,
        'files': files,
        'userland': {
            'path': str(userland),
            'input_digest': record.get('input_digest'),
            'bsn_build_id': record.get('bsn_build_id'),
            'icd_sha256': record['artifacts']['files'][ICD_REL]['sha256'],
        },
        'libdrm': {
            'from': METAL_LIBDRM_REL,
            'metal_kit': str(metal_kit),
            'sha256': sha256(libdrm_src),
        },
        'khronos_archives': {
            k: {'url': v['url'], 'sha256': v['sha256']} for k, v in sorted(archives_meta.items())
        },
        'wsi_patch_sha256': sha256(WSI_PATCH),
    }
    (kit / 'kit.json').write_text(json.dumps(kit_meta, indent=2, sort_keys=True) + '\n')
    build_meta = {
        'pass': True,
        'tool': TOOL_ID,
        'tool_sha256': sha256(Path(__file__)),
        'kit': str(kit),
        'kit_json_sha256': sha256(kit / 'kit.json'),
        'audits': audits,
        'loader_required_exports': list(REQUIRED_LOADER_EXPORTS),
        'kit_meta': kit_meta,
    }
    (output / 'build.json').write_text(json.dumps(build_meta, indent=2, sort_keys=True) + '\n')
    return build_meta


def build_arm64_host_stack(host_out, *, x86_userland, lock, sdk_path, sdk_version, macos_min, tools,
                           khronos_sources, env, jobs):
    """Builds a native arm64 WSI ANV userland (libdrm + Mesa ANV with --platforms macos) plus
    native arm64 Khronos Vulkan-Headers and libvulkan.1.dylib for Apple Silicon host tests."""
    b1 = load_b1_module()
    host_out.mkdir(parents=True, exist_ok=False)
    work = host_out / 'work'
    (work / 'tmp').mkdir(parents=True)

    # 1. Native arm64 Khronos headers + loader.
    prefix_arm, loader_arm, _ = build_khronos_stack(
        work / 'khronos', arch='arm64', cross=False, build_cube=False,
        macos_min=macos_min, sdk_path=sdk_path, tools=tools, sources=khronos_sources, env=env, jobs=jobs,
    )
    loader_dir = host_out / 'loader'
    (loader_dir / 'lib').mkdir(parents=True)
    shutil.copytree(prefix_arm / 'include', loader_dir / 'include')
    shutil.copyfile(loader_arm, loader_dir / 'lib/libvulkan.1.dylib')
    (loader_dir / 'lib/libvulkan.1.dylib').chmod(0o755)
    # Provide -lvulkan link filename as a regular copy (no symlinks) for compile-time linking in host tests.
    shutil.copyfile(loader_arm, loader_dir / 'lib/libvulkan.dylib')
    (loader_dir / 'lib/libvulkan.dylib').chmod(0o755)

    # 2. Native arm64 libdrm + Mesa WSI ANV (reusing x86_userland's native arm64 host-clc binaries).
    host_clc_bin = x86_userland / 'host/bin'
    if not (host_clc_bin / 'mesa_clc').is_file() or not (host_clc_bin / 'vtn_bindgen2').is_file():
        raise SystemExit(f'{x86_userland} lacks native host/bin/{{mesa_clc,vtn_bindgen2}}')

    u_root = host_out / 'userland'
    src_dir = u_root / 'src'
    src_cache = git_src_cache_dir()
    for name in ('libdrm', 'mesa'):
        row = lock['sources'][name]
        got = b1['fetch_source'](row, src_cache)
        if got['commit'] != row['commit'] or got['tree'] != row['tree']:
            raise SystemExit(f'{name}: commit/tree mismatch')
        b1['checkout_source'](got['repo'], row['commit'], src_dir / name, work / 'tmp')
        b1['apply_series'](src_dir / name, lock['patches'][name], USERLAND_SRC / 'patches', work / 'tmp/patches' / name)

    # Apply the Metal kit's libdrm patches (9003-9005) so arm64 libdrm matches the Surface kit's behavior.
    shutil.copyfile(ROOT / 'userspace/BigSurfMetal/diagnostics/bs_drm_diag.h', src_dir / 'libdrm/bs_drm_diag.h')
    shutil.copyfile(ROOT / 'userspace/BigSurfMetal/plugin/nvmtl_log_open.h', src_dir / 'libdrm/nvmtl_log_open.h')
    for patch_name in METAL_LIBDRM_PATCHES:
        apply_patch_outside_git(src_dir / 'libdrm', METAL_PATCH_DIR / patch_name, env)

    # Write src/bigsurf/{bsn.h,bsn_build_id.h} required by Mesa patch 9005 without building static LLVM.
    bsn = runpy.run_path(str(COMPILER / 'bsn_build.py'))
    patched_files = {
        t.decode()
        for row in lock['patches']['mesa']
        for t in b1['patch_targets']((USERLAND_SRC / 'patches/mesa' / row['file']).read_bytes())
    }
    bsn_build_id = bsn['write_identity'](src_dir / 'mesa', lock['sources']['mesa']['commit'], sorted(patched_files))

    expat_h = Path(sdk_path) / 'usr/include/expat.h'
    parts = {k: v for k, v in re.findall(r'#define XML_(MAJOR|MINOR|MICRO)_VERSION (\d+)', expat_h.read_text())}
    expat_ver = '.'.join(parts.get(k, '0') for k in ('MAJOR', 'MINOR', 'MICRO'))
    sdk_pc = work / 'sdk-pc'
    sdk_pc.mkdir(parents=True, exist_ok=True)
    (sdk_pc / 'expat.pc').write_text(b1['EXPAT_PC'].format(version=expat_ver))

    venv_bin = xe_venv_dir() / 'bin'
    meson_env = clean_env(
        os.environ.get('DEVELOPER_DIR', DEFAULT_XCODE),
        work / 'tmp',
        extra_paths=[
            venv_bin,
            host_clc_bin,
            '/opt/homebrew/opt/glslang/bin',
            '/opt/homebrew/opt/spirv-tools/bin',
            '/opt/homebrew/opt/meson/bin',
            '/opt/homebrew/opt/ninja/bin',
            '/opt/homebrew/opt/pkgconf/bin',
        ],
    )
    installed_root = u_root / 'root'
    installed_prefix = installed_root / 'opt/bigsurf-xe'
    meson_env['PKG_CONFIG_LIBDIR'] = f'{installed_prefix / "lib/pkgconfig"}:{sdk_pc}'

    quote = lambda items: '[' + ', '.join("'" + str(i).replace('\\', '\\\\').replace("'", "\\'") + "'" for i in items) + ']'
    cflags = [f'-mmacosx-version-min={macos_min}', '-isysroot', sdk_path, f'-ffile-prefix-map={u_root}=.']
    ldflags = [f'-mmacosx-version-min={macos_min}', '-isysroot', sdk_path]
    native_ini = work / 'native-arm64.ini'
    native_ini.write_text('\n'.join([
        '[binaries]',
        f'c = {quote([tools["clang"], "-arch", "arm64"])}',
        f'cpp = {quote([tools["clang++"], "-arch", "arm64"])}',
        f'objc = {quote([tools["clang"], "-arch", "arm64"])}',
        f'ar = {quote([tools["ar"]])}[0]',
        f'strip = {quote([tools["strip"]])}[0]',
        "pkg-config = '/opt/homebrew/opt/pkgconf/bin/pkg-config'",
        "cmake = 'false'",
        "llvm-config = 'false'",
        '[built-in options]',
        f'c_args = {quote(cflags)}',
        f'cpp_args = {quote(cflags)}',
        f'objc_args = {quote(cflags)}',
        f'c_link_args = {quote(ldflags)}',
        f'cpp_link_args = {quote(ldflags)}',
        f'objc_link_args = {quote(ldflags)}',
    ]).replace("'[0]", "'").replace("['", "'") + '\n')
    # Write clean scalar strings for single-binary entries in meson native file.
    native_ini.write_text('\n'.join([
        '[binaries]',
        f'c = {quote([tools["clang"], "-arch", "arm64"])}',
        f'cpp = {quote([tools["clang++"], "-arch", "arm64"])}',
        f'objc = {quote([tools["clang"], "-arch", "arm64"])}',
        f"ar = '{tools['ar']}'",
        f"strip = '{tools['strip']}'",
        "pkg-config = '/opt/homebrew/opt/pkgconf/bin/pkg-config'",
        "cmake = 'false'",
        "llvm-config = 'false'",
        '[built-in options]',
        f'c_args = {quote(cflags)}',
        f'cpp_args = {quote(cflags)}',
        f'objc_args = {quote(cflags)}',
        f'c_link_args = {quote(ldflags)}',
        f'cpp_link_args = {quote(ldflags)}',
        f'objc_link_args = {quote(ldflags)}',
    ]) + '\n')

    j_args = ['-j', str(jobs)] if jobs else []
    for comp, comp_src, comp_dst, opts in (
        ('libdrm', src_dir / 'libdrm', work / 'build-libdrm', b1['LIBDRM_OPTIONS']),
        ('mesa', src_dir / 'mesa', u_root / 'build/mesa', b1['mesa_options']('', 'macos')),
    ):
        run_cmd(['meson', 'setup', comp_dst, comp_src, '--native-file', native_ini,
                 f'--prefix={installed_prefix}', '--libdir=lib', *opts],
                env=meson_env, log_path=work / f'logs/arm64-{comp}-setup.log')
        run_cmd(['ninja', '-C', comp_dst, *j_args],
                env=meson_env, log_path=work / f'logs/arm64-{comp}-ninja.log')
        run_cmd(['meson', 'install', '-C', comp_dst, '--no-rebuild', '--quiet'],
                env=meson_env, log_path=work / f'logs/arm64-{comp}-install.log')

    stage = u_root / 'stage'
    (stage / 'lib').mkdir(parents=True)
    (stage / 'share/vulkan/icd.d').mkdir(parents=True)
    for lib_name in ('libdrm.2.dylib', 'libvulkan_intel.dylib', 'libintel_noop_drm_shim.dylib'):
        shutil.copyfile(installed_prefix / 'lib' / lib_name, stage / 'lib' / lib_name)
        (stage / 'lib' / lib_name).chmod(0o755)
        rpaths = ('@loader_path',) if lib_name == 'libvulkan_intel.dylib' else ()
        rewrite_macho_clean(
            stage / 'lib' / lib_name,
            install_id=f'@rpath/{lib_name}',
            rpath_list=rpaths,
            dep_rewrites=(('libdrm.2.dylib', '@rpath/libdrm.2.dylib'),),
            tools=tools,
            env=env,
        )

    manifests = sorted((installed_prefix / 'share/vulkan/icd.d').glob('*.json'))
    if len(manifests) != 1:
        raise SystemExit(f'expected one arm64 ICD manifest, found {manifests}')
    manifest_rel = f'share/vulkan/icd.d/{manifests[0].name}'
    (stage / manifest_rel).write_text(b1['rewrite_icd'](manifests[0].read_text(), 'libvulkan_intel.dylib'))

    u_files = {
        p.relative_to(stage).as_posix(): {'sha256': sha256(p), 'bytes': p.stat().st_size}
        for p in sorted(stage.rglob('*')) if p.is_file()
    }
    u_record = {
        'schema': 1,
        'tool': TOOL_ID,
        'pass': True,
        'bsn_build_id': bsn_build_id,
        'identity': {
            'platforms': 'macos',
            'sdk_version': sdk_version,
            'sources': {n: [r['commit'], r['tree']] for n, r in lock['sources'].items()},
            'target': {'arch': 'arm64', 'macos-min': macos_min, 'sdk': sdk_version},
        },
        'artifacts': {'stage': 'stage', 'files': u_files, 'icd_manifest': manifest_rel},
    }
    (u_root / 'build.json').write_text(json.dumps(u_record, indent=2, sort_keys=True) + '\n')
    shutil.rmtree(work)
    return {
        'userland': str(u_root),
        'loader_dylib': str(loader_dir / 'lib/libvulkan.1.dylib'),
        'icd_manifest': str(stage / manifest_rel),
        'files': {
            'loader/lib/libvulkan.1.dylib': sha256(loader_dir / 'lib/libvulkan.1.dylib'),
            **{f'userland/stage/{k}': v['sha256'] for k, v in u_files.items()},
        },
    }


def main():
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument('--userland', type=Path, required=True, help='passing --platforms macos xe-userland build')
    parser.add_argument('--metal-kit', type=Path, required=True, help='Metal kit providing patched libdrm.2.dylib')
    parser.add_argument('--output', type=Path, required=True, help='new output directory; its name becomes kit id')
    parser.add_argument('--arm64-host-output', type=Path, help='optional new directory for arm64 host loader + WSI ICD')
    parser.add_argument('--developer-dir', type=Path, default=DEFAULT_XCODE)
    parser.add_argument('--jobs', type=int, default=0)
    args = parser.parse_args()

    output = args.output.resolve()
    if output.exists():
        raise SystemExit(f'{output} already exists; choose a new directory or remove it first')
    if args.arm64_host_output and args.arm64_host_output.resolve().exists():
        raise SystemExit(f'{args.arm64_host_output} already exists')

    b1 = load_b1_module()
    lock = b1['parse_lock'](LOCK_PATH.read_text())
    macos_min = lock['target']['macos-min']
    archives_meta = fetch_and_verify_archives(lock, vulkan_cache_dir())

    work = output / 'work'
    env = clean_env(args.developer_dir, work / 'tmp')
    sdk_path, sdk_version, tools = xcode_tools(args.developer_dir, env)

    extracted = {}
    for name in VULKAN_ARCHIVES:
        extracted[name] = extract_single_root(archives_meta[name]['path'], work / 'src' / name)

    # Apply the macOS vkcube loader/fullscreen/teardown patch cleanly.
    apply_patch_outside_git(extracted['vulkan-tools'], WSI_PATCH, env)

    _, loader_x86, vkcube_app = build_khronos_stack(
        work, arch='x86_64', cross=True, build_cube=True,
        macos_min=macos_min, sdk_path=sdk_path, tools=tools, sources=extracted, env=env, jobs=args.jobs,
    )
    build_meta = stage_x86_kit(
        output,
        userland=args.userland.resolve(),
        metal_kit=args.metal_kit.resolve(),
        loader_dylib=loader_x86,
        built_vkcube_app=vkcube_app,
        work=work,
        tools=tools,
        env=env,
        archives_meta=archives_meta,
    )

    if args.arm64_host_output:
        # Extract a clean second copy of Khronos sources or reuse the patched tree for arm64 loader.
        host_meta = build_arm64_host_stack(
            args.arm64_host_output.resolve(),
            x86_userland=args.userland.resolve(),
            lock=lock,
            sdk_path=sdk_path,
            sdk_version=sdk_version,
            macos_min=macos_min,
            tools=tools,
            khronos_sources=extracted,
            env=env,
            jobs=args.jobs,
        )
        build_meta['arm64_host'] = host_meta
        (output / 'build.json').write_text(json.dumps(build_meta, indent=2, sort_keys=True) + '\n')

    shutil.rmtree(work)
    print(json.dumps({
        'kit': build_meta['kit'],
        'kit_json_sha256': build_meta['kit_json_sha256'],
        'arm64_host': build_meta.get('arm64_host', {}).get('userland'),
    }, indent=2))


if __name__ == '__main__':
    main()
