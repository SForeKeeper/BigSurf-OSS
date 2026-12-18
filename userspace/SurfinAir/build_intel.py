#!/usr/bin/env python3
"""Build the N3 headless ANV driver and same-revision AIR→NIR test executable on Linux."""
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
# The Mesa source row of userspace/BigSurfXe/sources.lock (the Surface userland): commit and tree.
MESA = 'bffd91947efc1932da99aca69fc540d6d4201b0c'
MESA_TREE = 'ed3f70f9c6b49a2f56fe99e586a842175cd49c67'


def sha(path):
    return hashlib.sha256(path.read_bytes()).hexdigest()


def checkout_mesa(git_dir, parent):
    """Check MESA out of a bare repository (a copy of the userland's build/src-cache/mesa.git) after verifying
    commit and tree, the way tools/build-xe-userland.py checks its sources out."""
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
    parser.add_argument('--mesa-git', type=Path, required=True,
                        help='bare repository holding the pinned commit (copy of build/src-cache/mesa.git)')
    parser.add_argument('--output', type=Path, required=True)
    parser.add_argument('--jobs', type=int, default=6)
    args = parser.parse_args()
    out = args.output.resolve(); out.mkdir(parents=True, exist_ok=True)
    (out/'logs').mkdir(exist_ok=True)
    if json.loads((HERE/'corpus/pins.json').read_text())['cpu_baseline_mesa']['commit'] != MESA:
        raise ValueError('Intel Mesa pin differs from corpus/pins.json')
    source = checkout_mesa(args.mesa_git.resolve(), out)
    # Executable and ICD have separate GLSL type intern pools. A clone retains
    # executable-owned type pointers; re-intern through the ICD's deserializer
    # before optimization (which relies on canonical pointer identity).
    pipeline = source/'src/vulkan/runtime/vk_pipeline.c'
    data = pipeline.read_text()
    anchor = '      clone->options = nir_options;\n'
    canonical = anchor+'      nir_shader_serialize_deserialize(clone);\n'
    if canonical not in data:
        if data.count(anchor) != 1:
            raise ValueError('unexpected same-build NIR type-ownership patch context')
        pipeline.write_text(data.replace(anchor, canonical))
    # BigSurf container ingress (#105 N6.1; the N6.2 ICD patch carries the same change): a private pNext structure on
    # VkPipelineShaderStageCreateInfo (bsn.h) holds a container; the ICD checks its build id and payload digest and
    # deserializes the NIR with the driver's own compiler options, then continues on the internal-NIR path.
    data = pipeline.read_text()
    ingress = [
        ('#include "util/mesa-blake3.h"\n', '''#include "util/mesa-blake3.h"
#include "../../bigsurf/bsn.h"
#include "../../bigsurf/bsn_build_id.h"

static const bsn_pipeline_shader_stage_container_info *
bsn_container_info(const VkPipelineShaderStageCreateInfo *info)
{
   for (const VkBaseInStructure *s = info->pNext; s; s = s->pNext)
      if ((int32_t)s->sType == BSN_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CONTAINER)
         return (const bsn_pipeline_shader_stage_container_info *)s;
   return NULL;
}
'''),
        ('''   if (info->module != VK_NULL_HANDLE)
      return false;

   vk_foreach_struct_const(sType, ext, info->pNext) {''', '''   if (info->module != VK_NULL_HANDLE || bsn_container_info(info))
      return false;

   vk_foreach_struct_const(sType, ext, info->pNext) {'''),
        ('''   nir_shader *builtin_nir = get_builtin_nir(info);
   if (builtin_nir != NULL) {
      nir_validate_shader(builtin_nir, "internal shader");''', '''   const bsn_pipeline_shader_stage_container_info *bsn = bsn_container_info(info);
   if (bsn != NULL) {
      const bsn_container_header *h;
      const void *nir_blob;
      size_t nir_size;
      int rc = bsn_container_view(bsn->data, bsn->size, BSN_MESA_BUILD_ID, &h, &nir_blob, &nir_size, NULL);
      if (rc != BSN_OK)
         return vk_errorf(device, VK_ERROR_UNKNOWN, "BigSurf container refused (%d): this ICD is %s", rc, BSN_MESA_BUILD_ID);
      blake3_hash digest;
      _mesa_blake3_compute((const uint8_t *)bsn->data + h->nir_offset, bsn->size - h->nir_offset, digest);
      if (memcmp(digest, h->payload_blake3, sizeof(digest)) != 0)
         return vk_errorf(device, VK_ERROR_UNKNOWN, "BigSurf container payload digest differs");
      struct blob_reader reader;
      blob_reader_init(&reader, nir_blob, nir_size);
      nir_shader *nir = nir_deserialize(mem_ctx, nir_options, &reader);
      if (nir == NULL || reader.overrun || nir->info.stage != stage) {
         if (nir != NULL)
            ralloc_free(nir);
         return vk_errorf(device, VK_ERROR_UNKNOWN, "BigSurf container NIR does not deserialize for this stage");
      }
      nir_validate_shader(nir, "BigSurf container");
      *nir_out = nir;
      return VK_SUCCESS;
   }

   nir_shader *builtin_nir = get_builtin_nir(info);
   if (builtin_nir != NULL) {
      nir_validate_shader(builtin_nir, "internal shader");'''),
        ('''   const nir_shader *builtin_nir = get_builtin_nir(info);
   if (builtin_nir != NULL) {
      /* Internal NIR module''', '''   const bsn_pipeline_shader_stage_container_info *bsn = bsn_container_info(info);
   if (bsn != NULL) {
      /* The container names the build and carries the serialized NIR. */
      _mesa_blake3_compute(bsn->data, bsn->size, stage_blake3);
      return;
   }

   const nir_shader *builtin_nir = get_builtin_nir(info);
   if (builtin_nir != NULL) {
      /* Internal NIR module'''),
    ]
    for anchor, patched in ingress:
        if patched in data:
            continue
        if data.count(anchor) != 1:
            raise ValueError('unexpected container ingress patch context')
        data = data.replace(anchor, patched)
    pipeline.write_text(data)
    BSN['write_identity'](source, MESA, ['src/vulkan/runtime/vk_pipeline.c'])
    frontend = f"'{HERE}/frontend/air2nir.cpp', '{HERE}/frontend/plugin_adapter.cpp', '{HERE}/frontend/bsn.cpp'"
    (source/'src/bigsurf/meson.build').write_text(BSN['frontend_targets'](", '../vulkan/util'")+f'''executable('bigsurf-intel',
  {frontend}, '{HERE}/intel.cpp',
  include_directories: [inc_include, inc_src, include_directories('.', '../compiler/nir', '../compiler', '../vulkan/util')],
  link_with: [_libnir, libcompiler],
  dependencies: [idep_nir, dep_llvm, dep_thread, dep_zlib, dep_zstd, cpp.find_library('vulkan')],
  cpp_args: ['-fexceptions', '-fno-rtti'], install: false)
''')
    main_meson = source/'meson.build'; entry = "subdir('src/bigsurf')"
    if entry not in main_meson.read_text():
        main_meson.write_text(main_meson.read_text()+'\n'+entry+'\n')
    commands = []

    def run(argv):
        argv = [str(x) for x in argv]; log = out/'logs'/f'{len(commands)}.log'
        with log.open('wb') as stream:
            result = subprocess.run(argv, stdout=stream, stderr=subprocess.STDOUT, timeout=1800)
        commands.append({'argv': argv, 'exit': result.returncode, 'log': str(log.relative_to(out))})
        (out/'commands.json').write_text(json.dumps(commands, indent=2)+'\n')
        if result.returncode:
            raise RuntimeError(f'{argv[0]} failed; see {log}')

    options = ['-Dbuildtype=debugoptimized', '-Dplatforms=', '-Dgallium-drivers=', '-Dvulkan-drivers=intel',
               '-Dopengl=false', '-Dgles1=disabled', '-Dgles2=disabled', '-Dglx=disabled', '-Degl=disabled',
               '-Dgbm=disabled', '-Dllvm=enabled', '-Dshared-llvm=enabled', '-Dtools=', '-Dvideo-codecs=',
               '-Dzstd=enabled', '-Dintel-rt=disabled', '-Dintel-elk=false']
    configure = ['meson', 'setup', out/'mesa', source, *options]
    if (out/'mesa/build.ninja').exists():
        configure.append('--reconfigure')
    run(configure)
    run(['ninja', '-C', out/'mesa', '-j', args.jobs, 'src/bigsurf/bigsurf-intel',
         'src/bigsurf/bigsurf-compile-air', 'src/bigsurf/bigsurf-bsn-tests', 'src/bigsurf/libbigsurf_air2nir.so',
         'src/intel/vulkan/libvulkan_intel.so', 'src/intel/vulkan/intel_devenv_icd.x86_64.json'])
    run(['glslangValidator', '-V', '--target-env', 'vulkan1.2', HERE/'baseline.comp', '-o', out/'baseline.spv'])
    run(['spirv-val', '--target-env', 'vulkan1.2', out/'baseline.spv'])
    binary = out/'mesa/src/bigsurf/bigsurf-intel'; driver = out/'mesa/src/intel/vulkan/libvulkan_intel.so'
    record = {'pass': True, 'mesa': MESA, 'mesa_tree': MESA_TREE,
              'baseline_spirv_sha256': sha(out/'baseline.spv'),
              'executable': str(binary), 'executable_sha256': sha(binary), 'driver': str(driver), 'driver_sha256': sha(driver),
              'icd': str(out/'mesa/src/intel/vulkan/intel_devenv_icd.x86_64.json'),
              'sources': {str(p.relative_to(HERE)): sha(p) for p in sorted(HERE.rglob('*')) if p.is_file() and '__pycache__' not in p.parts},
              'commands': commands, 'options': options}
    (out/'build.json').write_text(json.dumps(record, indent=2)+'\n')
    print(json.dumps({'executable': str(binary), 'icd': record['icd']}))


if __name__ == '__main__':
    main()
