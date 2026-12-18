#!/usr/bin/env python3
"""Build libva, gmmlib, libva-utils (#447 E1) and Intel's media driver iHD for Lunar Lake (#450 E2) for x86_64 macOS
14.4+ against the port's libdrm; no device access.

  python3 -I tools/build-va.py --output build/va-NNN --userland build/xe-userland-video-NNN
      [--shim build/xe-shim-video-NNN] [--stages E1,E2] [--jobs 10] [--libdrm path/to/libdrm.2.dylib]

Sources: userspace/BigSurfVA/sources.lock (fetched by full SHA into build/src-cache/<name>.git, tree checked, checked
out into <output>/src/<name>), patches userspace/BigSurfVA/patches/<name>/*.patch applied in name order, Darwin
compat headers userspace/BigSurfVA/compat (media-driver only, -idirafter so an SDK header always wins).
Everything installs under <output>/root/opt/bigsurf-va; install names are absolute /opt/bigsurf-va/lib/..., so the
Surface copy is that tree and host runs use DYLD_LIBRARY_PATH=<output>/root/opt/bigsurf-va/lib.

  libdrm  the port's libdrm.2.dylib (--userland stage/lib, or --libdrm, e.g. the Metal plugin's copy that knows the
          BigSurfAccel provider) copied in with id /opt/bigsurf-va/lib/libdrm.2.dylib; headers from --userland.
  E1  libva (meson, DRM only: no X11/GLX/Wayland/Win32, driverdir /opt/bigsurf-va/lib/dri), gmmlib (cmake, built
      with -D__linux__ so it compiles its Linux client API, the one media-driver calls), libva-utils (meson, DRM only).
      Host tests: gmmlib's upstream ULT (GMMULT --gtest_filter=CTest*, as its Run_ULT target); vainfo --display drm
      over --shim with LIBVA_DRIVERS_PATH at an empty directory runs to libva's driver load: it must try
      <dir>/iHD_drv_video.so (libva mapped the shim's "xe" to iHD) and fail with va_openDriver() returns -1.
  E2  media-driver (cmake): LNL only (no other platform's device table), free kernels, no cmrtlib, no X11, linked to
      the port's libdrm instead of its embedded copy. Host test with --shim (8086:64a0): vainfo loads iHD_drv_video.so
      and lists VLD for H.264/HEVC/VP9/AV1 and EncSlice for H.264/HEVC/AV1; the shim's report lists every ioctl iHD
      issued and none refused, and iHD's pre-6.5 syncobj waits (32 and 40 bytes, 6.14: 40 and 48) ran as the 6.14 rows (drm_ioctl's size rule).
      h264encode CQP (176x144, 2 frames) over the shim with the Surface's engines (rcs0 bcs0 ccs0 vcs0 vecs0; vcs1-3
      are fused off): iHD makes width-1 queues only, the first frame's submission (vaEndPicture) passes and every
      ioctl is accepted; with a second VCS (vcs0+vcs1) its width-2 VIDEO_DECODE queue is accepted. The noop shim
      runs no media engine, so no status report or bitstream is written: h264encode stops at its first vaMapBuffer
      of the coded buffer (iHD waits 1 s for the status, then returns ENCODING_ERROR). Output and frame count are
      Surface acceptance (#629). HEVC (#630) repeats this real submission check at 1280x720, CQP QP26, IDR + P
      (--p2b 0), for single and dual VCS. Its libva-utils patch fixes the IP-only intra period and disables weighted
      prediction because the tool emits no pred_weight_table. Neither codec can complete 300 frames on a noop.
Run with python3 -I. Nothing here is built from refs/.
"""
import argparse
import hashlib
import importlib.util
import json
import os
from pathlib import Path
import re
import shutil
import subprocess

ROOT = Path(__file__).resolve().parents[1]
VA = ROOT / 'userspace/BigSurfVA'
SOURCES_LOCK = VA / 'sources.lock'
CACHE = ROOT / 'build/src-cache'
PREFIX = '/opt/bigsurf-va'
MIN_OS = '14.4'
STAGES = ('E1', 'E2')
# The fake's engines as the Surface's xe reports them (engines=rcs0/bcs0/ccs0/vcs0/vecs0;
# dmesg "vcs1/vcs2/vcs3 fused off"). xe reports logical instances, so a second VCS would be vcs1.
SURFACE_ENGINES = 'engines=rcs0+bcs0+ccs0+vcs0+vecs0'
TWO_VCS_ENGINES = 'engines=rcs0+bcs0+ccs0+vcs0+vcs1+vecs0'
SHIM_ENV = {'MESA_SHADER_CACHE_DISABLE': 'true', 'INTEL_STUB_GPU_PLATFORM': 'lnl', 'BSXE_XE_SHIM_FAKE': SURFACE_ENGINES}
LIBVA_OPTIONS = ('-Dwith_x11=no', '-Dwith_glx=no', '-Dwith_wayland=no', '-Dwith_win32=no', '-Ddisable_drm=false',
                 f'-Ddriverdir={PREFIX}/lib/dri')
UTILS_OPTIONS = ('-Ddrm=true', '-Dx11=false', '-Dwayland=false', '-Dwin32=false', '-Dtests=false')
# Lunar Lake only. Upstream's LNL code derives from the MTL (Xe_LPM_plus) and Xe_HPG render classes, so those source
# directories are built (Xe_M_plus, XE_LPM_PLUS_SUPPORT, XE_LPG) while MTL/ARL stay off: no IGFX_MTL/ARL_SUPPORTED,
# so no device table but LNL's is registered.
MEDIA_OPTIONS = ('-DGEN8=OFF', '-DGEN9=OFF', '-DGEN11=OFF', '-DGEN12=OFF', '-DMTL=OFF', '-DARL=OFF', '-DBMG=OFF',
                 '-DNVL=OFF', '-DCRI=OFF', '-DPTL=OFF', '-DLNL=ON', '-DXe_M_plus=ON', '-DXE_LPM_PLUS_SUPPORT=ON',
                 '-DXE_LPG=ON', '-DENABLE_KERNELS=ON', '-DENABLE_NONFREE_KERNELS=OFF', '-DBUILD_CMRTLIB=OFF',
                 '-DMEDIA_RUN_TEST_SUITE=OFF', '-DINSTALL_DRIVER_SYSCONF=OFF', '-DCMAKE_DISABLE_FIND_PACKAGE_X11=ON')
# vainfo's listing for Lunar Lake (PLAN-video.md section 1a, MD capstable_data_xe2_lpm_r0_specific.h).
LNL_DECODE = ('VAProfileH264Main', 'VAProfileH264High', 'VAProfileHEVCMain', 'VAProfileHEVCMain10', 'VAProfileVP9Profile0',
              'VAProfileAV1Profile0')
LNL_ENCODE = ('VAProfileH264Main', 'VAProfileH264High', 'VAProfileHEVCMain', 'VAProfileAV1Profile0')


def sha(path):
    return hashlib.sha256(Path(path).read_bytes()).hexdigest()


def load_bxu():
    spec = importlib.util.spec_from_file_location('build_xe_userland', ROOT / 'tools/build-xe-userland.py')
    mod = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(mod)
    return mod


def vainfo_entrypoints(text):
    """{profile: {entrypoint}} from vainfo's 'VAProfileX : VAEntrypointY' lines."""
    got = {}
    for m in re.finditer(r'^\s*(VAProfile\w+)\s*:\s*(VAEntrypoint\w+)', text, re.M):
        got.setdefault(m.group(1), set()).add(m.group(2))
    return got


class Build:
    def __init__(self, args):
        self.args = args
        self.out = args.output.resolve()
        self.root = self.out / 'root'
        self.prefix = self.root / PREFIX.lstrip('/')
        self.commands, self.tests, self.sources, self.patches, self.warnings = [], {}, {}, {}, {}
        self.env = {k: v for k, v in os.environ.items() if not k.startswith(('DYLD_', 'LIBVA_', 'INTEL_', 'BSXE_'))}
        self.env.update(LANG='C', LC_ALL='C', ZERO_AR_DATE='1', MACOSX_DEPLOYMENT_TARGET=MIN_OS,
                        PATH='/opt/homebrew/bin:/usr/bin:/bin:/usr/sbin:/sbin')

    def run(self, argv, cwd=None, env=None, check=True, log=None):
        argv = [str(a) for a in argv]
        self.commands.append({'argv': argv, 'cwd': str(cwd) if cwd else None})
        p = subprocess.run(argv, cwd=cwd, env=env or self.env, capture_output=True, text=True, errors='replace')
        if log:
            (self.out / 'logs').mkdir(exist_ok=True)
            (self.out / 'logs' / log).write_text(p.stdout + p.stderr)
            if log.endswith('-build.log'):
                self.warnings[log[:-len('-build.log')]] = len(re.findall(r'^\S.*: warning: ', p.stdout + p.stderr, re.M))
        if check and p.returncode:
            raise SystemExit(f'{Path(argv[0]).name} failed ({p.returncode}): {(p.stderr or p.stdout)[-3000:]}')
        return p

    def tool(self, name):
        return self.run(['xcrun', '-f', name]).stdout.strip()

    # ------------------------------------------------------------ sources, libdrm, toolchain files
    def source(self, name):
        if name in self.sources:
            return self.out / 'src' / name
        rows = [l.split('\t') for l in SOURCES_LOCK.read_text().splitlines() if l and not l.startswith('#')]
        row = next(dict(zip(('kind', 'name', 'url', 'commit', 'tree'), r)) for r in rows if r[:2] == ['source', name])
        got = self.bxu.fetch_source(row, CACHE)
        if got['commit'] != row['commit'] or got['tree'] != row['tree']:
            raise SystemExit(f'{name} cache holds {got["commit"]} tree {got["tree"]}, not the lock')
        src = self.out / 'src' / name
        self.bxu.checkout_source(got['repo'], row['commit'], src, self.out / 'src/.index')
        applied = []
        for patch in sorted((VA / 'patches' / name).glob('*.patch')):
            # The checkout sits inside this repository's work tree: the ceiling keeps git apply from discovering it
            # (inside a repository git apply resolves paths from its root and skips the files it cannot find).
            self.run(['git', 'apply', '--check', '--whitespace=nowarn', patch], cwd=src, env=self.bxu.git_env(src.parent))
            self.run(['git', 'apply', '--whitespace=nowarn', patch], cwd=src, env=self.bxu.git_env(src.parent))
            applied.append({'file': patch.name, 'sha256': sha(patch)})
        self.sources[name] = {'commit': row['commit'], 'tree': row['tree'], 'fetched': got['fetched']}
        self.patches[name] = applied
        return src

    def setup(self):
        self.bxu = load_bxu()
        u = self.args.userland.resolve()
        rec = json.loads((u / 'build.json').read_text())
        if rec.get('pass') is not True:
            raise SystemExit(f'{u} is not a passing userland build')
        self.userland = u
        drm_include = u / 'root/opt/bigsurf-xe/include'
        lib = self.prefix / 'lib'
        (lib / 'pkgconfig').mkdir(parents=True)
        drm = Path(self.args.libdrm).resolve() if self.args.libdrm else u / 'stage/lib/libdrm.2.dylib'
        shutil.copyfile(drm, lib / 'libdrm.2.dylib')
        os.chmod(lib / 'libdrm.2.dylib', 0o755)
        self.run(['xcrun', 'install_name_tool', '-id', f'{PREFIX}/lib/libdrm.2.dylib', lib / 'libdrm.2.dylib'])
        (lib / 'libdrm.dylib').symlink_to('libdrm.2.dylib')
        self.libdrm = {'from': str(drm), 'sha256': sha(drm)}
        version = re.search(r'^Version: (\S+)', (u / 'root/opt/bigsurf-xe/lib/pkgconfig/libdrm.pc').read_text(), re.M)[1]
        self.pc = self.out / 'pc'
        self.pc.mkdir()
        (self.pc / 'libdrm.pc').write_text(
            f'Name: libdrm\nDescription: the port\'s libdrm (BigSurfXe)\nVersion: {version}\n'
            f'Libs: -L{lib} -ldrm\nCflags: -I{drm_include} -I{drm_include}/libdrm\n')
        self.sdk = self.run(['xcrun', '--show-sdk-path']).stdout.strip()
        q = lambda items: '[' + ', '.join(repr(str(i)) for i in items) + ']'
        flags = [f'-mmacosx-version-min={MIN_OS}', '-isysroot', self.sdk, f'-ffile-prefix-map={self.out}=/build']
        link = [f'-mmacosx-version-min={MIN_OS}', '-isysroot', self.sdk]
        self.cross = self.out / 'cross-x86_64.ini'
        self.cross.write_text('\n'.join([
            '[binaries]', f'c = {q([self.tool("clang"), "-arch", "x86_64"])}',
            f'cpp = {q([self.tool("clang++"), "-arch", "x86_64"])}', f'ar = {self.tool("ar")!r}',
            f'strip = {self.tool("strip")!r}', "pkg-config = '/opt/homebrew/bin/pkg-config'", "cmake = 'false'",
            '[properties]', 'needs_exe_wrapper = false', f'pkg_config_libdir = {q([self.pc])}',
            '[built-in options]', f'c_args = {q(flags)}', f'cpp_args = {q(flags)}',
            f'c_link_args = {q(link)}', f'cpp_link_args = {q(link)}',
            '[host_machine]', "system = 'darwin'", "subsystem = 'macos'", "kernel = 'xnu'", "cpu_family = 'x86_64'",
            "cpu = 'x86_64'", "endian = 'little'"]) + '\n')
        self.cmake_common = [f'-DCMAKE_C_COMPILER={self.tool("clang")}', f'-DCMAKE_CXX_COMPILER={self.tool("clang++")}',
                             '-DCMAKE_OSX_ARCHITECTURES=x86_64', f'-DCMAKE_OSX_DEPLOYMENT_TARGET={MIN_OS}',
                             f'-DCMAKE_OSX_SYSROOT={self.sdk}', '-DCMAKE_BUILD_TYPE=Release',
                             f'-DCMAKE_INSTALL_PREFIX={PREFIX}', '-DCMAKE_INSTALL_LIBDIR=lib',
                             f'-DCMAKE_INSTALL_NAME_DIR={PREFIX}/lib', '-G', 'Ninja']

    def publish_pc(self):
        """Point the pkg-config files installed so far at the staged prefix."""
        for f in (self.prefix / 'lib/pkgconfig').glob('*.pc'):
            (self.pc / f.name).write_text(f.read_text().replace(PREFIX, str(self.prefix)))

    def meson(self, name, src, options):
        b = self.out / 'build' / name
        self.run(['meson', 'setup', b, src, '--cross-file', self.cross, f'--prefix={PREFIX}', '--libdir=lib',
                  '--buildtype=release', *options], log=f'{name}-setup.log')
        self.run(['ninja', '-C', b, f'-j{self.args.jobs}'], log=f'{name}-build.log')
        self.run(['meson', 'install', '-C', b, '--no-rebuild', '--quiet', '--destdir', self.root], log=f'{name}-install.log')
        self.publish_pc()
        return b

    def cmake(self, name, src, options, targets=()):
        b = self.out / 'build' / name
        env = dict(self.env, PKG_CONFIG_LIBDIR=str(self.pc))
        self.run(['cmake', '-S', src, '-B', b, *self.cmake_common, *options], env=env, log=f'{name}-setup.log')
        self.run(['ninja', '-C', b, f'-j{self.args.jobs}', *targets], env=env, log=f'{name}-build.log')
        self.run(['cmake', '--install', b], env=dict(env, DESTDIR=str(self.root)), log=f'{name}-install.log')
        self.publish_pc()
        return b

    def shim_env(self, **extra):
        if not self.args.shim:
            return None
        shim = self.args.shim.resolve() / 'libbsxe_xe_noop_drm_shim.dylib'
        return {**self.env, **SHIM_ENV, 'DYLD_INSERT_LIBRARIES': str(shim), 'DYLD_LIBRARY_PATH': str(self.prefix / 'lib'),
                **extra}

    def vainfo(self, tag, drivers, **extra):
        env = self.shim_env(LIBVA_DRIVERS_PATH=str(drivers), LIBVA_MESSAGING_LEVEL='2', **extra)
        return self.run([self.prefix / 'bin/vainfo', '--display', 'drm'], env=env, check=False, log=f'vainfo-{tag}.log')

    def encode_submit(self, codec, tag, engines):
        """Real iHD submission, not encode completion: the noop has no media execution."""
        report = self.out / f'tests/shim-report-{codec}-{tag}.json'
        report.unlink(missing_ok=True)
        env = self.shim_env(LIBVA_DRIVERS_PATH=str(self.prefix / 'lib/dri'), BSXE_XE_SHIM_REPORT=str(report),
                            BSXE_XE_SHIM_FAKE=engines)
        width, height, suffix = ('1280', '720', 'hevc') if codec == 'hevc' else ('176', '144', '264')
        options = ['--display', 'drm', '--p2b', '0'] if codec == 'hevc' else []
        p = self.run([self.prefix / f'bin/{codec}encode', *options, '-w', width, '-h', height,
                      '-n', '2', '--rcmode', 'CQP', '--initialqp', '26', '--intra_period', '30',
                      '--idr_period', '30', '--ip_period', '1',
                      '-o', self.out / f'tests/{codec}-{tag}.{suffix}'], cwd=self.out / 'tests', env=env, check=False,
                     log=f'{codec}encode-{tag}.log')
        rep = json.loads(report.read_text()) if report.is_file() else {}
        cmds = {c['name']: c for c in rep.get('commands', [])}
        accepted = bool(cmds) and not any(c['errnos'] for c in cmds.values()) and not rep.get('opens_refused')
        text = p.stdout + p.stderr
        submitted = 'vaEndPicture' not in text and cmds.get('XE_EXEC', {}).get('count', 0) > 0
        # The coded-buffer map follows vaEndPicture and waits for hardware status. Reaching its known failure
        # distinguishes a complete first-frame submission from setup-only ioctls (or a CLI error that exits 0).
        submitted = submitted and p.returncode != 0 and 'vaMapBuffer' in text
        return rep.get('features', {}), accepted, submitted

    # ------------------------------------------------------------ stages
    def e1(self):
        self.meson('libva', self.source('libva'), LIBVA_OPTIONS)
        # Library and ULT only: upstream's Run_ULT (part of 'all') runs the ULT with LD_LIBRARY_PATH, which dyld
        # ignores; the ULT is run below with DYLD_LIBRARY_PATH and the same filter.
        gmm = self.cmake('gmmlib', self.source('gmmlib'), ['-DCMAKE_C_FLAGS=-D__linux__', '-DCMAKE_CXX_FLAGS=-D__linux__'],
                         targets=('igfx_gmmumd_dll', 'GMMULT'))
        self.meson('libva-utils', self.source('libva-utils'), UTILS_OPTIONS)
        ult = gmm / 'Source/GmmLib/ULT'
        p = self.run([ult / 'GMMULT', '--gtest_filter=CTest*'], cwd=ult, check=False, log='gmmult.log',
                     env=dict(self.env, DYLD_LIBRARY_PATH=str(gmm / 'Source/GmmLib')))
        m = re.search(r'^\[  PASSED  \] (\d+) tests?\.', p.stdout, re.M)
        self.tests[f'gmmlib ULT CTest* ({m[1] if m else 0} passed)'] = p.returncode == 0 and bool(m) and \
            '[  FAILED  ]' not in p.stdout
        if self.args.shim:
            empty = self.out / 'tests/empty-dri'
            empty.mkdir(parents=True)
            p = self.vainfo('no-driver', empty)
            text = p.stdout + p.stderr
            self.tests['vainfo --display drm over the shim reaches the driver load (xe -> iHD)'] = \
                p.returncode != 0 and f'Trying to open {empty}/iHD_drv_video.so' in text and \
                'va_openDriver() returns -1' in text

    def e2(self):
        if not (self.prefix / 'lib/pkgconfig/igdgmm.pc').is_file():
            raise SystemExit('E2 builds against E1: run --stages E1,E2')
        compat = f'-idirafter {VA / "compat"}'
        self.cmake('media-driver', self.source('media-driver'),
                   [*MEDIA_OPTIONS, f'-DCMAKE_C_FLAGS={compat}', f'-DCMAKE_CXX_FLAGS={compat}',
                    f'-DLIBVA_DRIVERS_PATH={PREFIX}/lib/dri'])
        if not self.args.shim:
            return
        report = self.out / 'tests/shim-report-ihd.json'
        p = self.vainfo('ihd', self.prefix / 'lib/dri', BSXE_XE_SHIM_REPORT=str(report))
        got = vainfo_entrypoints(p.stdout)
        self.vainfo_listing = {k: sorted(v) for k, v in sorted(got.items())}
        self.tests['vainfo over the shim loads iHD and lists LNL VLD (H.264/HEVC/VP9/AV1)'] = \
            p.returncode == 0 and all('VAEntrypointVLD' in got.get(k, ()) for k in LNL_DECODE)
        self.tests['vainfo over the shim lists LNL EncSlice (H.264/HEVC/AV1)'] = \
            p.returncode == 0 and all('VAEntrypointEncSlice' in got.get(k, ()) for k in LNL_ENCODE)
        rep = json.loads(report.read_text()) if report.is_file() else {}
        cmds = rep.get('commands', [])
        self.shim_commands = {c['name']: {'cmd': c['cmd'], 'count': c['count'], 'errnos': c['errnos']} for c in cmds}
        self.shim_queries = rep.get('queries')
        self.tests['every ioctl iHD issued during vainfo is accepted by the shim (6.14 uAPI)'] = \
            bool(cmds) and not any(c['errnos'] for c in cmds) and not rep.get('opens_refused')
        self.tests["iHD's pre-6.5-size syncobj waits run as the 6.14 rows (drm_ioctl size rule)"] = \
            rep.get('features', {}).get('ioctl-size-variant', 0) > 0
        for codec in ('h264', 'hevc'):
            feats, accepted, submitted = self.encode_submit(codec, 'surface', SURFACE_ENGINES)
            self.tests[f'{codec}encode CQP over the shim, Surface engines: width-1 queues, first frame submitted, '
                       'every ioctl accepted'] = accepted and submitted and feats.get('exec-queue-create', 0) >= 2 and \
                not feats.get('exec-queue-parallel')
            feats, accepted, submitted = self.encode_submit(codec, 'two-vcs', TWO_VCS_ENGINES)
            self.tests[f'{codec}encode CQP over the shim, vcs0+vcs1: the width-2 VIDEO_DECODE queue is accepted'] = \
                accepted and submitted and feats.get('exec-queue-parallel', 0) == 1

    # ------------------------------------------------------------ record
    def record(self):
        files = {}
        for p in sorted(self.root.rglob('*')):
            if p.is_file() and not p.is_symlink():
                files[str(p.relative_to(self.out))] = sha(p)
        result = {'schema': 1, 'pass': all(self.tests.values()) and bool(self.tests), 'stages': self.stages,
                  'prefix': PREFIX, 'min_os': MIN_OS, 'userland': str(self.userland), 'libdrm': self.libdrm,
                  'shim': str(self.args.shim.resolve()) if self.args.shim else None,
                  'clang': self.run(['xcrun', 'clang', '--version']).stdout.splitlines()[0],
                  'sources': self.sources, 'patches': self.patches, 'warnings': self.warnings,
                  'options': {'libva': LIBVA_OPTIONS, 'libva-utils': UTILS_OPTIONS, 'media-driver': MEDIA_OPTIONS},
                  'vainfo': getattr(self, 'vainfo_listing', None), 'shim_commands': getattr(self, 'shim_commands', None),
                  'shim_queries': getattr(self, 'shim_queries', None),
                  'tests': self.tests, 'commands': self.commands, 'files': files}
        (self.out / 'build.json').write_text(json.dumps(result, indent=2) + '\n')
        return result

    def main(self):
        self.stages = [s for s in self.args.stages.split(',') if s]
        if not self.stages or any(s not in STAGES for s in self.stages):
            raise SystemExit(f'--stages takes a list of {",".join(STAGES)}')
        if self.out.exists():
            raise SystemExit('output must be new')
        self.out.mkdir(parents=True)
        self.setup()
        for s in STAGES:
            if s in self.stages:
                getattr(self, s.lower())()
        r = self.record()
        print(json.dumps({'pass': r['pass'], 'tests': r['tests'], 'vainfo': r['vainfo']}, indent=1))
        return 0 if r['pass'] else 1


def main():
    p = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    p.add_argument('--output', type=Path, required=True)
    p.add_argument('--stages', default=','.join(STAGES))
    p.add_argument('--jobs', type=int, default=os.cpu_count() or 6)
    p.add_argument('--userland', type=Path, required=True, help='a passing tools/build-xe-userland.py build')
    p.add_argument('--shim', type=Path, help='userspace/BigSurfXe/shim/build.py output (libbsxe_xe_noop_drm_shim.dylib)')
    p.add_argument('--libdrm', type=Path, help='libdrm.2.dylib to bundle instead of --userland stage/lib (same ABI)')
    return Build(p.parse_args()).main()


if __name__ == '__main__':
    raise SystemExit(main())
