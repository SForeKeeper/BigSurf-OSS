#!/usr/bin/env python3
"""Build the ANV loader kit: the directory a Khronos Vulkan loader application is pointed at with VK_ICD_FILENAMES.

  python3 -I userspace/BigSurfXe/icd/build.py --userland build/xe-userland-NNN \
      --metal-kit build/metal-kit-NNN --output build/vulkan-icd-NNN

Inputs: a passing tools/build-xe-userland.py --platforms macos build (the ICD with VK_EXT_metal_surface and its
manifest), and a Metal kit (userspace/BigSurfMetal/build.py), from which only libdrm.2.dylib is taken.

Why libdrm comes from the Metal kit and not from the userland's stage/lib: the kit's libdrm is the userland's libdrm
source plus userspace/BigSurfMetal/patches 9003-9005. 9003 makes the IOKit route ask for the accelerator the Surface
has (BigSurfAccel; the stage libdrm asks only for BigSurfXeAccel), and 9005 falls back to that route when a process
is denied the /dev/dri nodes. With the stage libdrm such a process enumerates no device and reports no error.

Output <output>/kit/, which tools/stage-xe.py push-userland copies to ~/bigsurf-xe/<output name>/ on the Surface:

  lib/libvulkan_intel.dylib                    the userland's ICD with LC_RPATH @loader_path added, so dyld finds
                                               @rpath/libdrm.2.dylib beside it in any application (the staged ICD
                                               has no LC_RPATH and relies on the loading program's)
  lib/libdrm.2.dylib                           the Metal kit's bytes
  share/vulkan/icd.d/intel_icd.x86_64.json     the userland's manifest (library_path ../../../lib/...), unchanged
  kit.json                                     schema, id, SHA-256 of every other file, the inputs' identities

An application uses it with VK_ICD_FILENAMES=<kit>/share/vulkan/icd.d/intel_icd.x86_64.json. Nothing is signed: the
files are x86_64, which dyld loads unsigned. Never runs a GPU and touches no device. Run with python3 -I.
"""
import argparse
import hashlib
import json
from pathlib import Path
import shutil
import subprocess

TOOL = 'userspace/BigSurfXe/icd/build.py'
ICD = 'lib/libvulkan_intel.dylib'
MANIFEST = 'share/vulkan/icd.d/intel_icd.x86_64.json'
METAL_LIBDRM = 'BigSurfMTLDriver.bundle/Contents/MacOS/libdrm.2.dylib'
# Strings only a libdrm with userspace/BigSurfMetal/patches 9003 and 9005 holds: the accelerator's IOKit name and the
# diagnostic tag of the denied-node fallback.
LIBDRM_MARKERS = (b'BigSurfAccel\0', b'enum-denied-fallback')


def sha256(path):
    return hashlib.sha256(Path(path).read_bytes()).hexdigest()


def build(userland, metal_kit, output):
    record = json.loads((userland / 'build.json').read_text())
    if record.get('pass') is not True or record.get('identity', {}).get('platforms') != 'macos':
        raise SystemExit(f'{userland}: not a passing --platforms macos userland build')
    stage = userland / 'stage'
    for rel in (ICD, MANIFEST):
        if sha256(stage / rel) != record['artifacts']['files'][rel]['sha256']:
            raise SystemExit(f'{stage / rel} differs from its build record')
    libdrm = metal_kit / METAL_LIBDRM
    data = libdrm.read_bytes()
    missing = [m.decode().rstrip('\0') for m in LIBDRM_MARKERS if m not in data]
    if missing:
        # A libdrm without them is the stage libdrm: on the Surface the ICD would then find no device.
        raise SystemExit(f'{libdrm} lacks {missing}: not a libdrm built by userspace/BigSurfMetal/build.py')
    kit = output / 'kit'
    (kit / 'lib').mkdir(parents=True)
    (kit / MANIFEST).parent.mkdir(parents=True)
    shutil.copyfile(stage / ICD, kit / ICD)
    shutil.copyfile(stage / MANIFEST, kit / MANIFEST)
    shutil.copyfile(libdrm, kit / 'lib/libdrm.2.dylib')
    for path in (kit / ICD, kit / 'lib/libdrm.2.dylib'):
        path.chmod(0o755)
    subprocess.run(['xcrun', 'install_name_tool', '-add_rpath', '@loader_path', str(kit / ICD)], check=True)
    files = {p.relative_to(kit).as_posix(): sha256(p) for p in sorted(kit.rglob('*')) if p.is_file()}
    (kit / 'kit.json').write_text(json.dumps({
        'schema': 1, 'tool': TOOL, 'id': output.name, 'files': files,
        'userland': {'input_digest': record.get('input_digest'), 'bsn_build_id': record.get('bsn_build_id'),
                     'icd_sha256': record['artifacts']['files'][ICD]['sha256']},
        'libdrm': {'from': METAL_LIBDRM, 'sha256': sha256(libdrm)}}, indent=2, sort_keys=True) + '\n')
    return kit


def main():
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument('--userland', type=Path, required=True)
    parser.add_argument('--metal-kit', type=Path, required=True)
    parser.add_argument('--output', type=Path, required=True, help='new directory; its name is the kit id')
    args = parser.parse_args()
    print(build(args.userland.resolve(), args.metal_kit.resolve(), args.output.resolve()))


if __name__ == '__main__':
    main()
