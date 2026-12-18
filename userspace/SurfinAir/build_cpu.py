#!/usr/bin/env python3
"""Build the isolated CPU adapter from the Surface userland's Mesa revision and maintained frontend sources."""
import argparse
import hashlib
import json
import os
from pathlib import Path
import runpy
import shutil
import subprocess

HERE = Path(__file__).resolve().parent
BSN = runpy.run_path(str(HERE/'bsn_build.py'))
ROOT = HERE.parents[1]
# The Mesa source row of userspace/BigSurfXe/sources.lock (the Surface userland): commit and tree.
MESA = 'bffd91947efc1932da99aca69fc540d6d4201b0c'
MESA_TREE = 'ed3f70f9c6b49a2f56fe99e586a842175cd49c67'


def sha(path):
    return hashlib.sha256(path.read_bytes()).hexdigest()


def surface_mesa_row():
    for line in (ROOT/'userspace/BigSurfXe/sources.lock').read_text().splitlines():
        fields = line.split('\t')
        if fields[:2] == ['source', 'mesa']:
            return fields[3], fields[4]
    raise ValueError('sources.lock has no Mesa source row')


def checkout_mesa(git_dir, parent):
    """Check MESA out of a bare repository (the userland's build/src-cache/mesa.git) after verifying commit and
    tree, the way tools/build-xe-userland.py checks its sources out."""
    env = dict(os.environ, GIT_CONFIG_NOSYSTEM='1', GIT_CONFIG_GLOBAL=os.devnull, GIT_INDEX_FILE=str(parent/'mesa.index'))
    git = ['git', '--git-dir', str(git_dir)]
    got = tuple(subprocess.check_output(git+['rev-parse', '--verify', MESA+suffix], text=True, env=env).strip()
                for suffix in ('^{commit}', '^{tree}'))
    if got != (MESA, MESA_TREE):
        raise ValueError(f'Mesa source in {git_dir} differs from the pinned commit and tree')
    source = parent/f'mesa-{MESA}'
    if source.exists():
        return source
    partial = parent/f'.mesa-{MESA}.partial'
    shutil.rmtree(partial, ignore_errors=True)
    partial.mkdir(parents=True)
    work = git+['--work-tree', str(partial)]
    subprocess.run(work+['read-tree', MESA], check=True, env=env)
    subprocess.run(work+['checkout-index', '-a', '-f'], check=True, env=env, cwd=partial)
    subprocess.run(work+['update-index', '-q', '--refresh'], env=env, cwd=partial)
    if subprocess.run(work+['diff-files', '--quiet'], env=env, cwd=partial).returncode:
        raise ValueError('Mesa checkout differs from its tree')
    (parent/'mesa.index').unlink()
    partial.rename(source)
    return source


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--output', type=Path, default=ROOT/'build/n5.1')
    parser.add_argument('--mesa-git', type=Path, default=ROOT/'build/src-cache/mesa.git',
                        help='bare repository holding the pinned commit (tools/build-xe-userland.py fetches it)')
    parser.add_argument('--llvm', type=Path, default=Path('/opt/homebrew/opt/llvm'))
    parser.add_argument('--developer-dir', type=Path, default=Path('/Applications/Xcode.app/Contents/Developer'))
    parser.add_argument('--jobs', type=int, default=6)
    args = parser.parse_args()
    out = args.output.resolve()
    for name in ('src', 'logs'):
        (out/name).mkdir(parents=True, exist_ok=True)
    if json.loads((HERE/'corpus/pins.json').read_text())['cpu_baseline_mesa']['commit'] != MESA:
        raise ValueError('CPU Mesa pin differs from the audited build recipe')
    if surface_mesa_row() != (MESA, MESA_TREE):
        raise ValueError('CPU Mesa pin differs from the Surface userland (userspace/BigSurfXe/sources.lock)')
    source = checkout_mesa(args.mesa_git.resolve(), out/'src')
    # Audited compatibility change for Apple's bison 2.3, from air2ir3 patch 0002.
    for name in ('src/compiler/glsl/glcpp/glcpp-parse.y', 'src/compiler/glsl/glsl_parser.yy'):
        path = source/name
        data = path.read_text().replace('%define api.pure', '%pure-parser').replace('%define parse.error verbose', '%error-verbose')
        path.write_text(data)
    # This Mesa snapshot handles only weak (optionally fused) ffma in gallivm.
    # AIR/LLVM fma requires one rounding: retain the strong NIR opcode and emit
    # LLVM's mandatory-fusion intrinsic, rather than weakening its semantics.
    gallivm = source/'src/gallium/auxiliary/gallivm/lp_bld_nir_soa.c'
    data = gallivm.read_text()
    anchor = '   case nir_op_ffma_weak:\n'
    strong = '''   case nir_op_ffma: {
      char intrinsic[64];
      LLVMTypeRef type = LLVMTypeOf(src[0]);
      lp_format_intrinsic(intrinsic, sizeof(intrinsic), "llvm.fma", type);
      result = lp_build_intrinsic(builder, intrinsic, type, src, 3, 0);
      break;
   }
'''
    if strong not in data:
        if data.count(anchor) != 1:
            raise ValueError('unexpected gallivm FMA patch context')
        gallivm.write_text(data.replace(anchor, strong+anchor))
    # The linear/AoS fragment emitter cannot load framebuffer outputs. Route
    # these shaders through the general/SoA path, which implements fb_fetch.
    analysis = source/'src/gallium/drivers/llvmpipe/lp_state_fs_analysis.c'
    data = analysis.read_text()
    anchor = '   if (util_bitcount64(shader->info.inputs_read) > LP_MAX_LINEAR_INPUTS)'
    guarded = '   if (shader->info.fs.uses_fbfetch_output)\n      return false;\n\n'+anchor
    if guarded not in data:
        if data.count(anchor) != 1:
            raise ValueError('unexpected llvmpipe framebuffer path patch context')
        analysis.write_text(data.replace(anchor, guarded))
    patched = ['src/compiler/glsl/glcpp/glcpp-parse.y', 'src/compiler/glsl/glsl_parser.yy',
               'src/gallium/auxiliary/gallivm/lp_bld_nir_soa.c', 'src/gallium/drivers/llvmpipe/lp_state_fs_analysis.c']
    build_id = BSN['write_identity'](source, MESA, patched)
    meson = BSN['frontend_targets']()+f'''executable('bigsurf-cpu',
  '{HERE}/frontend/air2nir.cpp', '{HERE}/cpu.cpp',
  include_directories: [inc_include, inc_src, inc_gallium, inc_gallium_aux, include_directories('../compiler/nir', '../compiler', '../gallium/drivers', '../gallium/winsys', '../gallium/include')],
  link_with: [libllvmpipe, libgallium, libws_null, _libnir, libcompiler],
  dependencies: [idep_nir, dep_llvm, dep_thread, dep_zlib, dep_zstd],
  cpp_args: ['-fexceptions', '-fno-rtti'],
  install: false)
'''
    (source/'src/bigsurf/meson.build').write_text(meson)
    main_meson = source/'meson.build'
    entry = "subdir('src/bigsurf')"
    if entry not in main_meson.read_text():
        main_meson.write_text(main_meson.read_text()+'\n'+entry+'\n')
    env = dict(os.environ, PATH=f'{out}/venv/bin:{args.llvm}/bin:'+os.environ['PATH'],
               DEVELOPER_DIR=str(args.developer_dir))
    if not (out/'venv/bin/python').is_file():
        raise ValueError('Create the isolated build venv using README.md before building')
    commands = []

    def run(argv):
        argv = [str(x) for x in argv]
        path = out/'logs'/f'{len(commands)}.log'
        with path.open('wb') as log:
            result = subprocess.run(argv, env=env, stdout=log, stderr=subprocess.STDOUT, timeout=1800)
        commands.append({'argv': argv, 'exit': result.returncode, 'log': str(path.relative_to(out))})
        (out/'commands.json').write_text(json.dumps(commands, indent=2)+'\n')
        if result.returncode:
            raise RuntimeError(f'command failed: {argv[0]}; see {path}')

    options = ['-Dbuildtype=debugoptimized', '-Dplatforms=', '-Dgallium-drivers=llvmpipe', '-Dvulkan-drivers=',
               '-Dopengl=true', '-Dgles1=disabled', '-Dgles2=disabled', '-Dglx=disabled', '-Degl=disabled',
               '-Dgbm=disabled', '-Dllvm=enabled', '-Dshared-llvm=enabled', '-Dtools=', '-Dvideo-codecs=', '-Dzstd=enabled']
    configure = ['meson', 'setup', out/'mesa', source, *options]
    if (out/'mesa/build.ninja').exists():
        configure.append('--reconfigure')
    run(configure)
    run(['ninja', '-C', out/'mesa', '-j', args.jobs, 'src/bigsurf/bigsurf-cpu', 'src/bigsurf/bigsurf-compile-air',
         'src/bigsurf/libbigsurf_air2nir.dylib', 'src/bigsurf/bigsurf-bsn-tests'])
    cpu = out/'mesa/src/bigsurf/bigsurf-cpu'
    sources = {str(p.relative_to(ROOT)): sha(p) for p in sorted(HERE.rglob('*'))
               if p.is_file() and '__pycache__' not in p.parts}
    version = subprocess.check_output([str(args.llvm/'bin/llvm-config'), '--version'], text=True).strip()
    library = out/'mesa/src/bigsurf/libbigsurf_air2nir.dylib'
    record = {'pass': True, 'mesa': MESA, 'mesa_tree': MESA_TREE, 'llvm_version': version, 'bsn_build_id': build_id,
              'library': str(library), 'library_sha256': sha(library),
              'cpu': str(cpu), 'cpu_sha256': sha(cpu), 'sources': sources, 'options': options, 'commands': commands}
    (out/'build.json').write_text(json.dumps(record, indent=2)+'\n')
    print(cpu)


if __name__ == '__main__':
    main()
