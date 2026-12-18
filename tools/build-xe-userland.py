#!/usr/bin/env python3
"""Build the BigSurfXe userland candidate: libdrm and Mesa ANV for x86_64 macOS 14.4+.

  python3 -I tools/build-xe-userland.py --developer-dir /Applications/Xcode.app/Contents/Developer \
      --output build/xe-userland-NNN [--compare build/xe-userland-MMM] [--stop-after P0..P7]
      [--video-codecs LIST] [--platforms macos]

Inputs are pinned in userspace/BigSurfXe/sources.lock: the libdrm and Mesa commits with their
tree hashes, the ordered patch series with sha256 and provenance, and the exact host tool and Python module
versions. Sources are fetched by full SHA into build/src-cache/<name>.git (bare, depth 1) and checked against the
lock; nothing is built from refs/ and nothing from refs/ is read. Work copies are checked out of the cache into
<work>/src/ and patched there with `git apply` (outside every repository, as tools/vendor-xe.py does).

Steps (each records verdicts; the first failing step stops the build, build.json is always written):

  P0 preflight   lock and patch files, toolchain floors, host tools and venv modules at the locked versions; the static
                 LLVM of tools/build-llvm.py for the lock's `archive llvm` row is current (built when absent)
  P1 sources     fetch (only when the cache lacks the commit), commit and tree check, checkout into src/
  P2 patches     every patch `git apply --check` clean, then applied, in lock order; src/bigsurf/ injected (container
                 header, build id over the patched files, frontend library targets); patched-tree digest
  P3 libdrm      x86_64 cross build (meson cross file, Rosetta runs target binaries), --prefix=/opt/bigsurf-xe
                 installed through DESTDIR into root/ (pkg-config sysroot for the Mesa build)
  P4 host-clc    native mesa_clc + vtn_bindgen2 (Homebrew LLVM, SPIRV-LLVM-Translator), installed to host/
  P5 mesa        x86_64 cross build of ANV, the Intel noop drm-shim and libbigsurf_air2nir.dylib (with its x86_64
                 bigsurf-compile-air and bigsurf-bsn-tests, not staged) with -Dmesa-clc=system
  P6 stage       stage/lib dylibs with @rpath install names, ICD manifest with a relative library_path,
                 manifest.sha256 over stage/
  P7 audits      arch, minos, install names and dependencies, undefined-symbol census, ICD exports, the frontend
                 library's four bsn_* exports, the one build id in the ICD and the frontend library

The child environment is built from nothing (no SDKROOT, CPATH, LIBRARY_PATH or MACOSX_DEPLOYMENT_TARGET from the
caller); PATH is the venv, host/, the locked Homebrew kegs and the system directories.

Every build runs in the one fixed work directory <output's parent>/xe-userland.work (one build at a time), because
ld derives LC_UUID from the link command, which carries the libdrm path as an rpath (deleted at staging) and the
paths of the static archives: with a per-output work path, two builds differ in LC_UUID alone. The work path is
also mapped away with -ffile-prefix-map and ZERO_AR_DATE=1 is set, so two builds from the same inputs give
byte-identical dylibs (--compare adds T-REPRO). On success the work directory is renamed to <output>, on failure
to <output>.failed (build.json, logs and objects kept).

Never signs, installs, loads or runs a built library; nothing touches the Surface.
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
import time

ROOT = Path(__file__).resolve().parents[1]
USERLAND = ROOT / 'userspace/BigSurfXe'
LOCK = USERLAND / 'sources.lock'
PATCHES = USERLAND / 'patches'
CACHE = ROOT / 'build/src-cache'
VENV = ROOT / 'build/xe-userland-venv'
SOURCES = ('libdrm', 'mesa')
# Install prefix compiled into the target libraries (Mesa's DATADIR/SYSCONFDIR for drirc). It is never created
# on the build Mac: meson installs under <work>/root through DESTDIR, so no work path reaches a binary.
PREFIX = '/opt/bigsurf-xe'
WORK_NAME = 'xe-userland.work'
STEPS = ('P0', 'P1', 'P2', 'P3', 'P4', 'P5', 'P6', 'P7')
SYSTEM_PATH = ('/usr/bin', '/bin', '/usr/sbin', '/sbin')
HEX40 = re.compile(r'^[0-9a-f]{40}$')
HEX64 = re.compile(r'^[0-9a-f]{64}$')
STAGED_LIBS = ('libdrm.2.dylib', 'libvulkan_intel.dylib', 'libintel_noop_drm_shim.dylib', 'libbigsurf_air2nir.dylib')
# Mesa builds the AIR-to-NIR frontend alongside the ICD with the same build ID (#105).
# The frontend links Mesa's _libnir and libcompiler with static LLVM from tools/build-llvm.py.
# T-BSN-EXPORTS checks that only the frontend's C ABI is visible.
COMPILER = ROOT / 'userspace/SurfinAir'
FRONTEND_LIB = 'libbigsurf_air2nir.dylib'
FRONTEND_EXPORTS = ('_bsn_build_id', '_bsn_compile', '_bsn_free', '_bsn_link')
ICD_NAME = 'intel_icd.x86_64.json'
# Libraries a staged dylib may link: libSystem and the SDK libraries Mesa uses, plus our libdrm by @rpath.
# IOKit: NullMoth-Xe libdrm 0002-0005 reach the user client through IOKit when a sandbox denies the node.
ALLOWED_DEPS = ('/usr/lib/libSystem.B.dylib', '/usr/lib/libc++.1.dylib', '/usr/lib/libz.1.dylib',
                '/usr/lib/libexpat.1.dylib', '/System/Library/Frameworks/IOKit.framework/Versions/A/IOKit',
                '@rpath/libdrm.2.dylib')
# What the ICD of a --platforms macos build links besides: Mesa's Metal WSI (src/vulkan/meson.build names QuartzCore
# and Metal; Mesa patch 9010 adds IOSurface and CoreFoundation for the drawable's surface, and CoreGraphics, whose
# CGColorSpace symbols upstream leaves to flat-namespace lookup, which T-UNDEF refuses) and the Objective-C runtime
# its one Objective-C file, wsi_common_metal_layer.m, is compiled against.
WSI_ICD_DEPS = ('/System/Library/Frameworks/QuartzCore.framework/Versions/A/QuartzCore',
                '/System/Library/Frameworks/Metal.framework/Versions/A/Metal',
                '/System/Library/Frameworks/CoreGraphics.framework/Versions/A/CoreGraphics',
                '/System/Library/Frameworks/IOSurface.framework/Versions/A/IOSurface',
                '/System/Library/Frameworks/CoreFoundation.framework/Versions/A/CoreFoundation',
                '/usr/lib/libobjc.A.dylib')


def load_toolchain():
    """tools/toolchain.py (the shared floors of config/toolchain.json), loaded as the kext builders do."""
    import importlib.util
    spec = importlib.util.spec_from_file_location('bigsurf_toolchain', ROOT / 'tools/toolchain.py')
    module = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(module)
    return module


def llvm_dir(lock):
    """tools/build-llvm.py's output for the lock's llvm archive: build/llvm/<version>-<arch>."""
    version = re.search(r'/llvmorg-([0-9.]+)/', lock['archives']['llvm']['url']).group(1)
    return ROOT / 'build/llvm' / f'{version}-{lock["target"]["arch"]}'


def check_llvm(lock, directory, tool=ROOT / 'tools/build-llvm.py'):
    """The static LLVM prefix is current: its build passed with today's build-llvm.py for the locked archive and
    target, and every archive it recorded is there with its sha256."""
    directory = Path(directory)
    try:
        record = json.loads((directory / 'build.json').read_text())
    except (OSError, ValueError) as error:
        return verdict('T-LLVM', False, {'dir': str(directory), 'error': str(error)})
    lib = directory / 'prefix/lib'
    libraries = record.get('libraries') or {}
    stale = sorted(n for n, v in libraries.items() if not (lib / n).is_file() or sha256(lib / n) != v['sha256'])
    extra = sorted(p.name for p in lib.glob('libLLVM*.a') if p.name not in libraries) if lib.is_dir() else []
    ok = (record.get('pass') is True and record.get('tool_sha256') == sha256(tool)
          and record.get('archive') == lock['archives']['llvm'] and record.get('target') == lock['target']
          and bool(libraries) and not stale and not extra)
    return verdict('T-LLVM', ok, {'dir': str(directory), 'tool_sha256': record.get('tool_sha256'),
                                  'archive': record.get('archive'), 'libraries': len(libraries), 'stale': stale,
                                  'unrecorded': extra, 'libraries_total_bytes': record.get('libraries_total_bytes')})
ICD_EXPORTS = ('_vk_icdGetInstanceProcAddr', '_vk_icdNegotiateLoaderICDInterfaceVersion')

# Meson options follow WTL userland/BUILD.md steps 2-4 at the same commits.
LIBDRM_OPTIONS = ('-Dbuildtype=release', '-Dintel=disabled', '-Damdgpu=disabled', '-Dradeon=disabled',
                  '-Dnouveau=disabled', '-Dvmwgfx=disabled', '-Domap=disabled', '-Dexynos=disabled',
                  '-Dtegra=disabled', '-Detnaviv=disabled', '-Dcairo-tests=disabled', '-Dman-pages=disabled',
                  '-Dvalgrind=disabled', '-Dtests=false', '-Dinstall-test-programs=false')
HOST_CLC_OPTIONS = ('-Dbuildtype=release', '-Dmesa-clc=enabled', '-Dinstall-mesa-clc=true', '-Dllvm=enabled',
                    '-Dshared-llvm=enabled', '-Dvulkan-drivers=', '-Dgallium-drivers=', '-Dplatforms=',
                    '-Dopengl=false', '-Dgles1=disabled', '-Dgles2=disabled', '-Degl=disabled', '-Dglx=disabled',
                    '-Dglvnd=disabled', '-Dvulkan-layers=', '-Dtools=', '-Dbuild-tests=false', '-Dexpat=disabled',
                    '-Dzstd=disabled', '-Dlibunwind=disabled', '-Dlmsensors=disabled', '-Dvalgrind=disabled',
                    '-Dxlib-lease=disabled', '-Dgallium-rusticl=false')
MESA_OPTIONS = ('-Dbuildtype=release', '-Db_ndebug=true', '-Dvulkan-drivers=intel', '-Dgallium-drivers=',
                '-Dplatforms=', '-Dtools=drm-shim', '-Dllvm=disabled', '-Dmesa-clc=system',
                '-Dprecomp-compiler=auto', '-Dopengl=false', '-Dgles1=disabled', '-Dgles2=disabled',
                '-Degl=disabled', '-Dglx=disabled', '-Dglvnd=disabled', '-Dgbm=disabled', '-Dvulkan-layers=',
                '-Dbuild-tests=false', '-Dexpat=enabled', '-Dzstd=disabled', '-Dlibunwind=disabled',
                '-Dlmsensors=disabled', '-Dvalgrind=disabled', '-Dxlib-lease=disabled', '-Dgallium-rusticl=false',
                '-Dvideo-codecs=')
# Video builds select Mesa decoders with --video-codecs (#112). The default
# graphics build leaves the codec list empty.
VIDEO_CODECS = ('h264dec', 'h265dec', 'av1dec', 'vp9dec')
# --platforms (#1037): Mesa's -Dplatforms for a separate build whose ICD gives Vulkan applications a window surface
# (VK_EXT_metal_surface over a CAMetalLayer, Mesa's src/vulkan/wsi/wsi_common_metal.c with patch 9010). The default
# stays empty: the ICD inside the Metal plugin presents nothing itself, and its dependencies stay ALLOWED_DEPS, without
# QuartzCore and Metal in a library that the Metal driver loads.
PLATFORMS = ('macos',)


def mesa_options(video_codecs='', platforms=''):
    codecs = [c for c in (video_codecs or '').split(',') if c]
    if any(c not in VIDEO_CODECS for c in codecs) or len(set(codecs)) != len(codecs):
        raise ValueError(f'--video-codecs takes a subset of {",".join(VIDEO_CODECS)}')
    options = tuple('-Dplatforms=' + (platforms or '') if o == '-Dplatforms=' else o for o in MESA_OPTIONS[:-1])
    return options + ('-Dvideo-codecs=' + ','.join(codecs),)


# The SDK's expat (WTL BUILD.md "Deviations"): with -Dexpat=disabled libintel_decoder_gen.a is empty and Apple ar
# refuses it.
EXPAT_PC = 'Name: expat\nDescription: expat from the macOS SDK\nVersion: {version}\nLibs: -lexpat\nCflags:\n'


class StepFailed(Exception):
    """A step's verdicts failed or its input was unusable; the build stops before the next step."""


def sha256(path):
    hasher = hashlib.sha256()
    with Path(path).open('rb') as stream:
        for block in iter(lambda: stream.read(1024 * 1024), b''):
            hasher.update(block)
    return hasher.hexdigest()


def verdict(check, passed, details=None):
    return {'check': check, 'pass': bool(passed), 'details': details if details is not None else {}}


# ---------------------------------------------------------------- sources.lock

def parse_lock(text):
    """sources.lock: tab-separated rows, '#' comments.

      source  <name>  <https url>  <commit 40 hex>  <tree 40 hex>
      patch   <source>  <file under patches/<source>/>  <sha256>  <provenance>
      tool    <name>  <version>  <path>
      python  <distribution>  <version>
      target  <key>  <value>
      archive <name>  <https url>  <sha256>   (release tarballs built by their own tool, e.g. tools/build-llvm.py)

    Raises ValueError on any malformed, duplicate or missing row. Patch order is row order."""
    lock = {'sources': {}, 'patches': {name: [] for name in SOURCES}, 'tools': {}, 'python': {}, 'target': {},
            'archives': {}}
    widths = {'source': 5, 'patch': 5, 'tool': 4, 'python': 3, 'target': 3, 'archive': 4}
    for number, line in enumerate(text.splitlines(), start=1):
        if not line.strip() or line.startswith('#'):
            continue
        cols = line.split('\t')
        kind = cols[0]
        if kind not in widths or len(cols) != widths[kind] or any(not c for c in cols):
            raise ValueError(f'sources.lock:{number}: malformed row {line!r}')
        if kind == 'source':
            _, name, url, commit, tree = cols
            if name not in SOURCES or name in lock['sources']:
                raise ValueError(f'sources.lock:{number}: unknown or duplicate source {name}')
            if not url.startswith('https://'):
                raise ValueError(f'sources.lock:{number}: source url must be https: {url}')
            if not HEX40.match(commit) or not HEX40.match(tree):
                raise ValueError(f'sources.lock:{number}: commit and tree must be full 40-hex SHAs')
            lock['sources'][name] = {'name': name, 'url': url, 'commit': commit, 'tree': tree}
        elif kind == 'patch':
            _, source, name, digest, provenance = cols
            if source not in SOURCES or '/' in name or not name.endswith('.patch') or not HEX64.match(digest):
                raise ValueError(f'sources.lock:{number}: bad patch row {line!r}')
            if any(p['file'] == name for p in lock['patches'][source]):
                raise ValueError(f'sources.lock:{number}: duplicate patch {name}')
            lock['patches'][source].append({'source': source, 'file': name, 'sha256': digest,
                                            'provenance': provenance})
        elif kind == 'archive':
            _, name, url, digest = cols
            if name in lock['archives'] or not url.startswith('https://') or not HEX64.match(digest):
                raise ValueError(f'sources.lock:{number}: bad or duplicate archive row {line!r}')
            lock['archives'][name] = {'name': name, 'url': url, 'sha256': digest}
        else:
            table = {'tool': 'tools', 'python': 'python', 'target': 'target'}[kind]
            if cols[1] in lock[table]:
                raise ValueError(f'sources.lock:{number}: duplicate {kind} {cols[1]}')
            lock[table][cols[1]] = cols[2] if kind != 'tool' else {'version': cols[2], 'path': cols[3]}
    missing = [name for name in SOURCES if name not in lock['sources']]
    if missing:
        raise ValueError(f'sources.lock: missing source rows {missing}')
    for key in ('arch', 'macos-min', 'sdk'):
        if key not in lock['target']:
            raise ValueError(f'sources.lock: missing target {key}')
    return lock


def check_patch_files(lock, patches_dir):
    """Every locked patch exists with its hash, and patches/<source>/ holds no unlisted file."""
    results = []
    for source in SOURCES:
        rows = lock['patches'][source]
        directory = Path(patches_dir) / source
        present = sorted(p.name for p in directory.iterdir() if p.is_file() and p.name != '.DS_Store') \
            if directory.is_dir() else []
        listed = [row['file'] for row in rows]
        for row in rows:
            path = directory / row['file']
            got = sha256(path) if path.is_file() else None
            results.append(verdict('T-PATCH-HASH', got == row['sha256'],
                                   {'patch': f'{source}/{row["file"]}', 'expected': row['sha256'], 'got': got,
                                    'provenance': row['provenance']}))
        unlisted = sorted(set(present) - set(listed))
        results.append(verdict('T-PATCH-SET', not unlisted, {'source': source, 'unlisted': unlisted,
                                                             'count': len(listed)}))
    return results


# ---------------------------------------------------------------- git (cache, checkout, apply)

def git_argv(*args, allow_file=False):
    # No repository hooks, no submodules; the local-file transport only for the host tests' fake remotes.
    return ['git', '-c', 'core.hooksPath=/dev/null', '-c', 'protocol.file.allow=' + ('always' if allow_file else 'never'),
            '-c', 'submodule.recurse=false', '-c', 'core.autocrlf=false', *args]


def git_env(ceiling):
    env = {k: v for k, v in os.environ.items() if not k.startswith('GIT_')}
    env['GIT_CONFIG_NOSYSTEM'] = '1'
    env['GIT_CONFIG_GLOBAL'] = os.devnull
    env['GIT_CEILING_DIRECTORIES'] = str(ceiling)
    env['GIT_TERMINAL_PROMPT'] = '0'
    return env


def git(args, *, cwd=None, env=None, allow_file=False, check=True, url=None):
    result = subprocess.run(git_argv(*args, allow_file=allow_file), cwd=cwd, env=env, capture_output=True)
    if check and result.returncode != 0:
        raise StepFailed(f'git {" ".join(args[:3])}: exit {result.returncode}: '
                         f'{result.stderr.decode(errors="replace").strip()[-1500:]}')
    return result


def fetch_source(row, cache, *, allow_file=False, url=None):
    """Make sure <cache>/<name>.git holds the pinned commit (fetched by full SHA, depth 1) and that commit and tree
    match the lock. Returns {repo, fetched, commit, tree}."""
    cache = Path(cache)
    cache.mkdir(parents=True, exist_ok=True)
    repo = cache / (row['name'] + '.git')
    env = git_env(cache)
    if not (repo / 'HEAD').is_file():
        git(['init', '-q', '--bare', str(repo)], env=env)
    have = git(['--git-dir', str(repo), 'cat-file', '-e', row['commit'] + '^{commit}'], env=env, check=False)
    fetched = False
    if have.returncode != 0:
        git(['--git-dir', str(repo), 'fetch', '-q', '--depth', '1', '--no-tags', url or row['url'],
             f'+{row["commit"]}:refs/pinned/{row["commit"]}'], env=env, allow_file=allow_file)
        fetched = True
    commit = git(['--git-dir', str(repo), 'rev-parse', '--verify', row['commit'] + '^{commit}'],
                 env=env).stdout.decode().strip()
    tree = git(['--git-dir', str(repo), 'rev-parse', '--verify', row['commit'] + '^{tree}'],
               env=env).stdout.decode().strip()
    return {'repo': str(repo), 'fetched': fetched, 'commit': commit, 'tree': tree}


def checkout_source(repo, commit, dest, scratch):
    """Check the commit's tree out into the new directory dest through a private index, then confirm the work copy
    equals that index (diff-files), so dest is exactly the tree. dest gets no .git."""
    dest, scratch = Path(dest), Path(scratch)
    if dest.exists():
        raise StepFailed(f'checkout destination exists: {dest}')
    dest.mkdir(parents=True)
    scratch.mkdir(parents=True, exist_ok=True)
    env = git_env(dest.parent)
    env['GIT_INDEX_FILE'] = str(scratch / (dest.name + '.index'))
    base = ['--git-dir', str(repo), '--work-tree', str(dest)]
    git(base + ['read-tree', commit], env=env)
    git(base + ['checkout-index', '-a', '-f'], env=env, cwd=dest)
    git(base + ['update-index', '-q', '--refresh'], env=env, cwd=dest, check=False)
    clean = git(base + ['diff-files', '--quiet'], env=env, cwd=dest, check=False)
    if clean.returncode != 0:
        raise StepFailed(f'checkout of {commit} into {dest} differs from its tree')


def patch_targets(data):
    return sorted(set(re.findall(rb'^diff --git a/(\S+) b/\S+$', data, re.M)))


def apply_series(tree, rows, patches_dir, scratch):
    """git apply --check then git apply each patch in order in tree (outside every repository: the ceiling is the
    tree's parent). Returns verdicts; raises StepFailed at the first patch that does not apply cleanly."""
    tree, scratch = Path(tree), Path(scratch)
    scratch.mkdir(parents=True, exist_ok=True)
    env = git_env(tree.parent)
    results = []
    for row in rows:
        source = Path(patches_dir) / row['source'] / row['file']
        data = source.read_bytes()
        if hashlib.sha256(data).hexdigest() != row['sha256']:
            results.append(verdict('T-PATCH-APPLY', False, {'patch': f'{row["source"]}/{row["file"]}',
                                                            'error': 'sha256 differs from sources.lock'}))
            raise PatchFailed(results)
        staged = scratch / row['file']
        staged.write_bytes(data)
        details = {'patch': f'{row["source"]}/{row["file"]}', 'sha256': row['sha256'],
                   'files': [t.decode() for t in patch_targets(data)]}
        for mode in (['--check'], []):
            result = subprocess.run(git_argv('apply', '--whitespace=nowarn', *mode, str(staged)), cwd=tree, env=env,
                                    capture_output=True, text=True)
            if result.returncode != 0:
                details['error'] = result.stderr.strip()[-3000:]
                details['stage'] = 'check' if mode else 'apply'
                results.append(verdict('T-PATCH-APPLY', False, details))
                raise PatchFailed(results)
        results.append(verdict('T-PATCH-APPLY', True, details))
    return results


class PatchFailed(StepFailed):
    def __init__(self, results):
        super().__init__(f'patch {results[-1]["details"]["patch"]} does not apply')
        self.results = results


def tree_digest(tree):
    """sha256 over (relative path, mode bit x, content sha256) of every regular file and symlink, sorted."""
    tree = Path(tree)
    hasher = hashlib.sha256()
    count = 0
    for path in sorted(tree.rglob('*')):
        rel = path.relative_to(tree).as_posix()
        if path.is_symlink():
            hasher.update(b'l\0' + rel.encode() + b'\0' + os.readlink(path).encode() + b'\n')
        elif path.is_file():
            mode = b'x' if os.access(path, os.X_OK) else b'-'
            hasher.update(b'f\0' + rel.encode() + b'\0' + mode + bytes.fromhex(sha256(path)) + b'\n')
        else:
            continue
        count += 1
    return hasher.hexdigest(), count


# ---------------------------------------------------------------- host tools

# Homebrew formulae (OD3), each locked as <opt path> at the Cellar version the opt link resolves to. The binary (or
# pkg-config file) must exist; its own --version line is recorded, not compared (formats differ per tool).
TOOL_BINARIES = {'meson': 'bin/meson', 'ninja': 'bin/ninja', 'pkgconf': 'bin/pkg-config',
                 'llvm': 'bin/llvm-config', 'glslang': 'bin/glslangValidator', 'spirv-tools': 'bin/spirv-val',
                 'spirv-llvm-translator': 'lib/pkgconfig/LLVMSPIRVLib.pc'}
# Tools whose bin/ goes on the child PATH. llvm stays off it (keg-only; its clang must never shadow Xcode's).
PATH_TOOLS = ('meson', 'ninja', 'pkgconf', 'glslang', 'spirv-tools')
# pkg-config directories of the native host-clc build (nothing else of Homebrew is visible to it).
HOST_PKG_TOOLS = ('spirv-llvm-translator', 'spirv-tools', 'llvm')


def cellar_version(opt):
    """/opt/homebrew/opt/<formula> -> ../Cellar/<formula>/<version>: the version, or None if not a Cellar keg."""
    resolved = Path(opt).resolve()
    return resolved.name if resolved.parent.parent.name == 'Cellar' and resolved.is_dir() else None


def probe_tool(name, prefix, env):
    """(version, details) for a locked Homebrew formula."""
    path = Path(prefix) / TOOL_BINARIES[name]
    if not path.is_file():
        return None, {'error': f'missing {path}'}
    details = {'path': str(path), 'keg': str(Path(prefix).resolve())}
    if path.suffix == '.pc':
        match = re.search(r'^Version:\s*(\S+)', path.read_text(), re.M)
        details['reports'] = match.group(1) if match else None
    else:
        result = subprocess.run([str(path), '--version'], env=env, capture_output=True, text=True)
        details['reports'] = ((result.stdout + result.stderr).strip().splitlines() or [''])[0]
    return cellar_version(prefix), details


def check_tools(lock, env, probe=probe_tool):
    results = []
    for name in sorted(lock['tools']):
        if name not in TOOL_BINARIES:
            results.append(verdict('T-TOOL', False, {'tool': name, 'error': 'no probe for this tool'}))
            continue
        want = lock['tools'][name]
        got, where = probe(name, want['path'], env)
        results.append(verdict('T-TOOL', got == want['version'], {'tool': name, 'expected': want['version'],
                                                                  'got': got, 'probe': where}))
    for name in TOOL_BINARIES:
        if name not in lock['tools']:
            results.append(verdict('T-TOOL', False, {'tool': name, 'error': 'not locked'}))
    return results


def check_python(lock, venv):
    python = Path(venv) / 'bin/python3'
    if not python.is_file():
        return [verdict('T-PYTHON', False, {'error': f'venv missing: {venv}'})]
    names = sorted(lock['python'])
    script = 'import importlib.metadata as m, json, sys\nprint(json.dumps({n: m.version(n) for n in sys.argv[1:]}))'
    result = subprocess.run([str(python), '-I', '-c', script, *names], capture_output=True, text=True)
    if result.returncode != 0:
        return [verdict('T-PYTHON', False, {'error': result.stderr.strip()[-1000:]})]
    got = json.loads(result.stdout)
    return [verdict('T-PYTHON', got.get(n) == lock['python'][n], {'module': n, 'expected': lock['python'][n],
                                                                  'got': got.get(n)}) for n in names]


# ---------------------------------------------------------------- Mach-O audits

def parse_otool_l(text):
    """otool -L of one dylib: (install name, [dependencies])."""
    lines = [l.strip() for l in text.splitlines()[1:] if l.strip()]
    names = [l.split(' (')[0] for l in lines]
    return (names[0] if names else None), names[1:]


def undefined_census(nm_text):
    """nm -m -u output: counts by library and the 'dynamically looked up' (flat namespace) names."""
    by_library = {}
    flat = []
    weak = 0
    for line in nm_text.splitlines():
        line = line.strip()
        if not line:
            continue
        if 'dynamically looked up' in line:
            flat.append(line.split()[-3] if line.endswith('(dynamically looked up)') else line)
            continue
        match = re.search(r'\(from ([^)]+)\)', line)
        library = match.group(1) if match else '?'
        by_library[library] = by_library.get(library, 0) + 1
        if 'weak' in line:
            weak += 1
    return {'total': sum(by_library.values()) + len(flat), 'by_library': dict(sorted(by_library.items())),
            'flat_namespace': len(flat), 'flat_examples': flat[:20], 'weak': weak}


def parse_minos(otool_l_text):
    """otool -l: (minos, sdk) from LC_BUILD_VERSION (or LC_VERSION_MIN_MACOSX)."""
    minos = re.search(r'^\s*minos (\S+)', otool_l_text, re.M) or \
        re.search(r'cmd LC_VERSION_MIN_MACOSX\n\s*cmdsize \d+\n\s*version (\S+)', otool_l_text)
    sdk = re.search(r'^\s*sdk (\S+)', otool_l_text, re.M)
    return (minos.group(1) if minos else None), (sdk.group(1) if sdk else None)


def rpaths(otool_l_text):
    return re.findall(r'cmd LC_RPATH\n\s*cmdsize \d+\n\s*path (\S+)', otool_l_text)


def rewrite_icd(manifest_text, library_name):
    """Mesa's ICD manifest with library_path relative to the manifest (stage/share/vulkan/icd.d -> stage/lib)."""
    data = json.loads(manifest_text)
    if 'ICD' not in data or 'library_path' not in data['ICD']:
        raise ValueError('ICD manifest has no ICD.library_path')
    data['ICD']['library_path'] = '../../../lib/' + library_name
    return json.dumps(data, indent=4, sort_keys=True) + '\n'


def meson_str(value):
    """A meson machine-file string literal (single quotes only)."""
    return "'" + str(value).replace('\\', '\\\\').replace("'", "\\'") + "'"


# ---------------------------------------------------------------- build

class Build:
    def __init__(self, args, *, lock_path=LOCK, patches_dir=PATCHES, cache=CACHE, venv=VENV, allow_file=False,
                 tool_probe=probe_tool, url_overrides=None):
        self.args = args
        self.output = Path(args.output).absolute()
        self.work = self.output.parent / WORK_NAME
        self.failed_dir = self.output.parent / (self.output.name + '.failed')
        self.lock_path, self.patches_dir, self.cache, self.venv = Path(lock_path), Path(patches_dir), Path(cache), \
            Path(venv)
        self.allow_file = allow_file
        self.tool_probe = tool_probe
        self.url_overrides = url_overrides or {}       # host tests only: fake remotes for the locked commits
        self.verdicts, self.steps, self.commands = [], [], []
        self.lock = None
        self.facts = {}
        self.sources = {}
        self.patched = {}
        self.input_digest = None
        self.env = None
        self.artifacts = {}
        self.audit = {}
        self.warnings = {}
        self.llvm, self.llvm_prefix, self.build_id = None, None, None

    def log(self, message):
        print(message, flush=True)

    def add(self, results):
        self.verdicts.extend(results)
        return results

    def require(self, results, step):
        failed = sorted({r['check'] for r in results if not r['pass']})
        if failed:
            raise StepFailed(f'{step}: failed {failed}')

    def run(self, argv, *, log, cwd=None, env=None):
        argv = [str(a) for a in argv]
        self.commands.append({'log': log, 'cwd': str(cwd or self.work), 'argv': argv})
        path = self.work / 'logs' / (log + '.log')
        path.parent.mkdir(parents=True, exist_ok=True)
        started = time.monotonic()
        with path.open('w') as stream:
            stream.write('$ ' + ' '.join(argv) + '\n')
            stream.flush()
            result = subprocess.run(argv, cwd=cwd or self.work, env=env or self.env, stdout=stream,
                                    stderr=subprocess.STDOUT)
            stream.write(f'--- exit {result.returncode} ({time.monotonic() - started:.1f} s)\n')
        if result.returncode != 0:
            tail = path.read_text(errors='replace').splitlines()[-40:]
            raise StepFailed(f'{log}: exit {result.returncode}; log {path}:\n' + '\n'.join(tail))
        return path

    def capture(self, argv):
        return subprocess.run([str(a) for a in argv], env=self.env, capture_output=True, text=True, check=True).stdout

    # ------------------------------------------------------------ P0

    def p0_preflight(self):
        try:
            self.lock = parse_lock(self.lock_path.read_text())
        except (OSError, ValueError) as error:
            self.add([verdict('T-LOCK', False, {'error': str(error)})])
            raise StepFailed(f'sources.lock: {error}')
        self.add([verdict('T-LOCK', True, {'path': str(self.lock_path), 'sha256': sha256(self.lock_path)})])
        self.require(self.add(check_patch_files(self.lock, self.patches_dir)), 'P0 patches')
        self.env = self.child_env()
        self.require(self.add(self.check_xcode()), 'P0 xcode')
        self.require(self.add(check_tools(self.lock, self.env, self.tool_probe)), 'P0 tools')
        self.require(self.add(check_python(self.lock, self.venv)), 'P0 python')
        self.require(self.add([self.ensure_llvm()]), 'P0 llvm')
        self.compute_input_digest()

    def ensure_llvm(self):
        """Reuses tools/build-llvm.py's prefix when it is current; builds it when absent. A stale prefix is not
        replaced here (remove it, or rebuild it with build-llvm.py)."""
        directory = llvm_dir(self.lock)
        if not directory.exists():
            self.run([sys.executable, '-I', ROOT / 'tools/build-llvm.py', '--developer-dir', self.args.developer_dir,
                      '--output', directory, '--jobs', str(self.args.jobs or 6)], log='llvm', env=dict(self.env))
        result = check_llvm(self.lock, directory)
        self.llvm = json.loads((directory / 'build.json').read_text()) if result['pass'] else None
        self.llvm_prefix = directory / 'prefix'
        return result

    def child_env(self):
        """A fresh environment: nothing of the caller's compiler, SDK or library variables survives."""
        developer = Path(self.args.developer_dir).resolve()
        tools = [str(Path(self.lock['tools'][n]['path']) / 'bin') for n in PATH_TOOLS if n in self.lock['tools']]
        path = [str(self.venv / 'bin'), str(self.work / 'host/bin'), *tools, *SYSTEM_PATH]
        env = {'PATH': ':'.join(path), 'HOME': os.environ.get('HOME', '/var/empty'), 'LANG': 'C', 'LC_ALL': 'C',
               'TMPDIR': str(self.work / 'tmp'), 'DEVELOPER_DIR': str(developer), 'ZERO_AR_DATE': '1',
               'PYTHONDONTWRITEBYTECODE': '1', 'USER': os.environ.get('USER', 'build')}
        return env

    def check_xcode(self):
        """T-XCODE (#864 R5a): any developer directory (Xcode or the Command Line Tools) that meets the config/toolchain.json
        'xe' profile (Apple clang and macOS SDK floors); the exact facts are recorded. xcode is null for the CLT."""
        developer = Path(self.args.developer_dir).resolve()
        try:
            found = load_toolchain().facts(developer)[1]
            reason = load_toolchain().check(found, json.loads((ROOT / 'config/toolchain.json').read_text())['xe'])
            if reason:
                return [verdict('T-XCODE', False, {'error': f'toolchain refused ({developer}): {reason}'})]
            xcode = (self.capture(['/usr/bin/xcodebuild', '-version']).splitlines()
                     if (developer / 'usr/bin/xcodebuild').is_file() else [])
            sdk_version, sdk_path, clang = found['sdk_version'], found['sdk_path'], found['clang']
            tools = {name: self.capture(['/usr/bin/xcrun', '-f', name]).strip()
                     for name in ('clang', 'clang++', 'ar', 'ranlib', 'strip', 'nm', 'otool', 'lipo', 'vtool',
                                  'install_name_tool')}
        except Exception as error:
            return [verdict('T-XCODE', False, {'error': str(error)})]
        expat = Path(sdk_path) / 'usr/include/expat.h'
        expat_version = None
        if expat.is_file():
            parts = {k: v for k, v in re.findall(r'#define XML_(MAJOR|MINOR|MICRO)_VERSION (\d+)', expat.read_text())}
            expat_version = '.'.join(parts.get(k, '0') for k in ('MAJOR', 'MINOR', 'MICRO'))
        self.facts = {'xcode': xcode[0].strip() if xcode else None,
                      'xcode_build': xcode[1].strip() if len(xcode) > 1 else None, 'developer_dir': str(developer),
                      'sdk_version': sdk_version, 'sdk_path': sdk_path, 'clang': clang, 'tools': tools,
                      'sdk_expat': expat_version, 'macos_min': self.lock['target']['macos-min'],
                      'arch': self.lock['target']['arch']}
        target = self.lock['target']
        ok = (expat_version is not None and target['arch'] == 'x86_64'
              and tuple(int(x) for x in target['macos-min'].split('.')) >= (14, 4))
        return [verdict('T-XCODE', ok, {k: v for k, v in self.facts.items() if k != 'tools'})]

    def compute_input_digest(self):
        names = {'tools/build-xe-userland.py': sha256(Path(__file__)), 'sources.lock': sha256(self.lock_path)}
        for source in SOURCES:
            for row in self.lock['patches'][source]:
                names[f'patches/{source}/{row["file"]}'] = row['sha256']
        for path in [COMPILER / 'bsn_build.py', *sorted((COMPILER / 'frontend').rglob('*'))]:
            if path.is_file() and '__pycache__' not in path.parts:
                names[path.relative_to(ROOT).as_posix()] = sha256(path)
        identity = {'xcode': self.facts.get('xcode'), 'xcode_build': self.facts.get('xcode_build'),
                    'clang': self.facts.get('clang'), 'sdk_version': self.facts.get('sdk_version'),
                    'sources': {n: [r['commit'], r['tree']] for n, r in self.lock['sources'].items()},
                    'tools': self.lock['tools'], 'python': self.lock['python'], 'target': self.lock['target'],
                    'llvm': {'archive': self.lock['archives']['llvm'], 'tool_sha256': self.llvm['tool_sha256'],
                             'libraries': {n: v['sha256'] for n, v in sorted(self.llvm['libraries'].items())}}}
        if self.args.video_codecs:
            identity['video_codecs'] = self.args.video_codecs
        if self.args.platforms:
            identity['platforms'] = self.args.platforms
        hasher = hashlib.sha256()
        for name in sorted(names):
            hasher.update(name.encode() + b'\0' + bytes.fromhex(names[name]))
        hasher.update(json.dumps(identity, sort_keys=True).encode())
        self.input_files, self.identity = names, identity
        self.input_digest = hasher.hexdigest()

    # ------------------------------------------------------------ P1, P2

    def p1_sources(self):
        results = []
        for name in SOURCES:
            row = self.lock['sources'][name]
            try:
                got = fetch_source(row, self.cache, allow_file=self.allow_file, url=self.url_overrides.get(name))
            except StepFailed as error:
                results.append(verdict('T-SOURCE', False, {'source': name, 'error': str(error)}))
                break
            ok = got['commit'] == row['commit'] and got['tree'] == row['tree']
            results.append(verdict('T-SOURCE', ok, {'source': name, 'url': row['url'], **got,
                                                    'expected_tree': row['tree']}))
            if ok:
                checkout_source(got['repo'], row['commit'], self.work / 'src' / name, self.work / 'tmp')
                self.sources[name] = got
        self.require(self.add(results), 'P1 sources')

    def p2_patches(self):
        for name in SOURCES:
            tree = self.work / 'src' / name
            try:
                self.add(apply_series(tree, self.lock['patches'][name], self.patches_dir,
                                      self.work / 'tmp/patches' / name))
            except PatchFailed as error:
                self.add(error.results)
                raise
            if name == 'mesa':
                self.inject_frontend(tree)
            digest, count = tree_digest(tree)
            self.patched[name] = {'tree_sha256': digest, 'files': count,
                                  'patches': len(self.lock['patches'][name])}
        self.add([verdict('T-PATCHED-TREE', True, self.patched)])

    def inject_frontend(self, tree):
        """src/bigsurf/ in the patched Mesa tree: the container header and the build identity (bsn_build.py, over every
        file the series and this step change, so the ICD and the frontend library name one build), and the meson
        targets of the frontend library, its census CLI and host tests against the static LLVM. Built only where ANV
        is (not in the host mesa_clc build of the same tree)."""
        bsn = runpy.run_path(str(COMPILER / 'bsn_build.py'))
        main_meson = tree / 'meson.build'
        entry = "subdir('src/bigsurf')"
        if entry not in main_meson.read_text():
            main_meson.write_text(main_meson.read_text() + '\n' + entry + '\n')
        patched = {t.decode() for row in self.lock['patches']['mesa']
                   for t in patch_targets((self.patches_dir / 'mesa' / row['file']).read_bytes())} | {'meson.build'}
        self.build_id = bsn['write_identity'](tree, self.lock['sources']['mesa']['commit'], sorted(patched))
        prefix = self.llvm_prefix
        archives = sorted(str(p) for p in (prefix / 'lib').glob('libLLVM*.a'))
        (tree / 'src/bigsurf/bsn.exports').write_text(''.join(e + '\n' for e in FRONTEND_EXPORTS))
        quote = lambda items: '[' + ', '.join(meson_str(i) for i in items) + ']'
        targets = bsn['frontend_targets'](
            llvm='bsn_llvm', cpp_args=('-std=c++17', '-DNDEBUG', f'-ffile-prefix-map={ROOT}=.',
                                       f'-ffile-prefix-map={prefix}=llvm'),
            library_link_args=('-Wl,-dead_strip', '-Wl,-x',
                               '-Wl,-exported_symbols_list,' + str(tree / 'src/bigsurf/bsn.exports')),
            install=True)
        (tree / 'src/bigsurf/meson.build').write_text(
            '# Generated by tools/build-xe-userland.py (#105 N6.2).\nif with_intel_vk\n'
            f"bsn_llvm = declare_dependency(compile_args: ['-isystem', {meson_str(str(prefix / 'include'))}],\n"
            f'  link_args: {quote(archives)})\n' + targets + 'endif\n')
        self.add([verdict('T-FRONTEND-TREE', True, {'build_id': self.build_id, 'identity_files': sorted(patched),
                                                    'llvm_archives': len(archives)})])

    # ------------------------------------------------------------ meson files

    def target_flags(self):
        sdk = self.facts['sdk_path']
        minimum = '-mmacosx-version-min=' + self.lock['target']['macos-min']
        prefix_map = f'-ffile-prefix-map={self.work}=.'
        return [minimum, '-isysroot', sdk, prefix_map], [minimum, '-isysroot', sdk]

    def write_meson_files(self):
        tools = self.facts['tools']
        brew = Path(self.lock['tools']['pkgconf']['path'])
        quote = lambda items: '[' + ', '.join(meson_str(i) for i in items) + ']'
        cflags, ldflags = self.target_flags()
        arch = self.lock['target']['arch']
        cross = [
            '[binaries]',
            f'c = {quote([tools["clang"], "-arch", arch])}',
            f'cpp = {quote([tools["clang++"], "-arch", arch])}',
            f'objc = {quote([tools["clang"], "-arch", arch])}',
            f'ar = {meson_str(tools["ar"])}', f'ranlib = {meson_str(tools["ranlib"])}',
            f'strip = {meson_str(tools["strip"])}', f'pkg-config = {meson_str(str(brew / "bin/pkg-config"))}',
            "cmake = 'false'", "llvm-config = 'false'",
            '[properties]', 'needs_exe_wrapper = false',      # Rosetta runs the x86_64 target binaries
            f'pkg_config_libdir = {quote([self.installed / "lib/pkgconfig", self.work / "sdk-pc"])}',
            f'sys_root = {meson_str(str(self.work / "root"))}',
            '[built-in options]',
            f'c_args = {quote(cflags)}', f'cpp_args = {quote(cflags)}', f'objc_args = {quote(cflags)}',
            f'c_link_args = {quote(ldflags)}', f'cpp_link_args = {quote(ldflags)}',
            f'objc_link_args = {quote(ldflags)}',
            '[host_machine]', "system = 'darwin'", "subsystem = 'macos'", "kernel = 'xnu'",
            f"cpu_family = '{arch}'", f"cpu = '{arch}'", "endian = 'little'",
        ]
        sdk = self.facts['sdk_path']
        native_flags = ['-isysroot', sdk, f'-ffile-prefix-map={self.work}=.']
        llvm = Path(self.lock['tools']['llvm']['path'])
        native = lambda llvm_config: [
            '[binaries]', f'c = {quote([tools["clang"]])}', f'cpp = {quote([tools["clang++"]])}',
            f'objc = {quote([tools["clang"]])}', f'ar = {meson_str(tools["ar"])}',
            f'strip = {meson_str(tools["strip"])}', f'pkg-config = {meson_str(str(brew / "bin/pkg-config"))}',
            "cmake = 'false'", f'llvm-config = {meson_str(llvm_config)}',
            '[built-in options]', f'c_args = {quote(native_flags)}', f'cpp_args = {quote(native_flags)}',
            f'objc_args = {quote(native_flags)}', f'c_link_args = {quote(["-isysroot", sdk])}',
            f'cpp_link_args = {quote(["-isysroot", sdk, "-Wl,-rpath," + str(llvm / "lib")])}',
        ]
        meson = self.work / 'meson'
        meson.mkdir(parents=True, exist_ok=True)
        (meson / 'cross-x86_64.ini').write_text('\n'.join(cross) + '\n')
        (meson / 'native.ini').write_text('\n'.join(native('false')) + '\n')
        (meson / 'native-llvm.ini').write_text('\n'.join(native(str(llvm / 'bin/llvm-config'))) + '\n')
        (self.work / 'sdk-pc').mkdir(exist_ok=True)
        (self.work / 'sdk-pc/expat.pc').write_text(EXPAT_PC.format(version=self.facts['sdk_expat']))

    @property
    def installed(self):
        return self.work / ('root' + PREFIX)

    def meson_build(self, name, source, options, *, cross, prefix, env=None, destdir=None):
        build = self.work / 'build' / name
        files = ['--cross-file', self.work / 'meson/cross-x86_64.ini', '--native-file', self.work / 'meson/native.ini'] \
            if cross else ['--native-file', self.work / 'meson/native-llvm.ini']
        jobs = ['-j', str(self.args.jobs)] if self.args.jobs else []
        self.run(['meson', 'setup', build, source, *files, f'--prefix={prefix}', '--libdir=lib', *options],
                 log=f'{name}-setup', env=env)
        log = self.run(['ninja', '-C', build, *jobs], log=f'{name}-ninja', env=env)
        dest = ['--destdir', destdir] if destdir else []
        self.run(['meson', 'install', '-C', build, '--no-rebuild', '--quiet', *dest], log=f'{name}-install', env=env)
        text = log.read_text(errors='replace')
        self.warnings[name] = len(re.findall(r'^\S.*: warning: ', text, re.M))

    # ------------------------------------------------------------ P3-P5

    def p3_libdrm(self):
        self.write_meson_files()
        self.meson_build('libdrm', self.work / 'src/libdrm', LIBDRM_OPTIONS, cross=True, prefix=PREFIX,
                         destdir=self.work / 'root')

    def p4_host_clc(self):
        env = dict(self.env)
        dirs = [Path(self.lock['tools'][n]['path']) / 'lib/pkgconfig' for n in HOST_PKG_TOOLS]
        env['PKG_CONFIG_LIBDIR'] = ':'.join(str(d) for d in dirs)
        self.meson_build('host-clc', self.work / 'src/mesa', HOST_CLC_OPTIONS, cross=False,
                         prefix=self.work / 'host', env=env)
        for tool in ('mesa_clc', 'vtn_bindgen2'):
            if not (self.work / 'host/bin' / tool).is_file():
                raise StepFailed(f'host-clc: {tool} not installed')
        self.run([self.work / 'host/bin/mesa_clc', '--help'], log='host-clc-mesa_clc-help')

    def p5_mesa(self):
        self.meson_build('mesa', self.work / 'src/mesa', mesa_options(self.args.video_codecs, self.args.platforms),
                         cross=True, prefix=PREFIX, destdir=self.work / 'root')

    # ------------------------------------------------------------ P6 stage

    def p6_stage(self):
        stage = self.work / 'stage'
        lib = stage / 'lib'
        lib.mkdir(parents=True)
        tools = self.facts['tools']
        prefix_lib = self.installed / 'lib'
        for name in STAGED_LIBS:
            source = prefix_lib / name
            if not source.is_file():
                raise StepFailed(f'stage: {source} missing after install')
            shutil.copyfile(source, lib / name)
            os.chmod(lib / name, 0o755)
        # Install names: meson install rewrites ids and in-project dependencies to absolute install paths.
        for name in STAGED_LIBS:
            path = lib / name
            text = self.capture([tools['otool'], '-L', path])
            _, deps = parse_otool_l(text)
            argv = [tools['install_name_tool'], '-id', '@rpath/' + name]
            for dep in deps:
                if dep.startswith((str(self.work), PREFIX + '/', '@rpath/')):
                    argv += ['-change', dep, '@rpath/' + Path(dep).name]
            for rpath in rpaths(self.capture([tools['otool'], '-l', path])):
                argv += ['-delete_rpath', rpath]
            self.run(argv + [path], log=f'stage-install-name-{name}')
        icd_dir = self.installed / 'share/vulkan/icd.d'
        manifests = sorted(icd_dir.glob('*.json')) if icd_dir.is_dir() else []
        if [m.name for m in manifests] != [ICD_NAME]:
            raise StepFailed(f'stage: expected {ICD_NAME} in {icd_dir}, found {[m.name for m in manifests]}')
        (stage / 'share/vulkan/icd.d').mkdir(parents=True)
        (stage / 'share/vulkan/icd.d' / ICD_NAME).write_text(
            rewrite_icd(manifests[0].read_text(), 'libvulkan_intel.dylib'))
        entries = []
        for path in sorted(p for p in stage.rglob('*') if p.is_file()):
            entries.append(f'{sha256(path)}  {path.relative_to(stage).as_posix()}')
        (self.work / 'manifest.sha256').write_text('\n'.join(entries) + '\n')
        self.artifacts = {'stage': 'stage', 'manifest': 'manifest.sha256',
                          'files': {p.relative_to(stage).as_posix(): {'sha256': sha256(p), 'bytes': p.stat().st_size}
                                    for p in sorted(stage.rglob('*')) if p.is_file()}}

    # ------------------------------------------------------------ P7 audits

    def p7_audits(self):
        tools = self.facts['tools']
        lib = self.work / 'stage/lib'
        results = []
        for name in STAGED_LIBS:
            path = lib / name
            archs = self.capture([tools['lipo'], '-archs', path]).split()
            load = self.capture([tools['otool'], '-l', path])
            minos, sdk = parse_minos(load)
            install_name, deps = parse_otool_l(self.capture([tools['otool'], '-L', path]))
            census = undefined_census(self.capture([tools['nm'], '-m', '-u', path]))
            signature = subprocess.run(['/usr/bin/codesign', '-d', str(path)], capture_output=True, text=True)
            facts = {'lib': name, 'archs': archs, 'minos': minos, 'sdk': sdk, 'install_name': install_name,
                     'deps': deps, 'rpaths': rpaths(load), 'undefined': census,
                     'signed': signature.returncode == 0}
            self.audit[name] = facts
            results.append(verdict('T-ARCH', archs == [self.lock['target']['arch']], {'lib': name, 'archs': archs}))
            results.append(verdict('T-MINOS', minos == self.lock['target']['macos-min'],
                                   {'lib': name, 'minos': minos, 'sdk': sdk}))
            allowed = ALLOWED_DEPS + (WSI_ICD_DEPS if self.args.platforms and name == 'libvulkan_intel.dylib' else ())
            bad = [d for d in deps if d not in allowed]
            results.append(verdict('T-INSTALL-NAMES', install_name == '@rpath/' + name and not bad
                                   and not facts['rpaths'], {'lib': name, 'install_name': install_name,
                                                              'deps': deps, 'not_allowed': bad,
                                                              'rpaths': facts['rpaths']}))
            # NullMoth-Xe Mesa 0007: entrypoint stubs replace flat-namespace weak imports.
            results.append(verdict('T-UNDEF', census['flat_namespace'] == 0,
                                   {'lib': name, **{k: v for k, v in census.items() if k != 'by_library'},
                                    'by_library': census['by_library']}))
            leaks = subprocess.run(['/usr/bin/grep', '-c', '-a', '-F', str(self.work), str(path)],
                                   capture_output=True, text=True)
            results.append(verdict('T-NO-WORK-PATH', leaks.stdout.strip() in ('', '0'),
                                   {'lib': name, 'matching_lines': leaks.stdout.strip()}))
        frontend = self.capture([tools['nm'], '-g', '-U', '-j', lib / FRONTEND_LIB]).split()
        results.append(verdict('T-BSN-EXPORTS', sorted(frontend) == sorted(FRONTEND_EXPORTS),
                               {'exported': sorted(frontend)[:20], 'exported_total': len(frontend)}))
        # The ICD and the frontend library carry the one build id (container ingress refuses any other).
        carriers = {n: (b'\0' + self.build_id.encode() + b'\0') in (lib / n).read_bytes()
                    for n in ('libvulkan_intel.dylib', FRONTEND_LIB)}
        results.append(verdict('T-BSN-BUILD-ID', all(carriers.values()), {'build_id': self.build_id, **carriers}))
        exports = self.capture([tools['nm'], '-g', '-U', '-j', lib / 'libvulkan_intel.dylib']).split()
        results.append(verdict('T-ICD-EXPORTS', all(e in exports for e in ICD_EXPORTS),
                               {'required': list(ICD_EXPORTS), 'exported_total': len(exports),
                                'exported_vk': sorted(e for e in exports if e.startswith('_vk'))}))
        manifest = json.loads((self.work / 'stage/share/vulkan/icd.d' / ICD_NAME).read_text())
        target = (self.work / 'stage/share/vulkan/icd.d' / manifest['ICD']['library_path']).resolve()
        results.append(verdict('T-ICD-MANIFEST', target == (lib / 'libvulkan_intel.dylib').resolve(),
                               {'manifest': manifest}))
        self.require(self.add(results), 'P7 audits')

    # ------------------------------------------------------------ compare, record, driver

    def compare(self):
        earlier = Path(self.args.compare).absolute()
        info = json.loads((earlier / 'build.json').read_text())
        mine = {k: v['sha256'] for k, v in self.artifacts.get('files', {}).items()}
        theirs = {k: v['sha256'] for k, v in info.get('artifacts', {}).get('files', {}).items()}
        differing = sorted(k for k in set(mine) | set(theirs) if mine.get(k) != theirs.get(k))
        self.add([verdict('T-REPRO', info.get('input_digest') == self.input_digest and mine and not differing,
                          {'earlier': str(earlier), 'input_digest': [info.get('input_digest'), self.input_digest],
                           'differing': differing})])

    def write_json(self, failure, final):
        record = {
            'schema': 1, 'tool': 'tools/build-xe-userland.py', 'tool_sha256': sha256(Path(__file__)),
            'candidate_only': True, 'hardware_qualified': False, 'installation_performed': False,
            'pass': failure is None and all(v['pass'] for v in self.verdicts), 'failure': failure,
            'input_digest': self.input_digest, 'input_files': getattr(self, 'input_files', {}),
            'identity': getattr(self, 'identity', {}), 'toolchain': self.facts, 'child_env': self.env,
            'sources': self.sources, 'patched': self.patched, 'warnings': self.warnings,
            'bsn_build_id': getattr(self, 'build_id', None),
            'steps': self.steps, 'verdicts': self.verdicts, 'audit': self.audit,
            'artifacts': dict(self.artifacts, root=str(final)), 'commands': 'commands.json',
        }
        (self.work / 'commands.json').write_text(json.dumps(self.commands, indent=1) + '\n')
        (self.work / 'build.json').write_text(json.dumps(record, indent=2) + '\n')
        return record

    def main(self):
        for path in (self.output, self.failed_dir, self.work):
            if path.exists():
                raise SystemExit(f'build-xe-userland: {path} already exists (another build running, or remove it)')
        (self.work / 'tmp').mkdir(parents=True)
        plan = [('P0', self.p0_preflight), ('P1', self.p1_sources), ('P2', self.p2_patches), ('P3', self.p3_libdrm),
                ('P4', self.p4_host_clc), ('P5', self.p5_mesa), ('P6', self.p6_stage), ('P7', self.p7_audits)]
        failure = None
        total = time.monotonic()
        for name, step in plan:
            started = time.monotonic()
            self.log(f'== {name}')
            try:
                step()
                status = 'ok'
            except StepFailed as error:
                status, failure = 'failed', f'{name}: {error}'
            except (OSError, ValueError, KeyError, subprocess.CalledProcessError) as error:
                status, failure = 'failed', f'{name}: {type(error).__name__}: {error}'
                self.add([verdict('T-STEP-' + name, False, {'error': f'{type(error).__name__}: {error}',
                                                            'stderr': (getattr(error, 'stderr', None) or '')[-3000:]
                                                            if isinstance(getattr(error, 'stderr', None), str)
                                                            else ''})])
            self.steps.append({'step': name, 'status': status, 'seconds': round(time.monotonic() - started, 1)})
            if failure:
                self.log(f'build-xe-userland: {failure}')
                break
            if self.args.stop_after == name:
                failure = f'stopped after {name} (--stop-after)'
                break
        self.steps.append({'step': 'total', 'seconds': round(time.monotonic() - total, 1)})
        if self.args.compare and self.artifacts.get('files'):
            self.compare()
        passed = failure is None and all(v['pass'] for v in self.verdicts)
        final = self.output if passed else self.failed_dir
        self.write_json(failure if passed or failure else 'verdicts failed', final)
        failed = sorted({v['check'] for v in self.verdicts if not v['pass']})
        self.log(f'build-xe-userland: verdicts {len(self.verdicts)}, failed {failed}')
        self.work.rename(final)
        self.final = final
        if passed:
            self.log(f'Built userland candidate: {self.output / "stage"}')
            return 0
        self.log(f'build-xe-userland: FAILED ({failure or "verdicts failed"}); work kept in {final}')
        return 1


def main(argv=None):
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument('--developer-dir', type=Path, required=True, help='Xcode or Command Line Tools developer directory (meets the config/toolchain.json xe profile)')
    parser.add_argument('--output', type=Path, required=True, help='new directory (must not exist)')
    parser.add_argument('--compare', type=Path, help='earlier build output: adds T-REPRO')
    parser.add_argument('--jobs', type=int, default=0, help='ninja -j (default: ninja decides)')
    parser.add_argument('--stop-after', choices=STEPS[:-1])
    parser.add_argument('--video-codecs', default='', help='Mesa -Dvideo-codecs, a subset of ' + ','.join(VIDEO_CODECS) +
                        ' (default empty: the graphics kits\' build)')
    parser.add_argument('--platforms', default='', choices=('',) + PLATFORMS,
                        help='Mesa -Dplatforms: macos builds the ICD with the Metal window surface (default empty)')
    args = parser.parse_args(argv)
    return Build(args).main()


if __name__ == '__main__':
    sys.exit(main())
