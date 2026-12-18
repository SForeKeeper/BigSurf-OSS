#!/usr/bin/env python3
"""Build static LLVM libraries for the AIR->NIR frontend (#105).

  python3 -I tools/build-llvm.py --developer-dir /Applications/Xcode.app/Contents/Developer \
      [--output build/llvm/23.1.4-x86_64] [--jobs 8] [--air /path/to/<name>.air] \
      [--mesa-build build/xe-userland-NNN]

The source is the `archive llvm` row of userspace/BigSurfXe/sources.lock: the official llvm-project release tarball,
kept in build/llvm/download/ and checked against its sha256 before every build (downloaded when absent). Only its
llvm/, cmake/, third-party/ and libc/ trees are extracted, into <output>/src. Nothing is built from refs/ or
Homebrew's LLVM.

  L1 native   arm64 llvm-tblgen in <output>/native, the cross build's table generator (LLVM_TABLEGEN; LLVM maps
              llvm-min-tblgen to it)
  L2 cross    x86_64-apple-darwin, the lock's macos-min and SDK, Release, no assertions, LLVM's default RTTI and EH
              (both off; the frontend compiles with -fno-rtti and catches nothing LLVM throws), no code-generation
              targets, no zlib/zstd/libxml2/libedit/ffi/curl (LLVM 23 has no terminfo use), no tools, tests, examples, benchmarks or docs;
              only COMPONENTS and what they depend on. Headers and static libraries go to <output>/prefix.
  L3 probe    an x86_64 program that uses the frontend's LLVM components the way it does (bitcode reader, the
              frontend's PassBuilder pipeline, LowerSwitch, verifier) is linked dead-stripped against prefix/lib
              and run under Rosetta on --air; with --mesa-build the frontend translation unit
              (userspace/SurfinAir/frontend/air2nir.cpp) is compiled, not linked, against prefix/include and
              that userland's Mesa headers.

build.json records the inputs, the commands, the library list and sizes, and the probe's output.
Run with python3 -I. Never touches the Surface.
"""
import argparse
import hashlib
import importlib.util
import json
import os
from pathlib import Path
import shlex
import shutil
import subprocess
import tarfile
import time
import urllib.request

ROOT = Path(__file__).resolve().parents[1]
DOWNLOAD = ROOT / 'build/llvm/download'
FRONTEND = ROOT / 'userspace/SurfinAir/frontend'
# The LLVM libraries the frontend includes (air2nir.cpp and air/*.cpp): IR, BitcodeReader, Analysis,
# Transforms/Utils, Passes, Support. Passes brings the passes its pipeline strings can name (IPO, Scalar,
# InstCombine, Vectorize, ...); the build adds every library these depend on.
COMPONENTS = ('LLVMPasses', 'LLVMBitReader', 'LLVMCore', 'LLVMAnalysis', 'LLVMTransformUtils', 'LLVMSupport')
SYSTEM_PATH = ('/usr/bin', '/bin', '/usr/sbin', '/sbin')
HOST_TOOLS = ('/opt/homebrew/opt/cmake/bin', '/opt/homebrew/opt/ninja/bin')
OFF = ('LLVM_ENABLE_ASSERTIONS', 'LLVM_ENABLE_RTTI', 'LLVM_ENABLE_EH', 'BUILD_SHARED_LIBS', 'LLVM_BUILD_LLVM_DYLIB',
       'LLVM_LINK_LLVM_DYLIB', 'LLVM_ENABLE_ZLIB', 'LLVM_ENABLE_ZSTD', 'LLVM_ENABLE_LIBXML2', 'LLVM_ENABLE_LIBEDIT',
       'LLVM_ENABLE_LIBPFM', 'LLVM_ENABLE_FFI', 'LLVM_ENABLE_CURL', 'LLVM_ENABLE_HTTPLIB',
       'LLVM_ENABLE_Z3_SOLVER', 'LLVM_ENABLE_BINDINGS', 'LLVM_INCLUDE_TOOLS', 'LLVM_BUILD_TOOLS',
       'LLVM_INCLUDE_UTILS', 'LLVM_BUILD_UTILS', 'LLVM_INCLUDE_TESTS', 'LLVM_BUILD_TESTS', 'LLVM_INCLUDE_EXAMPLES',
       'LLVM_BUILD_EXAMPLES', 'LLVM_INCLUDE_BENCHMARKS', 'LLVM_BUILD_BENCHMARKS', 'LLVM_INCLUDE_DOCS',
       'LLVM_BUILD_DOCS', 'LLVM_ENABLE_OCAMLDOC', 'LLVM_INCLUDE_RUNTIMES', 'LLVM_BUILD_RUNTIME',
       'LLVM_ENABLE_PLUGINS', 'LLVM_ENABLE_DIA_SDK', 'LLVM_TOOL_LLVM_DRIVER_BUILD')

PROBE = r'''// N6.2 probe: the frontend's LLVM use (fc_ctor_eval.cpp runPipeline, frontend.cpp LowerSwitch) on one AIR module.
#include "llvm/Bitcode/BitcodeReader.h"
#include "llvm/IR/LLVMContext.h"
#include "llvm/IR/Module.h"
#include "llvm/IR/Verifier.h"
#include "llvm/Passes/PassBuilder.h"
#include "llvm/Support/MemoryBuffer.h"
#include "llvm/Support/raw_ostream.h"
#include "llvm/Transforms/Utils/LowerSwitch.h"
#include <cstring>
using namespace llvm;

static const char *PIPE_MAIN =
    "function(instcombine<no-verify-fixpoint>,simplifycfg),globaldce,always-inline,globaldce,"
    "function(sroa,early-cse<memssa>,instcombine<no-verify-fixpoint>,gvn,simplifycfg,"
    "instcombine<no-verify-fixpoint>,adce,simplifycfg)";

static unsigned defined(const Module &M) {
  unsigned n = 0;
  for (auto &F : M) n += !F.isDeclaration();
  return n;
}

int main(int argc, char **argv) {
  if (argc != 2) { errs() << "usage: llvm-probe FILE.air|FILE.metallib\n"; return 2; }
  auto file = MemoryBuffer::getFile(argv[1]);
  if (!file) { errs() << "cannot read " << argv[1] << "\n"; return 2; }
  StringRef data = (*file)->getBuffer();
  size_t at = 0;  // a metallib holds wrapped bitcode modules; take the first
  if (data.starts_with("MTLB")) {
    at = data.find(StringRef("\xDE\xC0\x17\x0B", 4));
    if (at == StringRef::npos) { errs() << "no bitcode in metallib\n"; return 2; }
  }
  LLVMContext context;
  auto parsed = parseBitcodeFile(MemoryBufferRef(data.drop_front(at), "air"), context);
  if (!parsed) { errs() << toString(parsed.takeError()) << "\n"; return 1; }
  Module &M = **parsed;
  outs() << "triple " << M.getTargetTriple().str() << "\n";
  outs() << "functions " << M.size() << " defined " << defined(M) << "\n";
  if (verifyModule(M, &errs())) { errs() << "input does not verify\n"; return 1; }
  LoopAnalysisManager LAM; FunctionAnalysisManager FAM; CGSCCAnalysisManager CGAM; ModuleAnalysisManager MAM;
  PassBuilder PB;
  PB.registerModuleAnalyses(MAM); PB.registerCGSCCAnalyses(CGAM); PB.registerFunctionAnalyses(FAM);
  PB.registerLoopAnalyses(LAM); PB.crossRegisterProxies(LAM, FAM, CGAM, MAM);
  ModulePassManager MPM;
  if (auto error = PB.parsePassPipeline(MPM, PIPE_MAIN)) { errs() << toString(std::move(error)) << "\n"; return 1; }
  MPM.run(M, MAM);
  for (auto &F : M) if (!F.isDeclaration()) LowerSwitchPass().run(F, FAM);
  if (verifyModule(M, &errs())) { errs() << "output does not verify\n"; return 1; }
  outs() << "after pipeline functions " << M.size() << " defined " << defined(M) << "\n";
  return 0;
}
'''
# The same program without LLVM: the baseline the probe's size is measured against.
EMPTY = 'int main() { return 0; }\n'


def sha256(path):
    hasher = hashlib.sha256()
    with Path(path).open('rb') as stream:
        for block in iter(lambda: stream.read(1 << 20), b''):
            hasher.update(block)
    return hasher.hexdigest()


def load_lock():
    spec = importlib.util.spec_from_file_location('build_xe_userland', ROOT / 'tools/build-xe-userland.py')
    bxu = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(bxu)
    return bxu.parse_lock(bxu.LOCK.read_text())


class Build:
    def __init__(self, args):
        self.args = args
        self.out = args.output.resolve()
        self.lock = load_lock()
        self.row = self.lock['archives']['llvm']
        self.target = self.lock['target']
        self.commands = []
        self.record = {'schema': 1, 'tool': 'tools/build-llvm.py', 'tool_sha256': sha256(Path(__file__)),
                       'archive': self.row, 'target': self.target, 'components': list(COMPONENTS)}
        developer = args.developer_dir.resolve()
        self.env = {'PATH': ':'.join((*HOST_TOOLS, *SYSTEM_PATH)), 'HOME': os.environ.get('HOME', '/var/empty'),
                    'LANG': 'C', 'LC_ALL': 'C', 'DEVELOPER_DIR': str(developer), 'ZERO_AR_DATE': '1',
                    'TMPDIR': str(self.out / 'tmp'), 'USER': os.environ.get('USER', 'build')}

    def run(self, argv, name, cwd=None):
        argv = [str(a) for a in argv]
        log = self.out / 'logs' / f'{len(self.commands):02d}-{name}.log'
        start = time.time()
        with log.open('wb') as stream:
            code = subprocess.run(argv, cwd=cwd, env=self.env, stdout=stream, stderr=subprocess.STDOUT).returncode
        self.commands.append({'name': name, 'argv': argv, 'exit': code, 'seconds': round(time.time() - start, 1),
                              'log': str(log.relative_to(self.out))})
        if code:
            raise RuntimeError(f'{name} failed ({code}); see {log}')

    def capture(self, argv):
        return subprocess.check_output([str(a) for a in argv], env=self.env, text=True).strip()

    def xcode(self):
        sdk = self.capture(['/usr/bin/xcrun', '--sdk', 'macosx', '--show-sdk-path'])
        version = self.capture(['/usr/bin/xcrun', '--sdk', 'macosx', '--show-sdk-version'])
        if int(version.split('.')[0]) < 26 or self.target['arch'] != 'x86_64':   # config/toolchain.json xe floor (#864 R5a)
            raise RuntimeError(f'SDK {version} (floor 26) / arch {self.target["arch"]} differ from sources.lock')
        self.cc = self.capture(['/usr/bin/xcrun', '-f', 'clang'])
        self.cxx = self.capture(['/usr/bin/xcrun', '-f', 'clang++'])
        self.sdk = sdk
        self.record['host'] = {'sdk': version, 'sdk_path': sdk, 'clang': self.capture([self.cc, '--version']).splitlines()[0],
                               'cmake': self.capture(['cmake', '--version']).splitlines()[0],
                               'ninja': self.capture(['ninja', '--version'])}

    def source(self):
        archive = DOWNLOAD / Path(self.row['url']).name
        if not archive.is_file():
            DOWNLOAD.mkdir(parents=True, exist_ok=True)
            part = archive.with_suffix(archive.suffix + '.part')
            with urllib.request.urlopen(self.row['url']) as response, part.open('wb') as stream:
                shutil.copyfileobj(response, stream, 1 << 20)
            part.rename(archive)
        got = sha256(archive)
        if got != self.row['sha256']:
            raise RuntimeError(f'{archive}: sha256 {got} != sources.lock {self.row["sha256"]}')
        src = self.out / 'src'
        stamp = src / '.archive-sha256'
        keep = ('llvm', 'cmake', 'third-party', 'libc')  # libc: the shared float/number utilities LLVM Support uses
        identity = f'{got} {" ".join(keep)}'
        if not (stamp.is_file() and stamp.read_text().strip() == identity):
            shutil.rmtree(src, ignore_errors=True)
            src.mkdir(parents=True)
            top = archive.name.removesuffix('.tar.xz')
            prefixes = tuple(f'{top}/{d}/' for d in keep)
            with tarfile.open(archive) as tar:
                members = [m for m in tar if m.name.startswith(prefixes)]
                for m in members:
                    m.name = m.name[len(top) + 1:]
                tar.extractall(src, members=members, filter='data')
            stamp.write_text(identity + '\n')
        return src

    def common(self):
        flags = [f'-ffile-prefix-map={self.out}=.']
        return ['-G', 'Ninja', '-DCMAKE_BUILD_TYPE=Release', f'-DCMAKE_C_COMPILER={self.cc}',
                f'-DCMAKE_CXX_COMPILER={self.cxx}', f'-DCMAKE_OSX_SYSROOT={self.sdk}',
                f'-DCMAKE_C_FLAGS={" ".join(flags)}', f'-DCMAKE_CXX_FLAGS={" ".join(flags)}',
                '-DLLVM_TARGETS_TO_BUILD=', '-DLLVM_ENABLE_PROJECTS=', '-DLLVM_ENABLE_RUNTIMES=',
                *(f'-D{name}=OFF' for name in OFF)]

    def native(self, src):
        build = self.out / 'native'
        self.run(['cmake', '-S', src / 'llvm', '-B', build, *self.common(), '-DCMAKE_OSX_ARCHITECTURES=arm64',
                  '-DLLVM_BUILD_UTILS=ON', '-DLLVM_INCLUDE_UTILS=ON'], 'native-configure')
        self.run(['ninja', '-C', build, '-j', self.args.jobs, 'llvm-tblgen'], 'native-build')
        return build / 'bin'

    def cross(self, src, tools):
        build, prefix = self.out / 'x86_64', self.out / 'prefix'
        triple = 'x86_64-apple-darwin'
        self.run(['cmake', '-S', src / 'llvm', '-B', build, *self.common(), '-DCMAKE_SYSTEM_NAME=Darwin',
                  '-DCMAKE_SYSTEM_PROCESSOR=x86_64', '-DCMAKE_OSX_ARCHITECTURES=x86_64',
                  f'-DCMAKE_OSX_DEPLOYMENT_TARGET={self.target["macos-min"]}', f'-DCMAKE_INSTALL_PREFIX={prefix}',
                  f'-DLLVM_HOST_TRIPLE={triple}', f'-DLLVM_DEFAULT_TARGET_TRIPLE={triple}',
                  f'-DLLVM_NATIVE_TOOL_DIR={tools}', f'-DLLVM_TABLEGEN={tools / "llvm-tblgen"}',
                  '-DLLVM_ENABLE_PIC=ON'], 'cross-configure')
        self.run(['ninja', '-C', build, '-j', self.args.jobs, *COMPONENTS], 'cross-build')
        shutil.rmtree(prefix, ignore_errors=True)
        self.run(['ninja', '-C', build, 'install-llvm-headers'], 'install-headers')
        (prefix / 'lib').mkdir(parents=True)
        libs = {}
        for lib in sorted((build / 'lib').glob('libLLVM*.a')):
            shutil.copy2(lib, prefix / 'lib' / lib.name)
            libs[lib.name] = {'bytes': lib.stat().st_size, 'sha256': sha256(lib)}
        self.record['libraries'] = libs
        self.record['libraries_total_bytes'] = sum(v['bytes'] for v in libs.values())
        cache = (build / 'CMakeCache.txt').read_text().splitlines()
        wanted = ('LLVM_ENABLE_RTTI', 'LLVM_ENABLE_EH', 'LLVM_ENABLE_ASSERTIONS', 'LLVM_ABI_BREAKING_CHECKS',
                  'LLVM_TARGETS_TO_BUILD', 'CMAKE_OSX_DEPLOYMENT_TARGET', 'LLVM_HOST_TRIPLE')
        self.record['cache'] = {l.split(':')[0]: l.split('=', 1)[1] for l in cache
                                if l.split(':')[0] in wanted and '=' in l}
        return prefix

    def probe(self, prefix):
        work = self.out / 'probe'
        work.mkdir(exist_ok=True)
        (work / 'llvm-probe.cpp').write_text(PROBE)
        (work / 'empty.cpp').write_text(EMPTY)
        arch = ['-arch', 'x86_64', f'-mmacosx-version-min={self.target["macos-min"]}', '-isysroot', self.sdk]
        cxx = [self.cxx, *arch, '-std=c++17', '-O2', '-fno-rtti', '-fexceptions', '-DNDEBUG', f'-I{prefix / "include"}',
               f'-ffile-prefix-map={self.out}=.']
        libs = sorted(str(p) for p in (prefix / 'lib').glob('libLLVM*.a'))
        link = ['-Wl,-dead_strip', '-Wl,-x']
        self.run([*cxx, work / 'llvm-probe.cpp', *link, *libs, '-o', work / 'llvm-probe'], 'probe-link')
        self.run([*cxx, work / 'empty.cpp', *link, '-o', work / 'empty'], 'empty-link')
        probe = {}
        for name in ('llvm-probe', 'empty'):
            info = self.capture(['/usr/bin/xcrun', 'size', '-m', work / name])
            probe[name] = {'bytes': (work / name).stat().st_size,
                           'text_bytes': int(info.split('Segment __TEXT: ')[1].split()[0])}
        probe['added_bytes'] = probe['llvm-probe']['bytes'] - probe['empty']['bytes']
        archs = self.capture(['/usr/bin/lipo', '-archs', work / 'llvm-probe'])
        minos = self.capture(['/usr/bin/xcrun', 'vtool', '-show-build', work / 'llvm-probe'])
        probe['archs'] = archs
        probe['minos'] = next((l.split()[-1] for l in minos.splitlines() if 'minos' in l), None)
        dylibs = self.capture(['/usr/bin/xcrun', 'otool', '-L', work / 'llvm-probe']).splitlines()[1:]
        probe['dylibs'] = [d.strip().split(' (')[0] for d in dylibs]
        if self.args.air:
            result = subprocess.run(['/usr/bin/arch', '-x86_64', work / 'llvm-probe', self.args.air.resolve()],
                                    env=self.env, capture_output=True, text=True)
            probe['run'] = {'air': str(self.args.air), 'air_sha256': sha256(self.args.air), 'exit': result.returncode,
                            'stdout': result.stdout.splitlines(), 'stderr': result.stderr.splitlines()[-20:]}
            if result.returncode:
                raise RuntimeError(f'probe failed: {result.stderr[-2000:]}')
        if self.args.mesa_build:
            probe['frontend'] = self.frontend(prefix, cxx)
        self.record['probe'] = probe

    def frontend(self, prefix, cxx):
        """Compile the frontend's one translation unit against these headers and a userland's Mesa headers."""
        userland = self.args.mesa_build.resolve()
        commands = json.loads((userland / 'build/mesa/compile_commands.json').read_text())
        entry = next(c for c in commands if c['file'].endswith('src/compiler/nir/nir.c'))
        # The commands name the fixed work directory the build ran in (xe-userland.work, renamed to the output).
        work = Path(entry['directory']).parents[1]
        includes = []
        for arg in shlex.split(entry['command']):
            if arg.startswith('-I'):
                path = Path(arg[2:].replace(str(work), str(userland)))
                includes.append('-I' + str(path if path.is_absolute() else userland / 'build/mesa' / path))
            elif arg.startswith('-D'):
                includes.append(arg)
        obj = self.out / 'probe/air2nir.o'
        self.run([*cxx, *includes, '-c', FRONTEND / 'air2nir.cpp', '-o', obj], 'frontend-compile')
        return {'userland': str(userland), 'object': str(obj), 'object_bytes': obj.stat().st_size}

    def main(self):
        self.out.mkdir(parents=True, exist_ok=True)
        for sub in ('logs', 'tmp'):
            (self.out / sub).mkdir(exist_ok=True)
        start = time.time()
        error = None
        try:
            self.xcode()
            src = self.source()
            tools = self.native(src)
            prefix = self.cross(src, tools)
            self.probe(prefix)
        except (RuntimeError, OSError, subprocess.CalledProcessError, StopIteration, KeyError) as exc:
            error = f'{type(exc).__name__}: {exc}'
        self.record.update({'pass': error is None, 'error': error, 'seconds': round(time.time() - start),
                            'commands': self.commands})
        (self.out / 'build.json').write_text(json.dumps(self.record, indent=2) + '\n')
        print(json.dumps({'pass': error is None, 'error': error, 'output': str(self.out)}))
        return 0 if error is None else 1


def main():
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument('--developer-dir', type=Path, required=True)
    parser.add_argument('--output', type=Path, default=ROOT / 'build/llvm/23.1.4-x86_64')
    parser.add_argument('--jobs', type=int, default=8)
    parser.add_argument('--air', type=Path, help='AIR bitcode or metallib the probe parses under Rosetta')
    parser.add_argument('--mesa-build', type=Path, help='tools/build-xe-userland.py output for the frontend compile')
    return Build(parser.parse_args()).main()


if __name__ == '__main__':
    raise SystemExit(main())
