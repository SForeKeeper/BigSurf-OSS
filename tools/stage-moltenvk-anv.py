#!/usr/bin/env python3
"""Build the MoltenVK-to-ANV replacement bridge and stage macOS .app bundles (#1038).

  # Build a standalone MoltenVK->ANV bridge directory (x86_64 default, or arm64 for host tests):
  python3 -I tools/stage-moltenvk-anv.py build \
      --wsi-kit build/vulkan-1037-kit \
      --output build/moltenvk-anv-1038

  # Stage a macOS Vulkan/MoltenVK .app bundle to run on ANV and re-sign ad hoc:
  python3 -I tools/stage-moltenvk-anv.py stage-app \
      --app /path/to/App.app \
      --output-app build/App-anv.app \
      --bridge-dir build/moltenvk-anv-1038

How macOS applications use MoltenVK and how each layout is bridged to ANV:
  1. Apps linking or dlopening Khronos `libvulkan.1.dylib` with a bundled
     `Contents/Resources/vulkan/icd.d/MoltenVK_icd.json`: `stage-app` rewrites any
     `MoltenVK_icd.json` manifest to point at `libvulkan_intel.dylib` and installs
     `intel_icd.<arch>.json` alongside it.
  2. Apps linking `@rpath/libMoltenVK.dylib` directly (two-level Mach-O imports of core
     Vulkan 1.0-1.4 and WSI symbols) or dlopening `libMoltenVK.dylib` and resolving via
     `vkGetInstanceProcAddr`: `build` compiles `userspace/BigSurfXe/moltenvk-bridge/mvk_anv_bridge.m`
     together with typed C forwarders generated from the locked `vk.xml` registry for every
     remaining symbol exported by `libvulkan.1.dylib`. At runtime `libMoltenVK.dylib` points
     `VK_DRIVER_FILES` at the bundled ANV manifest, translates `VK_MVK_macos_surface` and
     portability flags, answers optional `vk*MVK` configuration queries with `VK_SUCCESS`,
     and delegates execution to sibling `libvulkan.1.dylib` -> `libvulkan_intel.dylib`.
"""
import argparse
import hashlib
import json
import os
from pathlib import Path
import plistlib
import re
import runpy
import shutil
import subprocess
import tarfile
import xml.etree.ElementTree as ET

ROOT = Path(__file__).resolve().parents[1]
BRIDGE_SRC = ROOT / 'userspace/BigSurfXe/moltenvk-bridge/mvk_anv_bridge.m'
LOCK_PATH = ROOT / 'userspace/BigSurfXe/sources.lock'
DEFAULT_XCODE = Path('/Applications/Xcode.app/Contents/Developer')
TOOL_ID = 'tools/stage-moltenvk-anv.py'

INTERCEPTED_VK_SYMBOLS = frozenset({
    'vkGetInstanceProcAddr',
    'vkGetDeviceProcAddr',
    'vkEnumerateInstanceExtensionProperties',
    'vkCreateInstance',
    'vkCreateDevice',
    'vkCreateMacOSSurfaceMVK',
    'vkGetMoltenVKConfigurationMVK',
    'vkSetMoltenVKConfigurationMVK',
    'vkGetVersionStringsMVK',
    'vkGetPhysicalDeviceMetalFeaturesMVK',
    'vkGetPerformanceStatisticsMVK',
})
SYSTEM_PREFIXES = ('/usr/lib/', '/System/Library/')


def sha256(path):
    hasher = hashlib.sha256()
    with Path(path).open('rb') as stream:
        for block in iter(lambda: stream.read(1024 * 1024), b''):
            hasher.update(block)
    return hasher.hexdigest()


def main_checkout_root():
    if len(ROOT.parts) >= 2 and ROOT.parent.name == '.worktrees':
        return ROOT.parents[1]
    return ROOT


def clean_env(developer_dir, tmp_dir):
    Path(tmp_dir).mkdir(parents=True, exist_ok=True)
    return {
        'PATH': '/usr/bin:/bin:/usr/sbin:/sbin',
        'HOME': os.environ.get('HOME', '/var/empty'),
        'LANG': 'C',
        'LC_ALL': 'C',
        'TMPDIR': str(tmp_dir),
        'DEVELOPER_DIR': str(Path(developer_dir).resolve()),
        'ZERO_AR_DATE': '1',
    }


def run_cmd(argv, *, env, cwd=None):
    argv = [str(a) for a in argv]
    res = subprocess.run(argv, cwd=cwd, env=env, capture_output=True, text=True)
    if res.returncode != 0:
        raise SystemExit(f'command failed ({res.returncode}): {" ".join(argv)}\n{res.stderr[-3000:]}')
    return res.stdout


def parse_sources_lock():
    b1 = runpy.run_path(str(ROOT / 'tools/build-xe-userland.py'))
    return b1['parse_lock'](LOCK_PATH.read_text())


def locked_vulkan_headers_tarball(lock):
    row = lock['archives'].get('vulkan-headers')
    if not row:
        raise SystemExit('sources.lock has no archive row for vulkan-headers')
    tag = row['url'].rsplit('/', 1)[-1]
    for root in (ROOT, main_checkout_root()):
        cand = root / 'build/vulkan-src-cache' / f'Vulkan-Headers-{tag}'
        if cand.is_file():
            if sha256(cand) != row['sha256']:
                raise SystemExit(f'{cand}: sha256 mismatch against sources.lock')
            return cand
    raise SystemExit('Vulkan-Headers tarball missing from build/vulkan-src-cache/; run tools/build-vulkan-wsi-tools.py')


def load_vk_xml_signatures(headers_tarball):
    """Parses C return types and parameter lists for all Vulkan commands from vk.xml."""
    with tarfile.open(headers_tarball, 'r:*') as tf:
        member = next(m for m in tf.getmembers() if m.name.endswith('/registry/vk.xml'))
        xml_root = ET.parse(tf.extractfile(member)).getroot()

    commands = {}
    aliases = {}
    for cmd in xml_root.findall('./commands/command'):
        if cmd.attrib.get('api') == 'vulkansc':
            continue
        if 'alias' in cmd.attrib:
            aliases[cmd.attrib['name']] = cmd.attrib['alias']
            continue
        proto = cmd.find('proto')
        if proto is None:
            continue
        name = (proto.findtext('name') or '').strip()
        if not name:
            continue
        proto_text = ''.join(proto.itertext())
        ret_type = ' '.join(proto_text[:proto_text.rfind(name)].split())
        params = []
        for param in cmd.findall('param'):
            if param.attrib.get('api') == 'vulkansc':
                continue
            pname = (param.findtext('name') or '').strip()
            full_decl = ' '.join(''.join(param.itertext()).split())
            params.append((full_decl, pname))
        commands[name] = (ret_type, params)

    for alias_name, target_name in aliases.items():
        if target_name in commands:
            commands[alias_name] = commands[target_name]
    return commands


def extract_headers_tree(headers_tarball, dest_dir):
    dest_dir.mkdir(parents=True, exist_ok=True)
    with tarfile.open(headers_tarball, 'r:*') as tf:
        for member in tf.getmembers():
            if '/include/' in member.name:
                rel = member.name.split('/include/', 1)[1]
                if not rel:
                    continue
                rel_path = Path(rel)
                if rel_path.is_absolute() or '..' in rel_path.parts:
                    raise SystemExit(f'unsafe path in {headers_tarball}: {member.name}')
                target = dest_dir / rel_path
                if member.isdir():
                    target.mkdir(parents=True, exist_ok=True)
                elif member.isfile():
                    target.parent.mkdir(parents=True, exist_ok=True)
                    with tf.extractfile(member) as src, target.open('wb') as out:
                        shutil.copyfileobj(src, out)
    return dest_dir


def fallback_return_expr(ret_type):
    if ret_type == 'void':
        return ''
    if ret_type == 'VkResult':
        return 'VK_ERROR_INITIALIZATION_FAILED'
    if ret_type.endswith('*'):
        return 'NULL'
    return '((' + ret_type + ')0)'


def generate_forwarders_inc(loader_dylib, vk_commands, nm_bin, env):
    """Generates exact C forwarding functions for every _vk* symbol exported by `loader_dylib`
    that is not already defined in mvk_anv_bridge.m."""
    raw_exports = run_cmd([nm_bin, '-g', '-U', '-j', loader_dylib], env=env).split()
    vk_exports = sorted({sym[1:] for sym in raw_exports if sym.startswith('_vk')})
    lines = ['/* Generated by tools/stage-moltenvk-anv.py from locked vk.xml and libvulkan.1.dylib exports. */']
    forwarded = []
    for name in vk_exports:
        if name in INTERCEPTED_VK_SYMBOLS or name.startswith('vk_icd'):
            continue
        if name not in vk_commands:
            continue
        ret_type, params = vk_commands[name]
        decl_args = ', '.join(decl for decl, _ in params) if params else 'void'
        call_args = ', '.join(pname for _, pname in params)
        typedef_name = f'PFN_mvk_fwd_{name}'
        fallback = fallback_return_expr(ret_type)
        ret_kw = '' if ret_type == 'void' else 'return '
        null_stmt = 'return;' if ret_type == 'void' else f'return {fallback};'
        lines += [
            f'typedef {ret_type} (VKAPI_PTR *{typedef_name})({decl_args});',
            f'MVK_EXPORT {ret_type} VKAPI_CALL {name}({decl_args}) {{',
            f'    static {typedef_name} fn = NULL;',
            '    if (__builtin_expect(fn == NULL, 0)) {',
            f'        fn = ({typedef_name})mvk_bridge_resolve_loader_symbol("{name}");',
            '        if (!fn) {',
            f'            {null_stmt}',
            '        }',
            '    }',
            f'    {ret_kw}fn({call_args});',
            '}',
            '',
        ]
        forwarded.append(name)
    return '\n'.join(lines) + '\n', forwarded


def macho_rpaths(path, otool_bin, env):
    out = run_cmd([otool_bin, '-l', path], env=env)
    return re.findall(r'cmd LC_RPATH\n\s*cmdsize \d+\n\s*path (\S+)', out)


def macho_deps(path, otool_bin, env):
    lines = [l.strip() for l in run_cmd([otool_bin, '-L', path], env=env).splitlines()[1:] if l.strip()]
    names = [l.split(' (')[0] for l in lines]
    return (names[0] if names else None), names[1:]


def macho_uuid(path, dwarfdump_bin, env):
    out = run_cmd([dwarfdump_bin, '--uuid', path], env=env).strip()
    match = re.search(r'UUID:\s*([0-9A-F-]+)', out, re.I)
    return match.group(1).upper() if match else None


def resolve_stack_inputs(wsi_kit=None, arm64_host_dir=None, arch='x86_64'):
    if arch == 'x86_64':
        if not wsi_kit:
            raise SystemExit('--wsi-kit is required when --arch is x86_64')
        kit = Path(wsi_kit).resolve()
        if (kit / 'kit/kit.json').is_file():
            kit = kit / 'kit'
        return {
            'loader': kit / 'lib/libvulkan.1.dylib',
            'icd': kit / 'lib/libvulkan_intel.dylib',
            'libdrm': kit / 'lib/libdrm.2.dylib',
            'manifest': kit / 'share/vulkan/icd.d/intel_icd.x86_64.json',
            'manifest_name': 'intel_icd.x86_64.json',
        }
    if not arm64_host_dir:
        raise SystemExit('--arm64-host-dir is required when --arch is arm64')
    host = Path(arm64_host_dir).resolve()
    manifests = sorted((host / 'userland/stage/share/vulkan/icd.d').glob('*.json'))
    if len(manifests) != 1:
        raise SystemExit(f'expected one ICD manifest under {host}, found {manifests}')
    return {
        'loader': host / 'loader/lib/libvulkan.1.dylib',
        'icd': host / 'userland/stage/lib/libvulkan_intel.dylib',
        'libdrm': host / 'userland/stage/lib/libdrm.2.dylib',
        'manifest': manifests[0],
        'manifest_name': manifests[0].name,
    }


def build_bridge(output, *, arch, inputs, developer_dir=DEFAULT_XCODE):
    output = Path(output).resolve()
    if output.exists():
        raise SystemExit(f'{output} already exists; choose a new directory or remove it first')
    for key in ('loader', 'icd', 'libdrm', 'manifest'):
        if not Path(inputs[key]).is_file():
            raise SystemExit(f'missing input {key}: {inputs[key]}')

    lock = parse_sources_lock()
    macos_min = lock['target']['macos-min']
    headers_tar = locked_vulkan_headers_tarball(lock)
    vk_commands = load_vk_xml_signatures(headers_tar)

    work = output / 'work'
    env = clean_env(developer_dir, work / 'tmp')
    sdk_path = run_cmd(['/usr/bin/xcrun', '--sdk', 'macosx', '--show-sdk-path'], env=env).strip()
    tools = {
        n: run_cmd(['/usr/bin/xcrun', '-f', n], env=env).strip()
        for n in ('clang', 'nm', 'otool', 'lipo', 'install_name_tool', 'dwarfdump')
    }

    inc_dir = extract_headers_tree(headers_tar, work / 'include')
    gen_dir = work / 'gen'
    gen_dir.mkdir(parents=True, exist_ok=True)
    inc_text, forwarded = generate_forwarders_inc(inputs['loader'], vk_commands, tools['nm'], env)
    (gen_dir / 'mvk_generated_forwards.inc').write_text(inc_text)

    lib_dir = output / 'lib'
    icd_dir = output / 'share/vulkan/icd.d'
    lib_dir.mkdir(parents=True, exist_ok=True)
    icd_dir.mkdir(parents=True, exist_ok=True)

    mvk_dylib = lib_dir / 'libMoltenVK.dylib'
    run_cmd([
        tools['clang'],
        '-target', f'{arch}-apple-macos{macos_min}',
        '-isysroot', sdk_path,
        '-std=gnu11',
        '-fobjc-arc',
        '-O2',
        '-fvisibility=hidden',
        '-Wall', '-Wextra', '-Werror', '-Wstrict-prototypes',
        f'-ffile-prefix-map={ROOT}=.',
        f'-ffile-prefix-map={output}=.',
        f'-I{inc_dir}',
        f'-I{gen_dir}',
        '-dynamiclib',
        '-Wl,-dead_strip',
        '-Wl,-install_name,@rpath/libMoltenVK.dylib',
        '-Wl,-rpath,@loader_path',
        BRIDGE_SRC,
        '-framework', 'AppKit',
        '-framework', 'QuartzCore',
        '-framework', 'Foundation',
        '-o', mvk_dylib,
    ], env=env)
    mvk_dylib.chmod(0o755)

    # Copy companion runtime libraries alongside libMoltenVK.dylib so a staged directory is complete.
    shutil.copyfile(inputs['loader'], lib_dir / 'libvulkan.1.dylib')
    shutil.copyfile(inputs['icd'], lib_dir / 'libvulkan_intel.dylib')
    shutil.copyfile(inputs['libdrm'], lib_dir / 'libdrm.2.dylib')
    for name in ('libvulkan.1.dylib', 'libvulkan_intel.dylib', 'libdrm.2.dylib'):
        (lib_dir / name).chmod(0o755)
    if '@loader_path' not in macho_rpaths(lib_dir / 'libvulkan_intel.dylib', tools['otool'], env):
        run_cmd([tools['install_name_tool'], '-add_rpath', '@loader_path', lib_dir / 'libvulkan_intel.dylib'], env=env)

    manifest_data = json.loads(Path(inputs['manifest']).read_text())
    manifest_data['ICD']['library_path'] = '../../../lib/libvulkan_intel.dylib'
    manifest_out = icd_dir / inputs['manifest_name']
    manifest_out.write_text(json.dumps(manifest_data, indent=4, sort_keys=True) + '\n')

    # Audit architecture, install_name, dependencies, and exported symbols.
    run_cmd([tools['lipo'], '-verify_arch', arch, mvk_dylib], env=env)
    inst_id, deps = macho_deps(mvk_dylib, tools['otool'], env)
    if inst_id != '@rpath/libMoltenVK.dylib':
        raise SystemExit(f'unexpected install_name {inst_id!r}')
    bad_deps = [d for d in deps if not d.startswith(SYSTEM_PREFIXES)]
    if bad_deps:
        raise SystemExit(f'libMoltenVK.dylib links unexpected non-system libraries: {bad_deps}')
    exports = set(run_cmd([tools['nm'], '-g', '-U', '-j', mvk_dylib], env=env).split())
    for must in ('_vkGetInstanceProcAddr', '_vkCreateInstance', '_vkCreateMetalSurfaceEXT',
                 '_vkCreateMacOSSurfaceMVK', '_vkGetMoltenVKConfigurationMVK', '_vkCreateSwapchainKHR'):
        if must not in exports:
            raise SystemExit(f'libMoltenVK.dylib missing export {must}')

    shutil.rmtree(work)
    record = {
        'schema': 1,
        'tool': TOOL_ID,
        'tool_sha256': sha256(Path(__file__)),
        'bridge_source_sha256': sha256(BRIDGE_SRC),
        'arch': arch,
        'macos_min': macos_min,
        'forwarded_symbol_count': len(forwarded),
        'intercepted_symbols': sorted(INTERCEPTED_VK_SYMBOLS),
        'manifest_name': inputs['manifest_name'],
        'files': {
            p.relative_to(output).as_posix(): {
                'sha256': sha256(p),
                'bytes': p.stat().st_size,
                'uuid': macho_uuid(p, tools['dwarfdump'], env) if p.suffix == '.dylib' else None,
            }
            for p in sorted(output.rglob('*')) if p.is_file()
        },
    }
    (output / 'build.json').write_text(json.dumps(record, indent=2, sort_keys=True) + '\n')
    return record


def stage_app_bundle(src_app, *, output_app, in_place, bridge_dir, developer_dir=DEFAULT_XCODE):
    src_app = Path(src_app).resolve()
    bridge_dir = Path(bridge_dir).resolve()
    meta = json.loads((bridge_dir / 'build.json').read_text())
    arch = meta['arch']
    manifest_name = meta['manifest_name']

    if in_place:
        if output_app:
            raise SystemExit('cannot combine --in-place and --output-app')
        dst_app = src_app
    else:
        if not output_app:
            raise SystemExit('pass --output-app <New.app> or --in-place')
        dst_app = Path(output_app).resolve()
        if dst_app.exists():
            raise SystemExit(f'{dst_app} already exists')
        shutil.copytree(src_app, dst_app, symlinks=True)

    contents = dst_app / 'Contents'
    info_plist = contents / 'Info.plist'
    if not info_plist.is_file():
        raise SystemExit(f'{dst_app}: missing Contents/Info.plist')
    info = plistlib.loads(info_plist.read_bytes())
    exe_name = info.get('CFBundleExecutable')
    if not exe_name or not (contents / 'MacOS' / exe_name).is_file():
        raise SystemExit(f'{dst_app}: missing executable Contents/MacOS/{exe_name}')
    exe_path = contents / 'MacOS' / exe_name

    env = clean_env(developer_dir, dst_app.parent)
    otool_bin = run_cmd(['/usr/bin/xcrun', '-f', 'otool'], env=env).strip()
    int_bin = run_cmd(['/usr/bin/xcrun', '-f', 'install_name_tool'], env=env).strip()

    frameworks = contents / 'Frameworks'
    frameworks.mkdir(parents=True, exist_ok=True)
    replaced = []
    # Replace any pre-existing MoltenVK dylib inside Contents/ (e.g. Frameworks/ or MacOS/).
    for existing in sorted(contents.rglob('libMoltenVK*.dylib')):
        if existing.is_symlink():
            existing.unlink()
        shutil.copyfile(bridge_dir / 'lib/libMoltenVK.dylib', existing)
        existing.chmod(0o755)
        replaced.append(existing.relative_to(dst_app).as_posix())
        # If an app placed libMoltenVK.dylib outside Contents/Frameworks (such as Contents/MacOS),
        # keep libvulkan.1.dylib beside it so @loader_path resolves without extra RPATH edits.
        if existing.parent != frameworks:
            for companion in ('libvulkan.1.dylib', 'libvulkan_intel.dylib', 'libdrm.2.dylib'):
                shutil.copyfile(bridge_dir / 'lib' / companion, existing.parent / companion)
                (existing.parent / companion).chmod(0o755)

    for lib_name in ('libMoltenVK.dylib', 'libvulkan.1.dylib', 'libvulkan_intel.dylib', 'libdrm.2.dylib'):
        dst_lib = frameworks / lib_name
        if dst_lib.is_symlink():
            dst_lib.unlink()
        shutil.copyfile(bridge_dir / 'lib' / lib_name, dst_lib)
        dst_lib.chmod(0o755)

    # Install ANV ICD manifest under Contents/Resources/vulkan/icd.d/ and redirect any MoltenVK_icd.json.
    res_icd_dir = contents / 'Resources/vulkan/icd.d'
    res_icd_dir.mkdir(parents=True, exist_ok=True)
    icd_json = {
        'ICD': {
            'api_version': '1.4.363',
            'library_path': '../../../Frameworks/libvulkan_intel.dylib',
        },
        'file_format_version': '1.0.1',
    }
    (res_icd_dir / manifest_name).write_text(json.dumps(icd_json, indent=4, sort_keys=True) + '\n')

    rewritten_manifests = []
    if (contents / 'Resources').is_dir():
        for cand in sorted((contents / 'Resources').rglob('*MoltenVK*icd*.json')):
            rel_depth = len(cand.parent.relative_to(contents).parts)
            back = '/'.join(['..'] * rel_depth)
            cand_data = dict(icd_json)
            cand_data['ICD'] = dict(icd_json['ICD'], library_path=f'{back}/Frameworks/libvulkan_intel.dylib')
            cand.write_text(json.dumps(cand_data, indent=4, sort_keys=True) + '\n')
            rewritten_manifests.append(cand.relative_to(dst_app).as_posix())

    # Ensure the app executable searches @executable_path/../Frameworks.
    rpaths = macho_rpaths(exe_path, otool_bin, env)
    if '@executable_path/../Frameworks' not in rpaths and '@loader_path/../Frameworks' not in rpaths:
        run_cmd([int_bin, '-add_rpath', '@executable_path/../Frameworks', exe_path], env=env)

    # Sign inner dylibs first, then deep-sign the bundle ad hoc and verify strict signature.
    for dylib in sorted(contents.rglob('*.dylib')):
        if not dylib.is_symlink():
            run_cmd(['/usr/bin/codesign', '--force', '-s', '-', dylib], env=env)
    run_cmd(['/usr/bin/codesign', '--force', '--deep', '-s', '-', dst_app], env=env)
    run_cmd(['/usr/bin/codesign', '--verify', '--strict', '--deep', dst_app], env=env)

    return {
        'staged_app': str(dst_app),
        'arch': arch,
        'executable': exe_path.relative_to(dst_app).as_posix(),
        'replaced_moltenvk': replaced,
        'rewritten_manifests': rewritten_manifests,
        'anv_manifest': (res_icd_dir / manifest_name).relative_to(dst_app).as_posix(),
    }


def main():
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    sub = parser.add_subparsers(dest='cmd', required=True)

    p_build = sub.add_parser('build', help='compile libMoltenVK.dylib replacement bridge and stage runtime libs')
    p_build.add_argument('--arch', choices=('x86_64', 'arm64'), default='x86_64')
    p_build.add_argument('--wsi-kit', type=Path, help='x86_64 vulkan-1037-kit directory')
    p_build.add_argument('--arm64-host-dir', type=Path, help='arm64 host stack from build-vulkan-wsi-tools.py')
    p_build.add_argument('--output', type=Path, required=True)
    p_build.add_argument('--developer-dir', type=Path, default=DEFAULT_XCODE)

    p_stage = sub.add_parser('stage-app', help='replace MoltenVK in a .app bundle with the ANV bridge and re-sign')
    p_stage.add_argument('--app', type=Path, required=True, help='input .app bundle')
    p_stage.add_argument('--output-app', type=Path, help='new output .app bundle path')
    p_stage.add_argument('--in-place', action='store_true', help='modify --app in place')
    p_stage.add_argument('--bridge-dir', type=Path, required=True, help='output of stage-moltenvk-anv.py build')
    p_stage.add_argument('--developer-dir', type=Path, default=DEFAULT_XCODE)

    args = parser.parse_args()
    if args.cmd == 'build':
        inputs = resolve_stack_inputs(wsi_kit=args.wsi_kit, arm64_host_dir=args.arm64_host_dir, arch=args.arch)
        res = build_bridge(args.output, arch=args.arch, inputs=inputs, developer_dir=args.developer_dir)
        print(json.dumps({
            'output': str(args.output.resolve()),
            'arch': res['arch'],
            'forwarded_symbol_count': res['forwarded_symbol_count'],
            'libMoltenVK_sha256': res['files']['lib/libMoltenVK.dylib']['sha256'],
            'libMoltenVK_uuid': res['files']['lib/libMoltenVK.dylib']['uuid'],
        }, indent=2))
    elif args.cmd == 'stage-app':
        res = stage_app_bundle(
            args.app,
            output_app=args.output_app,
            in_place=args.in_place,
            bridge_dir=args.bridge_dir,
            developer_dir=args.developer_dir,
        )
        print(json.dumps(res, indent=2))


if __name__ == '__main__':
    main()
