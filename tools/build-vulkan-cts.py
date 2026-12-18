#!/usr/bin/env python3
"""Host build tool for #481: builds upstream Khronos deqp-vk (VK-GL-CTS 1.4.7.1) and Metal-route kit.

Fetches `VK-GL-CTS` and its pinned SPIR-V/glslang/Amber/jsoncpp/libpng dependencies from `tests/sources.lock`
into `build/src-cache/` (or `build/local-src-cache/` when `build/src-cache` is a read-only worktree symlink),
verifies every commit, git tree, archive SHA-256, and patch SHA-256, builds `deqp-vk` (`x86_64-apple-macos14.4`,
`-DDEQP_TARGET=osx`), translates `cts_metal.metal` through `libnvmtl_translate.dylib` (`.spv`) and
`libbigsurf_air2nir.dylib` (`.bsn`), compiles `bsxe-metal-route`, filters `caselist.txt` by `skips-xnu.txt` into
`active-caselist.txt` (verified against `deqp-vk --deqp-runmode=stdout-caselist`), and stages both unsandboxed
binaries (`kit/bin/{deqp-vk,bsxe-metal-route}`) and the App Sandbox bundle `BigSurfVkCtsProbe.app`.
"""

import argparse
import fnmatch
import hashlib
import json
import os
import platform
import plistlib
import re
import runpy
import shutil
import subprocess
import sys
import tarfile
import time
import urllib.request
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]
LOCK_PATH = ROOT / 'tests/sources.lock'
XE_LOCK_PATH = ROOT / 'userspace/BigSurfXe/sources.lock'
SUITE_DIR = ROOT / 'tests/vulkan-cts'
SHADERS_DIR = SUITE_DIR / 'shaders'
PATCH_ROOT = SUITE_DIR / 'patches'
FRONTEND_DIR = ROOT / 'userspace/SurfinAir/frontend'
METAL_PLUGIN_DIR = ROOT / 'userspace/BigSurfMetal/plugin'
XCODE_CLT = Path('/Library/Developer/CommandLineTools')

APP_NAME = 'BigSurfVkCtsProbe.app'
BUNDLE_ID = 'org.bigsurf.BigSurfXeProbe'
EXCEPTION_KEY = 'com.apple.security.temporary-exception.iokit-user-client-class'
USER_CLIENT_CLASS = 'IOAccelBigSurfXeDRMClient'
WANT_ENTITLEMENTS = {
    'com.apple.security.app-sandbox': True,
    EXCEPTION_KEY: [USER_CLIENT_CLASS],
}
LIBDRM_ACCEL_MARKERS = (b'BigSurfAccel\0', b'enum-denied-fallback')
HEX40 = re.compile(r'^[0-9a-f]{40}$')
HEX64 = re.compile(r'^[0-9a-f]{64}$')

CTS_EXT_REPOS = (
    ('spirv-headers', 'cts-spirv-headers'),
    ('spirv-tools', 'cts-spirv-tools'),
    ('glslang', 'cts-glslang'),
    ('amber', 'cts-amber'),
    ('jsoncpp', 'cts-jsoncpp'),
)

PROBE_WRAPPER_C = r'''/*
 * BigSurfXeProbe wrapper for BigSurfVkCtsProbe.app (#481 App Sandbox execution).
 *
 *   BigSurfXeProbe deqp [ARGS...]     exec Contents/MacOS/deqp-vk against Contents/Resources/active-caselist.txt,
 *                                     writing QPA output into $HOME/tmp/deqp.qpa inside the sandbox container.
 *   BigSurfXeProbe vk-cts [ARGS...]   exec Contents/MacOS/bsxe-metal-route against Contents/Resources/shaders.
 *   BigSurfXeProbe whoami             emit sandbox header and exit 0.
 */
#include <errno.h>
#include <limits.h>
#include <mach-o/dyld.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

extern char **environ;
int sandbox_check(pid_t pid, const char *operation, int type, ...);

static void json_str(const char *s)
{
    fputc('"', stderr);
    for (; s && *s; s++) {
        unsigned char c = (unsigned char)*s;
        if (c == '"' || c == '\\')
            fprintf(stderr, "\\%c", c);
        else if (c < 0x20u)
            fprintf(stderr, "\\u%04x", c);
        else
            fputc(c, stderr);
    }
    fputc('"', stderr);
}

static void drop_dyld(void)
{
    char names[32][128];
    unsigned n = 0;
    for (char **e = environ; *e && n < 32; e++) {
        const char *eq = strchr(*e, '=');
        size_t len = eq ? (size_t)(eq - *e) : strlen(*e);
        if (strncmp(*e, "DYLD_", 5) == 0 && len < sizeof(names[0])) {
            memcpy(names[n], *e, len);
            names[n++][len] = '\0';
        }
    }
    for (unsigned i = 0; i < n; i++)
        unsetenv(names[i]);
}

int main(int argc, char **argv)
{
    if (argc < 2 || argc > 56) {
        fprintf(stderr, "usage: BigSurfXeProbe deqp|vk-cts|whoami [ARGS...]\n");
        return 2;
    }
    const char *verb = argv[1];
    if (strcmp(verb, "deqp") != 0 && strcmp(verb, "vk-cts") != 0 && strcmp(verb, "whoami") != 0) {
        fprintf(stderr, "BigSurfXeProbe: unsupported verb %s\n", verb);
        return 2;
    }

    char raw[PATH_MAX], self[PATH_MAX];
    uint32_t sz = sizeof(raw);
    if (_NSGetExecutablePath(raw, &sz) != 0 || !realpath(raw, self))
        return 8;
    char *slash = strrchr(self, '/');
    if (!slash)
        return 8;
    *slash = '\0';

    const char *home = getenv("HOME");
    int sb = sandbox_check(getpid(), NULL, 0) != 0;
    fprintf(stderr, "bsxe-probe: {\"probe\":\"BigSurfXeProbe\",\"tool\":");
    json_str(verb);
    fprintf(stderr, ",\"sandboxed\":%s,\"home\":", sb ? "true" : "false");
    json_str(home);
    fprintf(stderr, ",\"pid\":%d}\n", (int)getpid());
    fflush(stderr);
    if (!sb)
        return 7;
    if (strcmp(verb, "whoami") == 0)
        return 0;

    drop_dyld();
    unsetenv("INTEL_DEBUG");
    setenv("MESA_SHADER_CACHE_DISABLE", "true", 1);

    char icd[PATH_MAX], vk_lib[PATH_MAX];
    snprintf(icd, sizeof(icd), "%s/../Resources/intel_icd.x86_64.json", self);
    snprintf(vk_lib, sizeof(vk_lib), "%s/../Frameworks/libvulkan.1.dylib", self);
    setenv("VK_DRIVER_FILES", icd, 1);
    setenv("VK_ICD_FILENAMES", icd, 1);

    if (strcmp(verb, "deqp") == 0) {
        if (!home || !home[0])
            return 8;
        char tmp_dir[PATH_MAX];
        snprintf(tmp_dir, sizeof(tmp_dir), "%s/tmp", home);
        (void)mkdir(tmp_dir, 0700);
        if (chdir(tmp_dir) != 0)
            return 8;
        setenv("TMPDIR", tmp_dir, 1);

        char exe[PATH_MAX], arg_lib[PATH_MAX], arg_arch[PATH_MAX], arg_cases[PATH_MAX], arg_log[PATH_MAX];
        snprintf(exe, sizeof(exe), "%s/deqp-vk", self);
        snprintf(arg_lib, sizeof(arg_lib), "--deqp-vk-library-path=%s", vk_lib);
        snprintf(arg_arch, sizeof(arg_arch), "--deqp-archive-dir=%s/../Resources", self);
        snprintf(arg_cases, sizeof(arg_cases), "--deqp-caselist-file=%s/../Resources/active-caselist.txt", self);
        snprintf(arg_log, sizeof(arg_log), "--deqp-log-filename=%s/deqp.qpa", tmp_dir);

        char *exec_argv[64];
        int k = 0;
        exec_argv[k++] = exe;
        exec_argv[k++] = arg_lib;
        exec_argv[k++] = arg_arch;
        exec_argv[k++] = arg_cases;
        exec_argv[k++] = arg_log;
        exec_argv[k++] = "--deqp-shadercache=disable";
        exec_argv[k++] = "--deqp-log-images=disable";
        exec_argv[k++] = "--deqp-log-shader-sources=disable";
        for (int i = 2; i < argc; i++)
            exec_argv[k++] = argv[i];
        exec_argv[k] = NULL;
        execv(exe, exec_argv);
        fprintf(stderr, "BigSurfXeProbe: execv(%s) failed: %s\n", exe, strerror(errno));
        return 8;
    }

    char exe[PATH_MAX], shaders[PATH_MAX];
    snprintf(exe, sizeof(exe), "%s/bsxe-metal-route", self);
    snprintf(shaders, sizeof(shaders), "%s/../Resources/shaders", self);
    setenv("BSXE_VK_LIB", vk_lib, 1);
    setenv("BSXE_VK_CTS_SHADERS", shaders, 1);

    char *exec_argv[64];
    int k = 0;
    exec_argv[k++] = exe;
    for (int i = 2; i < argc; i++)
        exec_argv[k++] = argv[i];
    exec_argv[k] = NULL;
    execv(exe, exec_argv);
    fprintf(stderr, "BigSurfXeProbe: execv(%s) failed: %s\n", exe, strerror(errno));
    return 8;
}
'''


def sha256_file(path: Path) -> str:
    h = hashlib.sha256()
    with Path(path).open('rb') as f:
        for chunk in iter(lambda: f.read(1024 * 1024), b''):
            h.update(chunk)
    return h.hexdigest()


def parse_lock(path: Path) -> dict:
    sources, archives, patches, target = {}, {}, {}, {}
    for lineno, raw in enumerate(path.read_text().splitlines(), 1):
        line = raw.split('#', 1)[0].strip()
        if not line:
            continue
        parts = line.split()
        kind = parts[0]
        if kind == 'source' and len(parts) == 5:
            _, name, url, commit, tree = parts
            if not (HEX40.match(commit) and HEX40.match(tree)):
                raise ValueError(f'{path}:{lineno}: invalid commit/tree')
            sources[name] = {'url': url, 'commit': commit, 'tree': tree}
        elif kind == 'archive' and len(parts) == 5:
            _, name, url, filename, digest = parts
            if not HEX64.match(digest):
                raise ValueError(f'{path}:{lineno}: invalid archive sha256')
            archives[name] = {'url': url, 'filename': filename, 'sha256': digest}
        elif kind == 'patch' and len(parts) == 4:
            _, comp, pfile, digest = parts
            if not HEX64.match(digest):
                raise ValueError(f'{path}:{lineno}: invalid patch sha256')
            patches.setdefault(comp, []).append((pfile, digest))
        elif kind == 'target' and len(parts) == 3:
            target[parts[1]] = parts[2]
    return {'sources': sources, 'archives': archives, 'patches': patches, 'target': target}


def candidate_build_roots() -> list[Path]:
    roots = [ROOT / 'build']
    sc = ROOT / 'build/src-cache'
    if sc.is_symlink():
        shared = sc.resolve().parent
        if shared not in roots:
            roots.append(shared)
    if len(ROOT.parts) >= 2 and ROOT.parent.name == '.worktrees':
        main_b = ROOT.parents[1] / 'build'
        if main_b not in roots:
            roots.append(main_b)
    return [r for r in roots if r.is_dir()]


_git_cache = runpy.run_path(str(ROOT / 'tools/suite-git-cache.py'))
git_env = _git_cache['git_env']


def resolve_git_cache(name: str, spec: dict, tmp_dir: Path, offline: bool = False) -> Path:
    return _git_cache['resolve_git_cache'](
        ROOT, name, spec, tmp_dir, offline, extra_caches=(r / 'vulkan-src-cache' for r in candidate_build_roots()),
    )


def resolve_archive_cache(name: str, spec: dict, offline: bool = False) -> Path:
    shared_cache = ROOT / 'build/src-cache'
    write_cache = (ROOT / 'build/local-src-cache') if shared_cache.is_symlink() else shared_cache
    for cdir in (shared_cache, write_cache):
        cand = cdir / spec['filename']
        if cand.is_file():
            got = sha256_file(cand)
            if got != spec['sha256']:
                raise SystemExit(f'{name}: archive sha256 {got} != {spec["sha256"]}')
            return cand.resolve()
    if offline:
        raise SystemExit(f'{name} ({spec["filename"]}) missing from cache and --offline is set')
    write_cache.mkdir(parents=True, exist_ok=True)
    dst = (write_cache / spec['filename']).resolve()
    with urllib.request.urlopen(spec['url'], timeout=120) as resp:
        data = resp.read()
    got = hashlib.sha256(data).hexdigest()
    if got != spec['sha256']:
        raise SystemExit(f'{name}: downloaded sha256 {got} != {spec["sha256"]}')
    dst.write_bytes(data)
    return dst


def git_extract(repo: Path, commit: str, dest: Path, env: dict):
    dest.mkdir(parents=True, exist_ok=True)
    p = subprocess.Popen(['git', '--git-dir', str(repo), 'archive', commit], env=env, stdout=subprocess.PIPE)
    subprocess.run(['/usr/bin/tar', '-xf', '-', '-C', str(dest)], stdin=p.stdout, env=env, check=True)
    if p.wait() != 0:
        raise SystemExit(f'git archive {commit} failed in {repo}')


def latest_userland() -> Path:
    numbered, other = [], []
    for broot in candidate_build_roots():
        for p in broot.glob('xe-userland-*'):
            bjson = p / 'build.json'
            if not bjson.is_file() or not (p / 'stage/lib/libvulkan_intel.dylib').is_file():
                continue
            try:
                if json.loads(bjson.read_text()).get('pass') is True:
                    if re.fullmatch(r'xe-userland-\d{3}', p.name):
                        numbered.append(p)
                    else:
                        other.append(p)
            except (OSError, ValueError):
                continue
    found = numbered or other
    if not found:
        raise SystemExit('no passing build/xe-userland-* found; pass --userland')
    with_hdrs = [p for p in found if (p / 'src/mesa/include/vulkan/vulkan.h').is_file()]
    pool = with_hdrs or found
    return max(pool, key=lambda p: p.name if numbered else p.stat().st_mtime).resolve()


def resolve_metal_bundle(given: str | None) -> tuple[Path, Path]:
    if given:
        cands = [Path(given).resolve()]
    else:
        numbered = [p for broot in candidate_build_roots() for p in sorted(broot.glob('bigsurfmetal-[0-9][0-9][0-9]'), reverse=True)]
        other = [p for broot in candidate_build_roots() for pat in ('bigsurfmetal-*', 'metal-kit-*') for p in sorted(broot.glob(pat), reverse=True)]
        cands = numbered + [p for p in other if p not in numbered]
    for cand in cands:
        for sub in (
            cand / 'BigSurfMTLDriver.bundle/Contents/MacOS',
            cand / 'kit/BigSurfMetalProbe.app/Contents/Frameworks/BigSurfMTLDriver.bundle/Contents/MacOS',
        ):
            req = ('BigSurfMTLDriver', 'libnvmtl_translate.dylib', 'libbigsurf_air2nir.dylib')
            if all((sub / n).is_file() for n in req):
                return cand, sub
    raise SystemExit('no BigSurfMetal kit with BigSurfMTLDriver + translator + air2nir found; pass --metal-kit')


def resolve_metal_libdrm(metal_root: Path, bundle_macos: Path, userland: Path) -> Path:
    for cand in (
        bundle_macos / 'libdrm.2.dylib',
        metal_root / 'kit/lib/libdrm.2.dylib',
        metal_root / 'lib/libdrm.2.dylib',
    ):
        if cand.is_file() and all(m in cand.read_bytes() for m in LIBDRM_ACCEL_MARKERS):
            return cand.resolve()
    for broot in candidate_build_roots():
        for p in sorted(broot.glob('bigsurfmetal-*'), key=lambda x: x.stat().st_mtime, reverse=True):
            for rel in (
                'kit/lib/libdrm.2.dylib',
                'BigSurfMTLDriver.bundle/Contents/MacOS/libdrm.2.dylib',
                'kit/BigSurfMetalProbe.app/Contents/Frameworks/BigSurfMTLDriver.bundle/Contents/MacOS/libdrm.2.dylib',
            ):
                cand = p / rel
                if cand.is_file() and all(m in cand.read_bytes() for m in LIBDRM_ACCEL_MARKERS):
                    return cand.resolve()
    return (userland / 'stage/lib/libdrm.2.dylib').resolve()


def resolve_or_build_vulkan_loader(given: str | None, arch: str, macos_min: str, sdk: str, work: Path,
                                   env: dict, offline: bool) -> Path:
    if given:
        p = Path(given).resolve()
        if not p.is_file():
            raise SystemExit(f'--vulkan-loader not found: {p}')
        return p
    for broot in candidate_build_roots():
        for p in sorted(broot.glob('vulkan-*-kit'), key=lambda x: x.stat().st_mtime, reverse=True):
            cand = p / 'kit/lib/libvulkan.1.dylib'
            if cand.is_file():
                archs = subprocess.check_output(['/usr/bin/lipo', '-archs', str(cand)], env=env, text=True).split()
                if arch in archs:
                    return cand.resolve()

    # Clean-machine fallback: build libvulkan.1.dylib from vulkan-headers + vulkan-loader pinned in BigSurfXe/sources.lock.
    xe_lock = parse_lock(XE_LOCK_PATH)
    vh_spec = xe_lock['sources']['vulkan-headers']
    vl_spec = xe_lock['sources']['vulkan-loader']
    vh_repo = resolve_git_cache('vulkan-headers', vh_spec, work / 'tmp', offline=offline)
    vl_repo = resolve_git_cache('vulkan-loader', vl_spec, work / 'tmp', offline=offline)
    vh_src = work / 'src/vulkan-headers'
    vl_src = work / 'src/vulkan-loader'
    git_extract(vh_repo, vh_spec['commit'], vh_src, env)
    git_extract(vl_repo, vl_spec['commit'], vl_src, env)

    cmake_bin = shutil.which('cmake', path='/opt/homebrew/bin:/usr/local/bin:/usr/bin')
    ninja_bin = shutil.which('ninja', path='/opt/homebrew/bin:/usr/local/bin:/usr/bin')
    vh_install = work / 'vk-headers-install'
    subprocess.run([cmake_bin, '-S', str(vh_src), '-B', str(work / 'build-vh'), '-GNinja',
                    f'-DCMAKE_INSTALL_PREFIX={vh_install}'], env=env, check=True)
    subprocess.run([ninja_bin, '-C', str(work / 'build-vh'), 'install'], env=env, check=True)
    vl_build = work / 'build-vl'
    subprocess.run([
        cmake_bin, '-S', str(vl_src), '-B', str(vl_build), '-GNinja',
        '-DCMAKE_BUILD_TYPE=Release',
        f'-DCMAKE_OSX_ARCHITECTURES={arch}',
        f'-DCMAKE_OSX_DEPLOYMENT_TARGET={macos_min}',
        f'-DCMAKE_OSX_SYSROOT={sdk}',
        f'-DVULKAN_HEADERS_INSTALL_DIR={vh_install}',
        '-DBUILD_TESTS=OFF',
        '-DENABLE_WERROR=OFF',
    ], env=env, check=True)
    subprocess.run([ninja_bin, '-C', str(vl_build)], env=env, check=True)
    built = next(vl_build.rglob('libvulkan.1.*.dylib'))
    out = work / 'libvulkan.1.dylib'
    shutil.copy2(built, out)
    subprocess.run(['/usr/bin/install_name_tool', '-id', '@rpath/libvulkan.1.dylib', str(out)], env=env, check=True)
    return out


def build_or_reuse_deqp_vk(lock: dict, arch: str, macos_min: str, sdk: str, work: Path, env: dict,
                           jobs: int, offline: bool) -> tuple[Path, Path, list]:
    cts_spec = lock['sources']['VK-GL-CTS']
    patch_entries = lock['patches'].get('VK-GL-CTS', [])
    applied_patches = []
    for pfile, expected_sha in patch_entries:
        ppath = PATCH_ROOT / 'VK-GL-CTS' / pfile
        if not ppath.is_file():
            raise SystemExit(f'missing patch {ppath}')
        got = sha256_file(ppath)
        if got != expected_sha:
            raise SystemExit(f'patch sha256 mismatch for {ppath}: {got} != {expected_sha}')
        applied_patches.append({'file': pfile, 'sha256': got})

    # Verify all pinned repositories and libpng archive in cache first (even on cache hit).
    cts_repo = resolve_git_cache('VK-GL-CTS', cts_spec, work / 'tmp', offline=offline)
    ext_repos = {}
    for ext_dir, lock_key in CTS_EXT_REPOS:
        ext_repos[ext_dir] = (lock['sources'][lock_key],
                              resolve_git_cache(lock_key, lock['sources'][lock_key], work / 'tmp', offline=offline))
    png_spec = lock['archives']['cts-libpng']
    png_tar = resolve_archive_cache('cts-libpng', png_spec, offline=offline)

    digest_payload = json.dumps({
        'cts': cts_spec,
        'ext': {k: lock['sources'][lk] for k, lk in CTS_EXT_REPOS},
        'libpng': png_spec,
        'patches': applied_patches,
        'arch': arch,
        'macos_min': macos_min,
    }, sort_keys=True).encode()
    cache_key = hashlib.sha256(digest_payload).hexdigest()[:16]
    cache_dir = (ROOT / 'build/deqp-vk-cache' / cache_key)
    cached_bin = cache_dir / 'deqp-vk'
    cached_data = cache_dir / 'vulkan'
    if cached_bin.is_file() and cached_data.is_dir():
        archs = subprocess.check_output(['/usr/bin/lipo', '-archs', str(cached_bin)], env=env, text=True).split()
        if archs == [arch]:
            return cached_bin, cached_data, applied_patches

    cmake_bin = shutil.which('cmake', path='/opt/homebrew/bin:/usr/local/bin:/usr/bin')
    ninja_bin = shutil.which('ninja', path='/opt/homebrew/bin:/usr/local/bin:/usr/bin')
    if not (cmake_bin and ninja_bin):
        raise SystemExit('build-vulkan-cts requires cmake and ninja')

    cts_src = work / 'src/VK-GL-CTS'
    git_extract(cts_repo, cts_spec['commit'], cts_src, env)
    # Apply to the unpacked archive even when its ancestors contain BigSurf's .git.
    patch_env = {**git_env(work / 'tmp'), 'GIT_CEILING_DIRECTORIES': str(cts_src.resolve().parent)}
    for pfile, _ in patch_entries:
        for options in ([], ['--reverse', '--check']):
            subprocess.run(['git', 'apply', *options, '--whitespace=nowarn', str(PATCH_ROOT / 'VK-GL-CTS' / pfile)],
                           cwd=cts_src, env=patch_env, check=True)

    for ext_dir, _ in CTS_EXT_REPOS:
        espec, erepo = ext_repos[ext_dir]
        git_extract(erepo, espec['commit'], cts_src / 'external' / ext_dir / 'src', env)

    png_tmp = work / 'png-unpack'
    png_tmp.mkdir(parents=True, exist_ok=True)
    with tarfile.open(png_tar, 'r:gz') as tf:
        tf.extractall(png_tmp, filter='data')
    extracted = next(png_tmp.iterdir())
    png_dst = cts_src / 'external/libpng/src'
    png_dst.parent.mkdir(parents=True, exist_ok=True)
    shutil.move(str(extracted), str(png_dst))
    shutil.copy2(png_dst / 'scripts/pnglibconf.h.prebuilt', png_dst / 'pnglibconf.h')

    cts_build = work / 'build-cts'
    rpath_flags = '-Wl,-headerpad_max_install_names -Wl,-rpath,@executable_path/../lib -Wl,-rpath,@executable_path/../Frameworks'
    subprocess.run([
        cmake_bin, '-S', str(cts_src), '-B', str(cts_build), '-GNinja',
        '-DCMAKE_BUILD_TYPE=Release',
        f'-DCMAKE_OSX_ARCHITECTURES={arch}',
        f'-DCMAKE_OSX_DEPLOYMENT_TARGET={macos_min}',
        f'-DCMAKE_OSX_SYSROOT={sdk}',
        '-DDEQP_TARGET=osx',
        '-DSELECTED_BUILD_TARGETS=deqp-vk',
        '-DDEQP_DISABLE_VK_VIDEO_TESTS=ON',
        '-DCMAKE_DISABLE_FIND_PACKAGE_PNG=ON',
        f'-DCMAKE_C_FLAGS=-ffile-prefix-map={work}=.',
        f'-DCMAKE_CXX_FLAGS=-ffile-prefix-map={work}=.',
        f'-DCMAKE_EXE_LINKER_FLAGS={rpath_flags}',
    ], env=env, check=True)
    j_args = ['-j', str(jobs)] if jobs else []
    subprocess.run([ninja_bin, '-C', str(cts_build), *j_args, 'deqp-vk'], env=env, check=True)

    built_deqp = cts_build / 'external/vulkancts/modules/vulkan/deqp-vk'
    built_data = cts_src / 'external/vulkancts/data/vulkan'
    if not built_deqp.is_file() or not built_data.is_dir():
        raise SystemExit('deqp-vk build did not produce binary and vulkan data directory')

    cache_tmp = cache_dir.parent / (cache_key + f'.tmp-{os.getpid()}')
    shutil.rmtree(cache_tmp, ignore_errors=True)
    cache_tmp.mkdir(parents=True, exist_ok=True)
    shutil.copy2(built_deqp, cache_tmp / 'deqp-vk')
    shutil.copytree(built_data, cache_tmp / 'vulkan')
    if not cache_dir.exists():
        cache_tmp.rename(cache_dir)
    else:
        shutil.rmtree(cache_tmp, ignore_errors=True)
    return cache_dir / 'deqp-vk', cache_dir / 'vulkan', applied_patches


def filter_and_verify_caselist(caselist_path: Path, skips_path: Path, deqp_bin: Path, archive_parent: Path,
                               tmp_dir: Path) -> list[str]:
    skips = [
        l.split('#', 1)[0].strip()
        for l in skips_path.read_text().splitlines()
        if l.split('#', 1)[0].strip()
    ]
    raw_cases = [
        l.split('#', 1)[0].strip()
        for l in caselist_path.read_text().splitlines()
        if l.split('#', 1)[0].strip()
    ]
    active = []
    for c in raw_cases:
        if any(fnmatch.fnmatchcase(c, pat) for pat in skips):
            continue
        active.append(c)
    if not active:
        raise SystemExit('active-caselist.txt is empty after applying skips-xnu.txt')

    # Ask the compiled upstream deqp-vk binary to dump its authoritative test tree and verify 100% membership.
    dump_dir = tmp_dir / 'caselist-dump'
    dump_dir.mkdir(parents=True, exist_ok=True)
    res = subprocess.run(
        [str(deqp_bin), '--deqp-runmode=stdout-caselist', f'--deqp-archive-dir={archive_parent}'],
        cwd=dump_dir,
        env={'PATH': '/usr/bin:/bin', 'HOME': str(dump_dir), 'TMPDIR': str(dump_dir)},
        capture_output=True, text=True, check=True, timeout=120,
    )
    known = {
        line[5:].strip()
        for line in res.stdout.splitlines()
        if line.startswith('TEST: dEQP-VK.')
    }
    missing = [c for c in active if c not in known]
    if missing:
        raise SystemExit(f'caselist.txt contains cases unknown to upstream deqp-vk: {missing[:10]}')
    return active


def stage_patched_icd(src_icd: Path, dst_icd: Path, env: dict):
    shutil.copy2(src_icd, dst_icd)
    otool_out = subprocess.check_output(['/usr/bin/otool', '-l', str(dst_icd)], env=env, text=True)
    rpaths = [m.group(1).strip() for m in re.finditer(r'cmd LC_RPATH\n\s*cmdsize \d+\n\s*path ([^\n(]+)', otool_out)]
    if '@loader_path' not in rpaths:
        subprocess.run(['/usr/bin/install_name_tool', '-add_rpath', '@loader_path', str(dst_icd)], env=env, check=True)
    subprocess.run(['/usr/bin/codesign', '--force', '--sign', '-', str(dst_icd)], env=env, check=True)


def build_kit(args) -> dict:
    output = Path(args.output).resolve()
    work = output.parent / (output.name + '.work')
    for p in (output, work):
        if p.exists():
            raise SystemExit(f'build-vulkan-cts: {p} already exists; remove it or choose a fresh --output')

    lock = parse_lock(LOCK_PATH)
    arch = lock['target'].get('arch', 'x86_64')
    macos_min = lock['target'].get('macos-min', '14.4')

    tmp_dir = work / 'tmp'
    tmp_dir.mkdir(parents=True, exist_ok=True)
    env = {
        'PATH': '/opt/homebrew/bin:/usr/bin:/bin:/usr/sbin:/sbin',
        'HOME': str(tmp_dir),
        'TMPDIR': str(tmp_dir),
        'LC_ALL': 'C',
    }
    if XCODE_CLT.is_dir():
        env['DEVELOPER_DIR'] = str(XCODE_CLT)
    sdk = subprocess.check_output(['/usr/bin/xcrun', '--sdk', 'macosx', '--show-sdk-path'], env=env, text=True).strip()
    clang = subprocess.check_output(['/usr/bin/xcrun', '--find', 'clang'], env=env, text=True).strip()
    spirv_val = shutil.which('spirv-val', path='/opt/homebrew/bin:/usr/local/bin:/usr/bin')
    if not spirv_val:
        raise SystemExit('build-vulkan-cts requires spirv-val')

    t0 = time.monotonic()
    userland = Path(args.userland).resolve() if args.userland else latest_userland()
    vk_inc = userland / 'src/mesa/include'
    if not (vk_inc / 'vulkan/vulkan.h').is_file():
        raise SystemExit(f'missing vulkan/vulkan.h under {vk_inc}')
    metal_root, bundle_macos = resolve_metal_bundle(args.metal_kit)
    src_libdrm = resolve_metal_libdrm(metal_root, bundle_macos, userland)
    src_icd = (userland / 'stage/lib/libvulkan_intel.dylib').resolve()
    src_vulkan_loader = resolve_or_build_vulkan_loader(args.vulkan_loader, arch, macos_min, sdk, work, env, args.offline)

    deqp_bin_src, deqp_data_src, applied_patches = build_or_reuse_deqp_vk(
        lock, arch, macos_min, sdk, work, env, args.jobs, args.offline
    )

    kit = output / 'kit'
    for sub in ('bin', 'lib', 'share/vulkan/icd.d', 'share/vulkan-cts/shaders'):
        (kit / sub).mkdir(parents=True, exist_ok=True)

    # Stage runtime libraries (`libvulkan.1.dylib`, `libvulkan_intel.dylib` with @loader_path, `libdrm.2.dylib`).
    shutil.copy2(src_vulkan_loader, kit / 'lib/libvulkan.1.dylib')
    subprocess.run(['/usr/bin/codesign', '--force', '--sign', '-', str(kit / 'lib/libvulkan.1.dylib')], env=env, check=True)
    shutil.copy2(src_libdrm, kit / 'lib/libdrm.2.dylib')
    subprocess.run(['/usr/bin/codesign', '--force', '--sign', '-', str(kit / 'lib/libdrm.2.dylib')], env=env, check=True)
    stage_patched_icd(src_icd, kit / 'lib/libvulkan_intel.dylib', env)

    (kit / 'share/vulkan/icd.d/intel_icd.x86_64.json').write_text(json.dumps({
        'file_format_version': '1.0.0',
        'ICD': {'library_path': '../../../lib/libvulkan_intel.dylib', 'api_version': '1.3.280'},
    }, indent=2) + '\n')

    # Stage deqp-vk binary + runtime archive data (`share/vulkan-cts/vulkan/`).
    deqp_dst = kit / 'bin/deqp-vk'
    shutil.copy2(deqp_bin_src, deqp_dst)
    subprocess.run(['/usr/bin/codesign', '--force', '--sign', '-', str(deqp_dst)], env=env, check=True)
    shutil.copytree(deqp_data_src, kit / 'share/vulkan-cts/vulkan')

    # Filter caselist.txt by skips-xnu.txt and verify against deqp-vk --deqp-runmode=stdout-caselist.
    active_cases = filter_and_verify_caselist(
        SUITE_DIR / 'caselist.txt', SUITE_DIR / 'skips-xnu.txt',
        deqp_dst, kit / 'share/vulkan-cts', tmp_dir,
    )
    shutil.copy2(SUITE_DIR / 'caselist.txt', kit / 'share/vulkan-cts/caselist.txt')
    shutil.copy2(SUITE_DIR / 'skips-xnu.txt', kit / 'share/vulkan-cts/skips-xnu.txt')
    (kit / 'share/vulkan-cts/active-caselist.txt').write_text('\n'.join(active_cases) + '\n')

    # Translate cts_metal.metal into .spv (libnvmtl_translate) and .bsn (libbigsurf_air2nir).
    xlate_bin = tmp_dir / 'translate_metal'
    subprocess.run([
        clang, '-fobjc-arc', '-O2', '-target', f'{arch}-apple-macos{macos_min}', '-isysroot', sdk,
        '-Wall', '-Wextra', '-Werror',
        '-I', str(SUITE_DIR), '-I', str(FRONTEND_DIR), '-I', str(METAL_PLUGIN_DIR),
        str(SUITE_DIR / 'translate_metal.m'),
        '-framework', 'Foundation', '-o', str(xlate_bin),
    ], env=env, check=True)

    input_arg = '--embedded-air'
    if args.metal_bin:
        mbin = Path(args.metal_bin).resolve()
        air_out = tmp_dir / 'cts_metal.air'
        metallib_out = tmp_dir / 'cts_metal.metallib'
        subprocess.run([str(mbin / 'metal'), '-std=metal3.0', '-target', 'air64-apple-macos14.0',
                        '-c', str(SHADERS_DIR / 'cts_metal.metal'), '-o', str(air_out)], env=env, check=True)
        subprocess.run([str(mbin / 'metallib'), str(air_out), '-o', str(metallib_out)], env=env, check=True)
        input_arg = str(metallib_out)

    air2nir = userland / 'stage/lib/libbigsurf_air2nir.dylib'
    if not air2nir.is_file():
        air2nir = bundle_macos / 'libbigsurf_air2nir.dylib'
    shader_dir = kit / 'share/vulkan-cts/shaders'
    cmd_prefix = ['arch', '-x86_64'] if platform.machine() != 'x86_64' else []
    subprocess.run([
        *cmd_prefix, str(xlate_bin),
        str(bundle_macos / 'BigSurfMTLDriver'),
        str(bundle_macos / 'libnvmtl_translate.dylib'),
        str(air2nir),
        input_arg,
        str(shader_dir),
    ], env=env, check=True)
    for spv_file in sorted(shader_dir.glob('*.spv')):
        subprocess.run([
            spirv_val, '--target-env', 'vulkan1.3',
            '--scalar-block-layout', '--uniform-buffer-standard-layout',
            str(spv_file),
        ], env=env, check=True)
    shader_manifest = json.loads((shader_dir / 'manifest.json').read_text())

    # Compile bsxe-metal-route
    route_bin = kit / 'bin/bsxe-metal-route'
    subprocess.run([
        clang, '-std=c17', '-O2', '-target', f'{arch}-apple-macos{macos_min}', '-isysroot', sdk,
        '-Wall', '-Wextra', '-Werror',
        f'-ffile-prefix-map={work}=.', f'-ffile-prefix-map={ROOT}=.',
        '-I', str(vk_inc), '-I', str(FRONTEND_DIR),
        str(SUITE_DIR / 'metal_route_probe.c'),
        '-Wl,-rpath,@executable_path/../lib', '-Wl,-rpath,@executable_path/../Frameworks',
        '-o', str(route_bin),
    ], env=env, check=True)
    subprocess.run(['/usr/bin/codesign', '--force', '--sign', '-', str(route_bin)], env=env, check=True)

    # Build BigSurfVkCtsProbe.app for App Sandbox runs (at kit root, matching tools/test-gpu-xe.py).
    app = kit / APP_NAME
    contents = app / 'Contents'
    for sub in ('MacOS', 'Frameworks', 'Resources'):
        (contents / sub).mkdir(parents=True, exist_ok=True)
    for lib_name in ('libvulkan.1.dylib', 'libvulkan_intel.dylib', 'libdrm.2.dylib'):
        shutil.copy2(kit / 'lib' / lib_name, contents / 'Frameworks' / lib_name)
        subprocess.run(['/usr/bin/codesign', '--force', '--sign', '-', str(contents / 'Frameworks' / lib_name)],
                       env=env, check=True)
    for exe_name in ('deqp-vk', 'bsxe-metal-route'):
        shutil.copy2(kit / 'bin' / exe_name, contents / 'MacOS' / exe_name)
        subprocess.run(['/usr/bin/codesign', '--force', '--sign', '-', str(contents / 'MacOS' / exe_name)],
                       env=env, check=True)
    shutil.copytree(shader_dir, contents / 'Resources/shaders')
    shutil.copytree(kit / 'share/vulkan-cts/vulkan', contents / 'Resources/vulkan')
    shutil.copy2(kit / 'share/vulkan-cts/active-caselist.txt', contents / 'Resources/active-caselist.txt')
    (contents / 'Resources/intel_icd.x86_64.json').write_text(json.dumps({
        'file_format_version': '1.0.0',
        'ICD': {'library_path': '../Frameworks/libvulkan_intel.dylib', 'api_version': '1.3.280'},
    }, indent=2) + '\n')

    (contents / 'Info.plist').write_bytes(plistlib.dumps({
        'CFBundleDevelopmentRegion': 'en',
        'CFBundleExecutable': 'BigSurfXeProbe',
        'CFBundleIdentifier': BUNDLE_ID,
        'CFBundleInfoDictionaryVersion': '6.0',
        'CFBundleName': 'BigSurfVkCtsProbe',
        'CFBundlePackageType': 'APPL',
        'CFBundleShortVersionString': '1.0',
        'CFBundleVersion': '1',
        'LSMinimumSystemVersion': macos_min,
    }))
    wrapper_c = tmp_dir / 'probe_vk_cts.c'
    wrapper_c.write_text(PROBE_WRAPPER_C)
    probe_exe = contents / 'MacOS/BigSurfXeProbe'
    subprocess.run([
        clang, '-std=c17', '-O2', '-target', f'{arch}-apple-macos{macos_min}', '-isysroot', sdk,
        '-Wall', '-Wextra', '-Werror', f'-ffile-prefix-map={work}=.',
        str(wrapper_c), '-o', str(probe_exe),
    ], env=env, check=True)
    ent_plist = tmp_dir / 'entitlements.plist'
    ent_plist.write_bytes(plistlib.dumps(WANT_ENTITLEMENTS))
    subprocess.run(['/usr/bin/codesign', '--force', '--sign', '-', '--entitlements', str(ent_plist), str(app)],
                   env=env, check=True)

    # Mach-O & signature audits
    for bin_path in (deqp_dst, route_bin, probe_exe, kit / 'lib/libvulkan.1.dylib',
                     kit / 'lib/libvulkan_intel.dylib', kit / 'lib/libdrm.2.dylib'):
        archs = subprocess.check_output(['/usr/bin/lipo', '-archs', str(bin_path)], env=env, text=True).split()
        if arch not in archs:
            raise SystemExit(f'{bin_path}: missing target arch {arch} (got {archs})')
    subprocess.run(['/usr/bin/codesign', '--verify', '--deep', '--strict', str(app)], env=env, check=True)

    files_manifest = {}
    for p in sorted(kit.rglob('*')):
        if p.is_symlink():
            raise SystemExit(f'unexpected symlink in kit: {p}')
        if p.is_file() and p.name != 'kit.json':
            rel = p.relative_to(kit).as_posix()
            files_manifest[rel] = sha256_file(p)

    kit_record = {
        'schema': 1,
        'id': output.name,
        'kind': 'vk-cts-kit',
        'issue': '#481',
        'tool': 'tools/build-vulkan-cts.py',
        'arch': arch,
        'macos_min': macos_min,
        'upstream_cts': {
            'url': lock['sources']['VK-GL-CTS']['url'],
            'commit': lock['sources']['VK-GL-CTS']['commit'],
            'tree': lock['sources']['VK-GL-CTS']['tree'],
            'patches': applied_patches,
        },
        'active_case_count': len(active_cases),
        'metal_shaders': shader_manifest,
        'libdrm_source': str(src_libdrm),
        'libdrm_has_bigsurf_accel': all(m in (kit / 'lib/libdrm.2.dylib').read_bytes() for m in LIBDRM_ACCEL_MARKERS),
        'vulkan_loader_source': str(src_vulkan_loader),
        'probe_app': APP_NAME,
        'probe_bundle_id': BUNDLE_ID,
        'files': files_manifest,
    }
    (kit / 'kit.json').write_text(json.dumps(kit_record, indent=2) + '\n')

    build_record = {
        'schema': 1,
        'pass': True,
        'tool': 'tools/build-vulkan-cts.py',
        'tool_sha256': sha256_file(Path(__file__)),
        'elapsed_seconds': round(time.monotonic() - t0, 2),
        'userland': str(userland),
        'metal_kit': str(metal_root),
        'kit': kit_record,
    }
    (output / 'build.json').write_text(json.dumps(build_record, indent=2) + '\n')
    shutil.rmtree(work, ignore_errors=True)
    return build_record


def main():
    ap = argparse.ArgumentParser(description=__doc__)
    ap.add_argument('--output', required=True, help='Output directory to create (contains kit/ and build.json)')
    ap.add_argument('--userland', help='Path to passing build/xe-userland-* directory')
    ap.add_argument('--metal-kit', help='Path to BigSurfMetal build directory')
    ap.add_argument('--metal-bin', help='Optional Metal toolchain bin directory containing metal + metallib')
    ap.add_argument('--vulkan-loader', help='Optional explicit path to x86_64 libvulkan.1.dylib')
    ap.add_argument('--jobs', type=int, default=0, help='Ninja parallelism')
    ap.add_argument('--offline', action='store_true', help='Require all pinned sources to exist in cache')
    args = ap.parse_args()
    rec = build_kit(args)
    print(json.dumps({'pass': rec['pass'], 'active_case_count': rec['kit']['active_case_count'], 'output': args.output}))


if __name__ == '__main__':
    main()
