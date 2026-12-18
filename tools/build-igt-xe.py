#!/usr/bin/env python3
"""Host build tool for #475: builds pinned upstream igt-gpu-tools v2.6 (xe + syncobj) for macOS x86_64.

Fetches `igt-gpu-tools` from `tests/sources.lock` into `build/src-cache/` (or `build/local-src-cache/`
when `build/src-cache` is a read-only worktree link), verifies its commit and git tree hash, applies
the locked Darwin patches in `tests/igt-xe/patches/igt-gpu-tools/`, and builds the nine
upstream test executables (`xe_query`, `xe_create`, `xe_mmap`, `xe_vm`, `xe_exec_basic`, `xe_waitfence`,
`syncobj_basic`, `syncobj_wait`, `syncobj_timeline`) plus the `bsxe-igt` subtest supervisor and the
App Sandbox bundle `BigSurfIgtProbe.app`.
"""

import argparse
import hashlib
import json
import os
import plistlib
import re
import runpy
import shutil
import subprocess
import sys
import time
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]
LOCK_PATH = ROOT / 'tests/sources.lock'
IGT_SUITE = ROOT / 'tests/igt-xe'
PATCH_ROOT = IGT_SUITE / 'patches'
XCODE_CLT = Path('/Library/Developer/CommandLineTools')
HEX40 = re.compile(r'^[0-9a-f]{40}$')
HEX64 = re.compile(r'^[0-9a-f]{64}$')

UPSTREAM_BINARIES = (
    'xe_create',
    'xe_mmap',
    'xe_vm',
    'xe_exec_basic',
    'xe_query',
    'xe_waitfence',
    'syncobj_basic',
    'syncobj_wait',
    'syncobj_timeline',
)

PROBE_APP_NAME = 'BigSurfIgtProbe.app'
PROBE_BUNDLE_ID = 'org.bigsurf.BigSurfXeProbe'
EXCEPTION_KEY = 'com.apple.security.temporary-exception.iokit-user-client-class'
USER_CLIENT_CLASS = 'IOAccelBigSurfXeDRMClient'
WANT_ENTITLEMENTS = {
    'com.apple.security.app-sandbox': True,
    EXCEPTION_KEY: [USER_CLIENT_CLASS],
}
LIBDRM_ACCEL_MARKERS = (b'BigSurfAccel\0', b'enum-denied-fallback')

PROBE_WRAPPER_C = r'''/*
 * BigSurfXeProbe wrapper for BigSurfIgtProbe.app (#475 App Sandbox execution).
 *
 * Enters App Sandbox via libsystem_secinit before main, emits the bsxe-probe JSON line expected by
 * tools/test-gpu-xe.py sandbox_proof(), strips DYLD_*, and execs a bundled upstream IGT binary.
 */
#include <errno.h>
#include <limits.h>
#include <mach-o/dyld.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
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
        else if (c < 0x20)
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
    if (argc < 2) {
        fprintf(stderr, "usage: BigSurfXeProbe igt-subtest <binary> <subtest> | whoami\n");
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

    int sandboxed = sandbox_check(getpid(), NULL, 0) != 0;
    fprintf(stderr, "bsxe-probe: {\"probe\":\"BigSurfXeProbe\",\"tool\":");
    json_str(argv[1]);
    fprintf(stderr, ",\"sandboxed\":%s,\"home\":", sandboxed ? "true" : "false");
    json_str(getenv("HOME"));
    fprintf(stderr, ",\"pid\":%d}\n", (int)getpid());
    fflush(stderr);
    if (!sandboxed) {
        fprintf(stderr, "BigSurfXeProbe: process is not sandboxed\n");
        return 7;
    }
    if (strcmp(argv[1], "whoami") == 0)
        return 0;

    drop_dyld();
    if (strcmp(argv[1], "igt-subtest") == 0 && argc == 4) {
        const char *bin = argv[2];
        if (strchr(bin, '/') || strstr(bin, ".."))
            return 2;
        char target[PATH_MAX];
        snprintf(target, sizeof(target), "%s/igt/%s", self, bin);
        char *child_argv[] = { target, "--run-subtest", argv[3], NULL };
        execv(target, child_argv);
        fprintf(stderr, "BigSurfXeProbe: execv(%s) failed: %s\n", target, strerror(errno));
        return 8;
    }
    fprintf(stderr, "BigSurfXeProbe: unsupported verb %s\n", argv[1]);
    return 2;
}
'''


def sha256_file(path: Path) -> str:
    return hashlib.sha256(path.read_bytes()).hexdigest()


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
                raise ValueError(f'{path}:{lineno}: invalid commit/tree hash')
            sources[name] = {'url': url, 'commit': commit, 'tree': tree}
        elif kind == 'archive' and len(parts) == 5:
            _, name, url, filename, digest = parts
            archives[name] = {'url': url, 'filename': filename, 'sha256': digest}
        elif kind == 'patch' and len(parts) == 4:
            _, comp, pfile, digest = parts
            if not HEX64.match(digest):
                raise ValueError(f'{path}:{lineno}: invalid patch sha256')
            patches.setdefault(comp, []).append((pfile, digest))
        elif kind == 'target' and len(parts) == 3:
            target[parts[1]] = parts[2]
        else:
            raise ValueError(f'{path}:{lineno}: unrecognised lock entry: {line}')
    return {'sources': sources, 'archives': archives, 'patches': patches, 'target': target}


_git_cache = runpy.run_path(str(ROOT / 'tools/suite-git-cache.py'))
git_env = _git_cache['git_env']


def resolve_git_cache(name: str, spec: dict, tmp_dir: Path, offline: bool = False) -> Path:
    return _git_cache['resolve_git_cache'](
        ROOT, name, spec, tmp_dir, offline, verbose_errors=True,
    )


def extract_and_patch_source(repo: Path, spec: dict, patch_list: list, patch_base: Path, dest: Path, tmp_dir: Path) -> list:
    dest.mkdir(parents=True, exist_ok=True)
    env = git_env(tmp_dir)
    archive = subprocess.Popen(['git', '--git-dir', str(repo), 'archive', spec['commit']], env=env, stdout=subprocess.PIPE)
    subprocess.run(['/usr/bin/tar', '-xf', '-', '-C', str(dest)], stdin=archive.stdout, env=env, check=True)
    if archive.wait() != 0:
        raise SystemExit(f'git archive failed for {repo}')

    applied = []
    for pfile, expected_sha in patch_list:
        ppath = patch_base / pfile
        if not ppath.is_file():
            raise SystemExit(f'missing patch file: {ppath}')
        actual_sha = sha256_file(ppath)
        if actual_sha != expected_sha:
            raise SystemExit(f'patch sha256 mismatch for {ppath}: {actual_sha} != {expected_sha}')
        # The archive has no .git directory. Stop discovery before Git finds
        # the enclosing checkout and silently filters paths outside build/.
        patch_env = {**env, 'GIT_CEILING_DIRECTORIES': str(dest.resolve().parent)}
        for options in ([], ['--reverse', '--check']):
            subprocess.run(['git', 'apply', *options, '--whitespace=nowarn', str(ppath)],
                           cwd=dest, env=patch_env, check=True)
        applied.append({'file': pfile, 'sha256': actual_sha})
    return applied


def build_roots() -> list[Path]:
    roots = [ROOT / 'build']
    src_cache = ROOT / 'build/src-cache'
    if src_cache.is_symlink():
        shared = src_cache.resolve().parent
        if shared not in roots:
            roots.append(shared)
    return roots


def latest_passing_userland() -> Path:
    numbered, other = [], []
    for broot in build_roots():
        for p in broot.glob('xe-userland-*'):
            bjson = p / 'build.json'
            if not bjson.is_file() or not (p / 'stage/lib/libdrm.2.dylib').is_file():
                continue
            try:
                if json.loads(bjson.read_text()).get('pass') is True:
                    if re.fullmatch(r'xe-userland-\d{3}', p.name):
                        numbered.append(p)
                    else:
                        other.append(p)
            except (OSError, ValueError):
                continue
    candidates = numbered or other
    if not candidates:
        raise SystemExit('no passing build/xe-userland-* directory found; pass --userland')
    with_hdrs = [p for p in candidates if (p / 'root/opt/bigsurf-xe/include/xf86drm.h').is_file()]
    pool = with_hdrs or candidates
    return max(pool, key=lambda p: p.name if numbered else p.stat().st_mtime)


def latest_metal_drm() -> Path | None:
    candidates = []
    for broot in build_roots():
        for pat in ('bigsurfmetal-[0-9][0-9][0-9]', 'bigsurfmetal-*', 'metal-kit-*'):
            for p in sorted(broot.glob(pat)):
                for rel in (
                    'kit/lib/libdrm.2.dylib',
                    'BigSurfMTLDriver.bundle/Contents/MacOS/libdrm.2.dylib',
                    'kit/BigSurfMetalProbe.app/Contents/Frameworks/BigSurfMTLDriver.bundle/Contents/MacOS/libdrm.2.dylib',
                ):
                    drm = p / rel
                    if drm.is_file() and all(m in drm.read_bytes() for m in LIBDRM_ACCEL_MARKERS):
                        candidates.append(drm)
    return candidates[-1] if candidates else None


def meson_quote(items) -> str:
    return '[' + ', '.join("'" + str(x).replace('\\', '\\\\').replace("'", "\\'") + "'" for x in items) + ']'


def build_kit(args) -> dict:
    output = Path(args.output).resolve()
    work = output.parent / (output.name + '.work')
    for p in (output, work):
        if p.exists():
            raise SystemExit(f'build-igt-xe: {p} already exists; remove it or choose a fresh --output')

    lock = parse_lock(LOCK_PATH)
    if 'igt-gpu-tools' not in lock['sources']:
        raise SystemExit('igt-gpu-tools missing from tests/sources.lock')
    spec = lock['sources']['igt-gpu-tools']
    arch = lock['target'].get('arch', 'x86_64')
    macos_min = lock['target'].get('macos-min', '14.4')

    userland = Path(args.userland).resolve() if args.userland else latest_passing_userland().resolve()
    inc_root = userland / 'root/opt/bigsurf-xe/include'
    if not (inc_root / 'xf86drm.h').is_file():
        raise SystemExit(f'missing xf86drm.h under {inc_root}')
    metal_drm = Path(args.metal_libdrm).resolve() if args.metal_libdrm else latest_metal_drm()
    src_libdrm = metal_drm if metal_drm is not None else (userland / 'stage/lib/libdrm.2.dylib').resolve()
    if not src_libdrm.is_file():
        raise SystemExit(f'missing libdrm.2.dylib at {src_libdrm}')

    meson_bin = shutil.which('meson', path='/opt/homebrew/bin:/usr/local/bin:/usr/bin')
    ninja_bin = shutil.which('ninja', path='/opt/homebrew/bin:/usr/local/bin:/usr/bin')
    pkgconf_bin = shutil.which('pkg-config', path='/opt/homebrew/bin:/usr/local/bin:/usr/bin')
    if not (meson_bin and ninja_bin and pkgconf_bin):
        raise SystemExit('build-igt-xe requires meson, ninja, and pkg-config')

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
    ar = subprocess.check_output(['/usr/bin/xcrun', '--find', 'ar'], env=env, text=True).strip()
    ranlib = subprocess.check_output(['/usr/bin/xcrun', '--find', 'ranlib'], env=env, text=True).strip()
    strip = subprocess.check_output(['/usr/bin/xcrun', '--find', 'strip'], env=env, text=True).strip()

    t0 = time.monotonic()
    repo = resolve_git_cache('igt-gpu-tools', spec, tmp_dir, offline=args.offline)
    igt_src = work / 'src/igt-gpu-tools'
    applied_patches = extract_and_patch_source(
        repo, spec, lock['patches'].get('igt-gpu-tools', []), PATCH_ROOT / 'igt-gpu-tools', igt_src, tmp_dir
    )

    # Set up isolated libdrm pkg-config for Meson cross build without leaking work paths into binaries.
    drm_link_dir = work / 'drm-link'
    drm_link_dir.mkdir(parents=True, exist_ok=True)
    shutil.copy2(src_libdrm, drm_link_dir / 'libdrm.2.dylib')
    (drm_link_dir / 'libdrm.dylib').symlink_to('libdrm.2.dylib')

    pc_dir = work / 'pkgconfig'
    pc_dir.mkdir(parents=True, exist_ok=True)
    (pc_dir / 'libdrm.pc').write_text(
        f'prefix=/opt/bigsurf-xe\n'
        f'includedir={inc_root}\n'
        f'libdir={drm_link_dir}\n\n'
        f'Name: libdrm\n'
        f'Description: Userspace interface to kernel DRM services\n'
        f'Version: 2.4.124\n'
        f'Cflags: -I${{includedir}} -I${{includedir}}/libdrm\n'
        f'Libs: -L${{libdir}} -ldrm\n'
    )

    cflags = [f'-mmacosx-version-min={macos_min}', '-isysroot', sdk, f'-ffile-prefix-map={work}=.']
    ldflags = [
        f'-mmacosx-version-min={macos_min}',
        '-isysroot', sdk,
        '-Wl,-headerpad_max_install_names',
        '-Wl,-rpath,@executable_path/../../lib',
        '-Wl,-rpath,@executable_path/../../Frameworks',
    ]
    cross_ini = work / 'cross-x86_64.ini'
    cross_ini.write_text('\n'.join([
        '[binaries]',
        f'c = {meson_quote([clang, "-arch", arch])}',
        f'ar = {meson_quote([ar])[1:-1]}',
        f'ranlib = {meson_quote([ranlib])[1:-1]}',
        f'strip = {meson_quote([strip])[1:-1]}',
        f'pkg-config = {meson_quote([pkgconf_bin])[1:-1]}',
        '[properties]',
        'needs_exe_wrapper = false',
        f'pkg_config_libdir = {meson_quote([pc_dir])}',
        '[built-in options]',
        f'c_args = {meson_quote(cflags)}',
        f'c_link_args = {meson_quote(ldflags)}',
        '[host_machine]',
        "system = 'darwin'",
        "subsystem = 'macos'",
        "kernel = 'xnu'",
        f"cpu_family = '{arch}'",
        f"cpu = '{arch}'",
        "endian = 'little'",
        '',
    ]))

    meson_build = work / 'build-igt'
    subprocess.run([
        meson_bin, 'setup', str(meson_build), str(igt_src),
        '--cross-file', str(cross_ini),
        '--buildtype=release',
        '-Dlibdrm_drivers=',
        '-Dtests=enabled',
        '-Drunner=disabled',
        '-Dlibunwind=disabled',
        '-Dvalgrind=disabled',
        '-Dman=disabled',
        '-Ddocs=disabled',
        '-Dxe_driver=enabled',
    ], env=env, check=True)
    jobs = ['-j', str(args.jobs)] if args.jobs else []
    subprocess.run([ninja_bin, '-C', str(meson_build), *jobs], env=env, check=True)

    # Stage kit layout
    kit = output / 'kit'
    for sub in ('bin', 'lib', 'libexec/igt-xe', 'share/igt-xe'):
        (kit / sub).mkdir(parents=True, exist_ok=True)

    shutil.copy2(src_libdrm, kit / 'lib/libdrm.2.dylib')
    subprocess.run(['/usr/bin/codesign', '--force', '--sign', '-', str(kit / 'lib/libdrm.2.dylib')], env=env, check=True)

    for bname in UPSTREAM_BINARIES:
        built_exe = meson_build / 'tests' / bname
        if not built_exe.is_file():
            raise SystemExit(f'missing built upstream IGT binary: {built_exe}')
        dst_exe = kit / 'libexec/igt-xe' / bname
        shutil.copy2(built_exe, dst_exe)
        # Strip any meson build-tree rpath that points into work/drm-link.
        otool_l = subprocess.check_output(['/usr/bin/otool', '-l', str(dst_exe)], env=env, text=True)
        for m in re.finditer(r'cmd LC_RPATH\n\s*cmdsize \d+\n\s*path ([^\n(]+)', otool_l):
            rp = m.group(1).strip()
            if rp not in ('@executable_path/../../lib', '@executable_path/../../Frameworks'):
                subprocess.run(['/usr/bin/install_name_tool', '-delete_rpath', rp, str(dst_exe)], env=env, check=True)
        subprocess.run(['/usr/bin/codesign', '--force', '--sign', '-', str(dst_exe)], env=env, check=True)

    # Compile bsxe-igt launcher
    launcher_src = IGT_SUITE / 'bsxe_igt_launcher.c'
    launcher_dst = kit / 'bin/bsxe-igt'
    subprocess.run([
        clang, f'-target', f'{arch}-apple-macos{macos_min}', '-isysroot', sdk,
        '-std=c17', '-O2', '-Wall', '-Wextra', '-Werror',
        f'-ffile-prefix-map={work}=.', f'-ffile-prefix-map={ROOT}=.',
        str(launcher_src), '-o', str(launcher_dst),
    ], env=env, check=True)
    subprocess.run(['/usr/bin/codesign', '--force', '--sign', '-', str(launcher_dst)], env=env, check=True)

    shutil.copy2(IGT_SUITE / 'testlist.txt', kit / 'share/igt-xe/testlist.txt')
    shutil.copy2(IGT_SUITE / 'xnu-expected-divergences.json', kit / 'share/igt-xe/xnu-expected-divergences.json')

    # Build BigSurfIgtProbe.app for App Sandbox runs (at kit root, matching tools/test-gpu-xe.py)
    app_contents = kit / PROBE_APP_NAME / 'Contents'
    for sub in ('MacOS/igt', 'Frameworks', 'Resources'):
        (app_contents / sub).mkdir(parents=True, exist_ok=True)
    shutil.copy2(kit / 'lib/libdrm.2.dylib', app_contents / 'Frameworks/libdrm.2.dylib')
    subprocess.run(['/usr/bin/codesign', '--force', '--sign', '-', str(app_contents / 'Frameworks/libdrm.2.dylib')],
                   env=env, check=True)
    for bname in UPSTREAM_BINARIES:
        dst_b = app_contents / 'MacOS/igt' / bname
        shutil.copy2(kit / 'libexec/igt-xe' / bname, dst_b)
        subprocess.run(['/usr/bin/codesign', '--force', '--sign', '-', str(dst_b)], env=env, check=True)
    shutil.copy2(IGT_SUITE / 'testlist.txt', app_contents / 'Resources/testlist.txt')

    info_plist = {
        'CFBundleDevelopmentRegion': 'en',
        'CFBundleExecutable': 'BigSurfXeProbe',
        'CFBundleIdentifier': PROBE_BUNDLE_ID,
        'CFBundleInfoDictionaryVersion': '6.0',
        'CFBundleName': 'BigSurfIgtProbe',
        'CFBundlePackageType': 'APPL',
        'CFBundleShortVersionString': '1.0',
        'CFBundleVersion': '1',
        'LSMinimumSystemVersion': macos_min,
    }
    (app_contents / 'Info.plist').write_bytes(plistlib.dumps(info_plist))

    wrapper_c = work / 'probe_wrapper.c'
    wrapper_c.write_text(PROBE_WRAPPER_C)
    probe_exe = app_contents / 'MacOS/BigSurfXeProbe'
    subprocess.run([
        clang, '-target', f'{arch}-apple-macos{macos_min}', '-isysroot', sdk,
        '-std=c17', '-O2', '-Wall', '-Wextra', '-Werror',
        f'-ffile-prefix-map={work}=.',
        str(wrapper_c), '-o', str(probe_exe),
    ], env=env, check=True)

    ent_plist = work / 'entitlements.plist'
    ent_plist.write_bytes(plistlib.dumps(WANT_ENTITLEMENTS))
    subprocess.run([
        '/usr/bin/codesign', '--force', '--sign', '-', '--entitlements', str(ent_plist),
        str(kit / PROBE_APP_NAME),
    ], env=env, check=True)

    # Export libigt.a + Darwin port headers outside kit/ so host tests can link production igt_darwin.c directly.
    host_test_dir = output / 'host-test'
    host_test_dir.mkdir(parents=True, exist_ok=True)
    shutil.copy2(meson_build / 'lib/libigt.a', host_test_dir / 'libigt.a')
    shutil.copy2(igt_src / 'lib/igt_darwin.h', host_test_dir / 'igt_darwin.h')
    shutil.copy2(igt_src / 'include/drm-uapi/drm.h', host_test_dir / 'drm.h')
    shutil.copy2(igt_src / 'include/drm-uapi/drm_mode.h', host_test_dir / 'drm_mode.h')
    shutil.copy2(igt_src / 'include/drm-uapi/xe_drm.h', host_test_dir / 'xe_drm.h')

    # Verify curated subtests resolve against compiled upstream binaries under Rosetta/x86_64
    list_res = subprocess.run(
        [str(launcher_dst), '--list'],
        env={'PATH': '/usr/bin:/bin', 'HOME': str(tmp_dir), 'TMPDIR': str(tmp_dir)},
        capture_output=True, text=True, check=True, timeout=30,
    )
    resolved_subtests = [l.strip() for l in list_res.stdout.splitlines() if l.strip()]
    if not resolved_subtests:
        raise SystemExit('bsxe-igt --list returned 0 subtests')

    # Mach-O & signature audits
    for bin_path in [launcher_dst, probe_exe, *(kit / 'libexec/igt-xe' / b for b in UPSTREAM_BINARIES)]:
        archs = subprocess.check_output(['/usr/bin/lipo', '-archs', str(bin_path)], env=env, text=True).split()
        if archs != [arch]:
            raise SystemExit(f'{bin_path}: expected arch [{arch}], got {archs}')
        leaks = subprocess.run(['/usr/bin/grep', '-c', '-a', '-F', str(work), str(bin_path)],
                               capture_output=True, text=True)
        if leaks.stdout.strip() not in ('', '0'):
            raise SystemExit(f'{bin_path}: leaks build work path {work}')
    subprocess.run(['/usr/bin/codesign', '--verify', '--deep', '--strict', str(kit / PROBE_APP_NAME)],
                   env=env, check=True)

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
        'kind': 'igt-xe-kit',
        'issue': '#475',
        'tool': 'tools/build-igt-xe.py',
        'arch': arch,
        'macos_min': macos_min,
        'upstream_igt': {
            'url': spec['url'],
            'commit': spec['commit'],
            'tree': spec['tree'],
            'patches': applied_patches,
            'binaries': list(UPSTREAM_BINARIES),
        },
        'subtest_count': len(resolved_subtests),
        'libdrm_source': str(src_libdrm),
        'libdrm_has_bigsurf_accel': all(m in (kit / 'lib/libdrm.2.dylib').read_bytes() for m in LIBDRM_ACCEL_MARKERS),
        'probe_app': PROBE_APP_NAME,
        'probe_bundle_id': PROBE_BUNDLE_ID,
        'files': files_manifest,
    }
    (kit / 'kit.json').write_text(json.dumps(kit_record, indent=2) + '\n')

    build_record = {
        'schema': 1,
        'pass': True,
        'tool': 'tools/build-igt-xe.py',
        'tool_sha256': sha256_file(Path(__file__)),
        'elapsed_seconds': round(time.monotonic() - t0, 2),
        'userland': str(userland),
        'libdrm_source': str(src_libdrm),
        'kit': kit_record,
    }
    (output / 'build.json').write_text(json.dumps(build_record, indent=2) + '\n')
    shutil.rmtree(work, ignore_errors=True)
    return build_record


def main():
    ap = argparse.ArgumentParser(description=__doc__)
    ap.add_argument('--output', required=True, help='Output directory to create (contains kit/ and build.json)')
    ap.add_argument('--userland', help='Path to passing build/xe-userland-* directory')
    ap.add_argument('--metal-libdrm', help='Optional explicit path to BigSurfAccel-capable libdrm.2.dylib')
    ap.add_argument('--jobs', type=int, default=0, help='Ninja parallelism')
    ap.add_argument('--offline', action='store_true', help='Require igt-gpu-tools to already exist in build/src-cache')
    args = ap.parse_args()
    rec = build_kit(args)
    print(json.dumps({'pass': rec['pass'], 'subtest_count': rec['kit']['subtest_count'], 'output': args.output}))


if __name__ == '__main__':
    main()
