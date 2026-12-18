#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
"""Stage the x86_64 WoW64 Wine + DXVK + VKD3D-Proton runtime kit on ANV (#1039, #1040).

  python3 -I tools/stage-wine-dxvk.py build \
      --wsi-kit build/vulkan-1037-kit \
      --output build/wine-dxvk-1039-kit

  python3 -I tools/stage-wine-dxvk.py verify \
      --kit build/wine-dxvk-1039-kit

How Wine on macOS loads Vulkan and how this kit routes it to ANV:
  1. Upstream Wine's macOS Unix driver (`Contents/Resources/wine/lib/wine/x86_64-unix/win32u.so`,
     `vulkan_init_once`) calls `dlopen("libMoltenVK.dylib", RTLD_NOW)` — never `libvulkan.1.dylib` —
     and carries `LC_RPATH` `@loader_path/../../` (`Contents/Resources/wine/lib/`), where upstream
     `Wine Stable.app` bundles a Metal-backed `libMoltenVK.dylib`. Pointing `DYLD_FALLBACK_LIBRARY_PATH`
     alone at `libvulkan.1.dylib` would still hit that `@rpath` MoltenVK binary.
  2. `stage-wine-dxvk.py` replaces `Contents/Resources/wine/lib/libMoltenVK.dylib` with the x86_64
     MoltenVK-to-ANV forwarder from `tools/stage-moltenvk-anv.py` (#1038) and installs Khronos
     `libvulkan.1.dylib` (1.4.363), WSI `libvulkan_intel.dylib`, patched `libdrm.2.dylib`, and
     `share/vulkan/icd.d/intel_icd.x86_64.json` inside `Contents/Resources/wine/`.
  3. Wine's Cocoa window driver (`winemac.so`, `macdrv_VulkanInit` / `macdrv_vulkan_surface_create`)
     attaches a `CAMetalLayer` backed by `MTLCreateSystemDefaultDevice()` (`BigSurfMTLDevice`) and
     resolves `vkCreateMetalSurfaceEXT` (`VK_EXT_metal_surface`, falling back to `VK_MVK_macos_surface`
     only if `VK_EXT_metal_surface` is absent). Both resolve through `libMoltenVK.dylib` -> Khronos
     `libvulkan.1.dylib` -> ANV `wsi_CreateMetalSurfaceEXT` zero-CPU-copy IOSurface presentation.

Cross-compilation and host execution safety:
  - `d3d11_probe.exe` (64-bit PE32+ D3D11 + HLSL `vs_4_0`/`ps_4_0`) and `d3d9_probe.exe` (32-bit PE32
    WoW64 D3D9) are cross-compiled with pinned `arm64` LLVM `clang`, `llvm-dlltool`, and `lld-link`
    (`rust-lld -flavor link` when standalone `lld` is absent).
  - Every host executable run by this script is checked for a native host Mach-O slice before
    `subprocess.run`; no `x86_64` or Windows PE binary is ever executed on an Apple Silicon build host.
"""
import argparse
import hashlib
import json
import os
from pathlib import Path
import platform
import re
import runpy
import shutil
import stat
import struct
import subprocess
import tarfile
import urllib.request

ROOT = Path(__file__).resolve().parents[1]
LOCK_PATH = ROOT / 'userspace/BigSurfXe/sources.lock'
PROBE_DIR = ROOT / 'userspace/BigSurfXe/wine-probe'
D3D11_PROBE_SRC = PROBE_DIR / 'd3d11_probe.c'
D3D9_PROBE_SRC = PROBE_DIR / 'd3d9_probe.c'
DEFAULT_XCODE = Path('/Applications/Xcode.app/Contents/Developer')
TOOL_ID = 'tools/stage-wine-dxvk.py'

LOCKED_ARCHIVES = ('wine-stable', 'dxvk', 'vkd3d-proton')
DXVK_DLLS = ('d3d8.dll', 'd3d9.dll', 'd3d10core.dll', 'd3d11.dll', 'dxgi.dll')
VKD3D_DLLS = ('d3d12.dll', 'd3d12core.dll')

WINE_REL_ROOT = 'Wine Stable.app/Contents/Resources/wine'
SYSTEM_PREFIXES = ('/usr/lib/', '/System/Library/')
# Upstream Wine links these two optional DirectShow/WMF Unix plugins against external
# `/Library/Frameworks/GStreamer.framework/Libraries` via `@rpath`; ntdll dlopens them
# lazily only for WMF video playback and ignores load failure when GStreamer is absent.
OPTIONAL_GSTREAMER_UNIX_MODULES = frozenset({'winedmo.so', 'winegstreamer.so'})

IMAGE_FILE_MACHINE_I386 = 0x014C
IMAGE_FILE_MACHINE_AMD64 = 0x8664
IMAGE_SUBSYSTEM_WINDOWS_CUI = 3

CPU_TYPE_X86_64 = 0x01000007
CPU_TYPE_ARM64 = 0x0100000C
MACHO_THIN_LE = {0xFEEDFACE, 0xFEEDFACF}
MACHO_THIN_BE = {0xCEFAEDFE, 0xCFFAEDFE}
MACHO_FAT_MAGICS = {0xCAFEBABE, 0xCAFEBABF}

KERNEL32_EXPORTS_X64 = (
    'CloseHandle',
    'CreateFileA',
    'ExitProcess',
    'GetCommandLineA',
    'GetModuleHandleA',
    'GetProcessHeap',
    'GetStdHandle',
    'HeapAlloc',
    'HeapFree',
    'QueryPerformanceCounter',
    'QueryPerformanceFrequency',
    'Sleep',
    'WriteFile',
)
USER32_EXPORTS_X64 = (
    'CreateWindowExA',
    'DefWindowProcA',
    'DestroyWindow',
    'DispatchMessageA',
    'GetClientRect',
    'PeekMessageA',
    'PostQuitMessage',
    'RegisterClassA',
    'ShowWindow',
    'TranslateMessage',
    'UpdateWindow',
)
D3D11_EXPORTS_X64 = ('D3D11CreateDeviceAndSwapChain',)
D3DCOMPILER_EXPORTS_X64 = ('D3DCompile',)

KERNEL32_STDCALL_X86 = (
    'CloseHandle@4',
    'CreateFileA@28',
    'ExitProcess@4',
    'GetCommandLineA@0',
    'GetModuleHandleA@4',
    'GetProcessHeap@0',
    'GetStdHandle@4',
    'HeapAlloc@12',
    'HeapFree@12',
    'QueryPerformanceCounter@4',
    'QueryPerformanceFrequency@4',
    'Sleep@4',
    'WriteFile@20',
)
USER32_STDCALL_X86 = (
    'CreateWindowExA@48',
    'DefWindowProcA@16',
    'DestroyWindow@4',
    'DispatchMessageA@4',
    'PeekMessageA@20',
    'PostQuitMessage@4',
    'RegisterClassA@4',
    'ShowWindow@8',
    'TranslateMessage@4',
    'UpdateWindow@4',
)
D3D9_STDCALL_X86 = ('Direct3DCreate9@4',)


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


def vulkan_cache_dir():
    local = ROOT / 'build/vulkan-src-cache'
    if local.exists():
        return local
    shared = main_checkout_root() / 'build/vulkan-src-cache'
    shared.mkdir(parents=True, exist_ok=True)
    return shared


def host_expected_cputype():
    machine = platform.machine()
    if machine == 'arm64':
        return CPU_TYPE_ARM64
    if machine == 'x86_64':
        return CPU_TYPE_X86_64
    raise SystemExit(f'unsupported host architecture: {machine}')


def macho_cputypes(path):
    """Reads Mach-O thin or universal header CPU types without invoking external tools."""
    data = Path(path).read_bytes()[:4096]
    if len(data) < 8:
        return None
    magic_be = struct.unpack('>I', data[:4])[0]
    magic_le = struct.unpack('<I', data[:4])[0]
    if magic_le in MACHO_THIN_LE:
        cputype = struct.unpack('<I', data[4:8])[0]
        return {cputype}
    if magic_be in MACHO_THIN_BE:
        cputype = struct.unpack('>I', data[4:8])[0]
        return {cputype}
    if magic_be in MACHO_FAT_MAGICS:
        nfat = struct.unpack('>I', data[4:8])[0]
        stride = 20 if magic_be == 0xCAFEBABE else 32
        if nfat == 0 or nfat > 16 or len(data) < 8 + nfat * stride:
            return None
        out = set()
        for idx in range(nfat):
            off = 8 + idx * stride
            out.add(struct.unpack('>I', data[off:off + 4])[0])
        return out
    return None


def assert_host_executable_safe(exe_path):
    """Refuses to execute foreign-architecture Mach-O or Windows PE binaries on the host."""
    resolved = Path(exe_path).resolve()
    if not resolved.is_file():
        raise SystemExit(f'host tool missing: {exe_path}')
    head = resolved.read_bytes()[:4]
    if head[:2] == b'MZ':
        raise SystemExit(f'refusing to execute Windows PE binary on build host: {resolved}')
    if head[:2] == b'#!':
        return
    cputypes = macho_cputypes(resolved)
    if cputypes is None:
        raise SystemExit(f'unrecognized executable format for host tool: {resolved}')
    want = host_expected_cputype()
    if want not in cputypes:
        raise SystemExit(
            f'refusing to execute non-native Mach-O binary {resolved} (cputypes={sorted(hex(c) for c in cputypes)}) '
            f'on {platform.machine()} host'
        )


def clean_env(developer_dir, tmp_dir):
    Path(tmp_dir).mkdir(parents=True, exist_ok=True)
    return {
        'PATH': '/opt/homebrew/bin:/usr/bin:/bin:/usr/sbin:/sbin',
        'HOME': os.environ.get('HOME', '/var/empty'),
        'LANG': 'C',
        'LC_ALL': 'C',
        'TMPDIR': str(tmp_dir),
        'DEVELOPER_DIR': str(Path(developer_dir).resolve()),
        'ZERO_AR_DATE': '1',
        'PYTHONDONTWRITEBYTECODE': '1',
    }


def run_cmd(argv, *, env, cwd=None):
    argv = [str(a) for a in argv]
    exe = Path(argv[0])
    if not exe.is_absolute():
        found = shutil.which(argv[0], path=env.get('PATH'))
        if not found:
            raise SystemExit(f'host tool not found in PATH: {argv[0]}')
        exe = Path(found)
        argv[0] = str(exe)
    assert_host_executable_safe(exe)
    res = subprocess.run(argv, cwd=cwd, env=env, capture_output=True, text=True)
    if res.returncode != 0:
        raise SystemExit(f'command failed ({res.returncode}): {" ".join(argv)}\n{res.stderr[-3000:]}')
    return res.stdout


def parse_sources_lock(lock_path=LOCK_PATH):
    b1 = runpy.run_path(str(ROOT / 'tools/build-xe-userland.py'))
    return b1['parse_lock'](Path(lock_path).read_text())


def archive_cache_filename(name, url):
    leaf = url.rsplit('/', 1)[-1]
    if leaf.startswith(name):
        return leaf
    return f'{name}-{leaf}'


def fetch_and_verify_archives(lock, cache_dir):
    cache_dir = Path(cache_dir)
    cache_dir.mkdir(parents=True, exist_ok=True)
    resolved = {}
    for name in LOCKED_ARCHIVES:
        row = lock['archives'].get(name)
        if not row:
            raise SystemExit(f'sources.lock lacks archive row {name!r}')
        url = row['url']
        dest = cache_dir / archive_cache_filename(name, url)
        if not dest.is_file():
            tmp = dest.with_suffix(dest.suffix + '.part')
            urllib.request.urlretrieve(url, tmp)
            tmp.replace(dest)
        got = sha256(dest)
        if got != row['sha256']:
            raise SystemExit(f'{dest}: sha256 {got} != locked {row["sha256"]}')
        resolved[name] = {'path': dest, 'url': url, 'sha256': got}
    return resolved


def discover_pe_linker(explicit_lld=None):
    """Finds a native host COFF/PE linker (`lld-link` or `rust-lld -flavor link`)."""
    candidates = []
    if explicit_lld:
        candidates.append((Path(explicit_lld), ()))
    for p in (
        Path('/opt/homebrew/opt/lld/bin/lld-link'),
        Path('/opt/homebrew/opt/llvm/bin/lld-link'),
        Path('/opt/homebrew/bin/lld-link'),
    ):
        candidates.append((p, ()))
    which_lld = shutil.which('lld-link')
    if which_lld:
        candidates.append((Path(which_lld), ()))
    rustup_root = Path(os.environ.get('RUSTUP_HOME', Path.home() / '.rustup')) / 'toolchains'
    if rustup_root.is_dir():
        for rust_lld in sorted(rustup_root.glob('*/lib/rustlib/*/bin/rust-lld'), reverse=True):
            candidates.append((rust_lld, ('-flavor', 'link')))
    for path, prefix_args in candidates:
        if path.is_file():
            assert_host_executable_safe(path)
            return [str(path), *prefix_args]
    raise SystemExit('no native host PE linker found (install Homebrew `lld` or rustup `rust-lld`)')


def discover_llvm_pe_tools(lock, explicit_lld=None):
    llvm_opt = Path(lock['tools']['llvm']['path'])
    clang = llvm_opt / 'bin/clang'
    dlltool = llvm_opt / 'bin/llvm-dlltool'
    for tool in (clang, dlltool):
        assert_host_executable_safe(tool)
    lld_argv = discover_pe_linker(explicit_lld=explicit_lld)
    return {'clang': str(clang), 'dlltool': str(dlltool), 'lld_link': lld_argv}


def write_def_file(path, dll_name, exports):
    lines = [f'LIBRARY {dll_name}', 'EXPORTS'] + [f'  {sym}' for sym in exports]
    Path(path).write_text('\n'.join(lines) + '\n')


def build_pe_probes(work_dir, out_dir, *, pe_tools, env):
    """Cross-compiles deterministic x86_64 D3D11 and i386 WoW64 D3D9 probe executables."""
    work_dir = Path(work_dir)
    out_dir = Path(out_dir)
    work_dir.mkdir(parents=True, exist_ok=True)
    out_dir.mkdir(parents=True, exist_ok=True)

    # 1. 64-bit x86_64 D3D11 + DXGI + D3DCompile probe.
    x64_work = work_dir / 'x64'
    x64_work.mkdir(parents=True, exist_ok=True)
    x64_libs = []
    for lib_stem, dll_name, syms in (
        ('kernel32', 'KERNEL32.dll', KERNEL32_EXPORTS_X64),
        ('user32', 'USER32.dll', USER32_EXPORTS_X64),
        ('d3d11', 'd3d11.dll', D3D11_EXPORTS_X64),
        ('d3dcompiler_47', 'd3dcompiler_47.dll', D3DCOMPILER_EXPORTS_X64),
    ):
        def_path = x64_work / f'{lib_stem}.def'
        lib_path = x64_work / f'{lib_stem}.lib'
        write_def_file(def_path, dll_name, syms)
        run_cmd([pe_tools['dlltool'], '-m', 'i386:x86-64', '-d', def_path, '-l', lib_path], env=env)
        x64_libs.append(lib_path)

    d3d11_obj = x64_work / 'd3d11_probe.obj'
    d3d11_exe = out_dir / 'd3d11_probe.exe'
    run_cmd([
        pe_tools['clang'],
        '--target=x86_64-pc-windows-msvc',
        '-std=c11',
        '-O2',
        '-fno-builtin',
        '-fno-stack-protector',
        '-mno-stack-arg-probe',
        '-Wall', '-Wextra', '-Werror',
        f'-ffile-prefix-map={ROOT}=.',
        f'-ffile-prefix-map={work_dir}=.',
        '-c', D3D11_PROBE_SRC,
        '-o', d3d11_obj,
    ], env=env)
    run_cmd([
        *pe_tools['lld_link'],
        '/NOLOGO',
        '/Brepro',
        '/NODEFAULTLIB',
        '/SUBSYSTEM:CONSOLE',
        '/ENTRY:mainCRTStartup',
        '/MACHINE:X64',
        f'/OUT:{d3d11_exe}',
        d3d11_obj,
        *x64_libs,
    ], env=env)
    d3d11_exe.chmod(0o755)

    # 2. 32-bit i386 WoW64 D3D9 probe (`--kill-at` strips stdcall `@N` from DLL import names).
    x86_work = work_dir / 'x86'
    x86_work.mkdir(parents=True, exist_ok=True)
    x86_libs = []
    for lib_stem, dll_name, syms in (
        ('kernel32', 'KERNEL32.dll', KERNEL32_STDCALL_X86),
        ('user32', 'USER32.dll', USER32_STDCALL_X86),
        ('d3d9', 'd3d9.dll', D3D9_STDCALL_X86),
    ):
        def_path = x86_work / f'{lib_stem}.def'
        lib_path = x86_work / f'{lib_stem}.lib'
        write_def_file(def_path, dll_name, syms)
        run_cmd([pe_tools['dlltool'], '-m', 'i386', '--kill-at', '-d', def_path, '-l', lib_path], env=env)
        x86_libs.append(lib_path)

    d3d9_obj = x86_work / 'd3d9_probe.obj'
    d3d9_exe = out_dir / 'd3d9_probe.exe'
    run_cmd([
        pe_tools['clang'],
        '--target=i686-pc-windows-msvc',
        '-msse2',
        '-std=c11',
        '-O2',
        '-fno-builtin',
        '-fno-stack-protector',
        '-mno-stack-arg-probe',
        '-Wall', '-Wextra', '-Werror',
        f'-ffile-prefix-map={ROOT}=.',
        f'-ffile-prefix-map={work_dir}=.',
        '-c', D3D9_PROBE_SRC,
        '-o', d3d9_obj,
    ], env=env)
    run_cmd([
        *pe_tools['lld_link'],
        '/NOLOGO',
        '/Brepro',
        '/NODEFAULTLIB',
        '/SUBSYSTEM:CONSOLE',
        '/ENTRY:mainCRTStartup',
        '/MACHINE:X86',
        f'/OUT:{d3d9_exe}',
        d3d9_obj,
        *x86_libs,
    ], env=env)
    d3d9_exe.chmod(0o755)
    return {'d3d11_probe': d3d11_exe, 'd3d9_probe': d3d9_exe}


def inspect_pe(path):
    """Parses COFF/PE32/PE32+ headers, imported DLLs + symbols, and exported symbol names."""
    data = Path(path).read_bytes()
    if len(data) < 0x40 or data[:2] != b'MZ':
        raise ValueError(f'{path}: missing MZ header')
    pe_off = struct.unpack_from('<I', data, 0x3C)[0]
    if pe_off + 24 > len(data) or data[pe_off:pe_off + 4] != b'PE\x00\x00':
        raise ValueError(f'{path}: missing PE signature')
    machine, num_sections, _, _, _, opt_size, _ = struct.unpack_from('<HHIIIHH', data, pe_off + 4)
    opt_off = pe_off + 24
    opt_magic = struct.unpack_from('<H', data, opt_off)[0]
    if opt_magic == 0x10B:  # PE32
        subsystem = struct.unpack_from('<H', data, opt_off + 68)[0]
        num_rva = struct.unpack_from('<I', data, opt_off + 92)[0]
        dd_off = opt_off + 96
        is_pe32_plus = False
    elif opt_magic == 0x20B:  # PE32+
        subsystem = struct.unpack_from('<H', data, opt_off + 68)[0]
        num_rva = struct.unpack_from('<I', data, opt_off + 108)[0]
        dd_off = opt_off + 112
        is_pe32_plus = True
    else:
        raise ValueError(f'{path}: unknown optional header magic {opt_magic:#x}')

    dirs = []
    for i in range(min(num_rva, 16)):
        rva, sz = struct.unpack_from('<II', data, dd_off + i * 8)
        dirs.append((rva, sz))

    sec_off = opt_off + opt_size
    sections = []
    for i in range(num_sections):
        off = sec_off + i * 40
        vsize, vrva, raw_size, raw_ptr = struct.unpack_from('<IIII', data, off + 8)
        span = max(vsize, raw_size)
        sections.append((vrva, span, raw_ptr, raw_size))

    def rva_to_off(rva):
        for vrva, span, raw_ptr, raw_size in sections:
            if vrva <= rva < vrva + span:
                delta = rva - vrva
                if delta < raw_size:
                    return raw_ptr + delta
                return None
        return None

    def read_cstr(rva):
        off = rva_to_off(rva)
        if off is None or off >= len(data):
            return ''
        end = data.find(b'\x00', off)
        if end < 0:
            end = len(data)
        return data[off:end].decode('ascii', errors='replace')

    exports = set()
    if len(dirs) > 0 and dirs[0][0] != 0:
        exp_off = rva_to_off(dirs[0][0])
        if exp_off is not None and exp_off + 40 <= len(data):
            num_names, _, names_rva, _ = struct.unpack_from('<IIII', data, exp_off + 24)
            names_off = rva_to_off(names_rva)
            if names_off is not None:
                for i in range(num_names):
                    if names_off + (i + 1) * 4 > len(data):
                        break
                    name_rva = struct.unpack_from('<I', data, names_off + i * 4)[0]
                    sym = read_cstr(name_rva)
                    if sym:
                        exports.add(sym)

    imports = {}
    if len(dirs) > 1 and dirs[1][0] != 0:
        imp_off = rva_to_off(dirs[1][0])
        if imp_off is not None:
            pos = imp_off
            while pos + 20 <= len(data):
                ilt_rva, _, _, name_rva, iat_rva = struct.unpack_from('<IIIII', data, pos)
                pos += 20
                if ilt_rva == 0 and name_rva == 0 and iat_rva == 0:
                    break
                dll_name = read_cstr(name_rva)
                syms = imports.setdefault(dll_name, [])
                thunk_rva = ilt_rva or iat_rva
                thunk_off = rva_to_off(thunk_rva)
                if thunk_off is None:
                    continue
                stride = 8 if is_pe32_plus else 4
                ord_flag = 1 << (63 if is_pe32_plus else 31)
                tpos = thunk_off
                while tpos + stride <= len(data):
                    val = struct.unpack_from('<Q' if is_pe32_plus else '<I', data, tpos)[0]
                    tpos += stride
                    if val == 0:
                        break
                    if val & ord_flag:
                        syms.append(f'#{val & 0xFFFF}')
                    else:
                        sym_name = read_cstr((val & 0x7FFFFFFF) + 2)
                        if sym_name:
                            syms.append(sym_name)

    return {
        'machine': machine,
        'subsystem': subsystem,
        'is_pe32_plus': is_pe32_plus,
        'imports': imports,
        'exports': exports,
    }


def safe_extract_tar_stream(tar_obj, dest_dir, *, skip_prefixes=()):
    """Extracts a tar archive while rejecting path traversal, hardlinks, and device nodes."""
    dest_dir = Path(dest_dir).resolve()
    dest_dir.mkdir(parents=True, exist_ok=True)
    for member in tar_obj:
        rel = Path(member.name)
        if rel.is_absolute() or '..' in rel.parts:
            raise SystemExit(f'unsafe tar member path: {member.name}')
        norm = rel.as_posix()
        if any(norm == p or norm.startswith(p + '/') for p in skip_prefixes):
            continue
        target = dest_dir / rel
        if member.isdir():
            target.mkdir(parents=True, exist_ok=True)
        elif member.issym():
            link_target = Path(member.linkname)
            if link_target.is_absolute():
                raise SystemExit(f'refusing absolute symlink in archive: {member.name} -> {member.linkname}')
            resolved_link = (target.parent / link_target).resolve()
            if not str(resolved_link).startswith(str(dest_dir) + os.sep):
                raise SystemExit(f'refusing escaping symlink in archive: {member.name} -> {member.linkname}')
            target.parent.mkdir(parents=True, exist_ok=True)
            if target.exists() or target.is_symlink():
                target.unlink()
            target.symlink_to(member.linkname)
        elif member.isfile():
            target.parent.mkdir(parents=True, exist_ok=True)
            with tar_obj.extractfile(member) as src, target.open('wb') as out:
                shutil.copyfileobj(src, out)
            mode = 0o755 if (member.mode & 0o111) else 0o644
            target.chmod(mode)
        else:
            raise SystemExit(f'unsupported tar entry type for {member.name}')


def extract_tar_file(archive_path, dest_dir, *, env, skip_prefixes=()):
    archive_path = Path(archive_path)
    if archive_path.name.endswith('.tar.zst'):
        zstd_bin = shutil.which('zstd', path=env.get('PATH'))
        if not zstd_bin:
            raise SystemExit('zstd is required on PATH to extract .tar.zst archives')
        assert_host_executable_safe(zstd_bin)
        proc = subprocess.Popen([zstd_bin, '-dc', str(archive_path)], stdout=subprocess.PIPE, stderr=subprocess.PIPE,
                                env=env)
        try:
            with tarfile.open(fileobj=proc.stdout, mode='r|') as tf:
                safe_extract_tar_stream(tf, dest_dir, skip_prefixes=skip_prefixes)
        finally:
            if proc.stdout:
                proc.stdout.close()
            stderr = ''
            if proc.stderr:
                stderr = proc.stderr.read().decode('utf-8', errors='replace')
                proc.stderr.close()
            rc = proc.wait()
            if rc != 0:
                raise SystemExit(f'zstd decompression failed ({rc}) on {archive_path}:\n{stderr}')
        return

    with tarfile.open(archive_path, mode='r:*') as tf:
        safe_extract_tar_stream(tf, dest_dir, skip_prefixes=skip_prefixes)


def dereference_symlinks_in_tree(root_dir):
    """Replaces internal symlinks with regular-file copies so `stage-xe.py` accepts the kit."""
    root_dir = Path(root_dir).resolve()
    symlinks = [p for p in sorted(root_dir.rglob('*')) if p.is_symlink()]
    for sym in symlinks:
        target = sym.resolve()
        if not str(target).startswith(str(root_dir) + os.sep):
            raise SystemExit(f'symlink {sym} escapes {root_dir} -> {target}')
        if not target.exists():
            raise SystemExit(f'dangling symlink in staged tree: {sym} -> {sym.readlink()}')
        if target.is_dir():
            raise SystemExit(f'unexpected directory symlink in staged tree: {sym}')
        mode = 0o755 if (target.stat().st_mode & 0o111) else 0o644
        tmp = sym.with_name(sym.name + '.deref_tmp')
        shutil.copyfile(target, tmp)
        tmp.chmod(mode)
        sym.unlink()
        tmp.replace(sym)


def write_launcher_script(script_path, kit_stamp):
    content = f"""#!/bin/sh
# BigSurf Wine (x86_64 WoW64) + DXVK + VKD3D-Proton -> ANV launcher (#1039, #1040).
set -eu

KIT_DIR=$(CDPATH= cd -- "$(dirname -- "$0")/.." && pwd)
WINE_ROOT="$KIT_DIR/{WINE_REL_ROOT}"
WINE_BIN="$WINE_ROOT/bin/wine"
ICD_JSON="$WINE_ROOT/share/vulkan/icd.d/intel_icd.x86_64.json"
LOADER_DYLIB="$WINE_ROOT/lib/libvulkan.1.dylib"
KIT_STAMP="{kit_stamp}"

usage() {{
    cat >&2 <<'EOF'
Usage:
  bigsurf-wine init-prefix [--prefix DIR]
  bigsurf-wine run [--prefix DIR] <program.exe> [args...]
  bigsurf-wine probe-d3d11 [--prefix DIR] [--seconds N] [--json PATH] [args...]
  bigsurf-wine probe-d3d9  [--prefix DIR] [--seconds N] [--json PATH] [args...]
EOF
    exit 2
}}

[ "$#" -ge 1 ] || usage
ACTION="$1"
shift

PREFIX_DIR="${{WINEPREFIX:-$HOME/.bigsurf-wine-prefix}}"
if [ "$#" -ge 2 ] && [ "$1" = "--prefix" ]; then
    PREFIX_DIR="$2"
    shift 2
fi

export WINEPREFIX="$PREFIX_DIR"
export VK_DRIVER_FILES="$ICD_JSON"
export VK_ICD_FILENAMES="$ICD_JSON"
export MVK_ANV_ICD_JSON="$ICD_JSON"
export MVK_ANV_VULKAN_LOADER="$LOADER_DYLIB"
export DYLD_FALLBACK_LIBRARY_PATH="$WINE_ROOT/lib:/usr/lib"

init_prefix() {{
    mkdir -p "$WINEPREFIX"
    WINEDLLOVERRIDES="mscoree,mshtml=" WINEDEBUG="${{WINEDEBUG:--all}}" "$WINE_BIN" wineboot -u
    SYS64="$WINEPREFIX/drive_c/windows/system32"
    SYS32="$WINEPREFIX/drive_c/windows/syswow64"
    if [ ! -d "$SYS64" ] || [ ! -d "$SYS32" ]; then
        echo "bigsurf-wine: expected 64-bit WoW64 prefix directories under $WINEPREFIX" >&2
        exit 1
    fi
    for dll in d3d8.dll d3d9.dll d3d10core.dll d3d11.dll dxgi.dll; do
        cp -f "$KIT_DIR/dxvk/x64/$dll" "$SYS64/$dll"
        cp -f "$KIT_DIR/dxvk/x32/$dll" "$SYS32/$dll"
    done
    for dll in d3d12.dll d3d12core.dll; do
        cp -f "$KIT_DIR/vkd3d-proton/x64/$dll" "$SYS64/$dll"
        cp -f "$KIT_DIR/vkd3d-proton/x86/$dll" "$SYS32/$dll"
    done
    for name in d3d8 d3d9 d3d10core d3d11 dxgi d3d12 d3d12core; do
        WINEDEBUG="${{WINEDEBUG:--all}}" "$WINE_BIN" reg add 'HKEY_CURRENT_USER\\Software\\Wine\\DllOverrides' \\
            /v "$name" /d native /f >/dev/null
    done
    printf '%s\\n' "$KIT_STAMP" > "$WINEPREFIX/.bigsurf-wine-dxvk-stamp"
}}

ensure_prefix() {{
    STAMP_FILE="$WINEPREFIX/.bigsurf-wine-dxvk-stamp"
    if [ ! -f "$STAMP_FILE" ] || [ "$(cat "$STAMP_FILE" 2>/dev/null || true)" != "$KIT_STAMP" ]; then
        init_prefix
    fi
}}

DLL_OVERRIDES="d3d8,d3d9,d3d10core,d3d11,dxgi,d3d12,d3d12core=n"
if [ -n "${{WINEDLLOVERRIDES:-}}" ]; then
    export WINEDLLOVERRIDES="$DLL_OVERRIDES;$WINEDLLOVERRIDES"
else
    export WINEDLLOVERRIDES="$DLL_OVERRIDES"
fi

case "$ACTION" in
    init-prefix)
        init_prefix
        ;;
    run)
        [ "$#" -ge 1 ] || usage
        ensure_prefix
        exec "$WINE_BIN" "$@"
        ;;
    probe-d3d11)
        ensure_prefix
        export DXVK_HUD="${{DXVK_HUD:-fps,frametimes,devinfo}}"
        exec "$WINE_BIN" "$KIT_DIR/probes/d3d11_probe.exe" "$@"
        ;;
    probe-d3d9)
        ensure_prefix
        export DXVK_HUD="${{DXVK_HUD:-fps,frametimes,devinfo}}"
        exec "$WINE_BIN" "$KIT_DIR/probes/d3d9_probe.exe" "$@"
        ;;
    *)
        usage
        ;;
esac
"""
    script_path = Path(script_path)
    script_path.parent.mkdir(parents=True, exist_ok=True)
    script_path.write_text(content)
    script_path.chmod(0o755)


def macho_rpaths(path, otool_bin, env):
    out = run_cmd([otool_bin, '-l', path], env=env)
    return re.findall(r'cmd LC_RPATH\n\s*cmdsize \d+\n\s*path (\S+)', out)


def macho_load_dylibs(path, otool_bin, env):
    out = run_cmd([otool_bin, '-L', path], env=env)
    lines = [l.strip() for l in out.splitlines()[1:] if l.strip()]
    names = [l.split(' (compatibility ', 1)[0].strip() for l in lines]
    if not names:
        return []
    # For MH_DYLIB / MH_BUNDLE, otool -L prints LC_ID_DYLIB first when present; drop self-name.
    ft_out = run_cmd([otool_bin, '-hv', path], env=env)
    is_dylib = ' DYLIB ' in ft_out
    return names[1:] if is_dylib else names


def resolve_macho_dep(dep, caller_path, exe_dir, rpaths):
    if dep.startswith(SYSTEM_PREFIXES):
        return Path(dep)
    if dep.startswith('@loader_path/'):
        return (caller_path.parent / dep[len('@loader_path/'):]).resolve()
    if dep.startswith('@executable_path/'):
        return (exe_dir / dep[len('@executable_path/'):]).resolve()
    if dep.startswith('@rpath/'):
        tail = dep[len('@rpath/'):]
        for rp in rpaths:
            if rp == '@loader_path' or rp == '@loader_path/':
                base = caller_path.parent
            elif rp.startswith('@loader_path/'):
                base = caller_path.parent / rp[len('@loader_path/'):]
            elif rp.startswith('@executable_path/'):
                base = exe_dir / rp[len('@executable_path/'):]
            else:
                base = Path(rp)
            cand = (base / tail).resolve()
            if cand.is_file():
                return cand
        return None
    return None


def verify_staged_kit(kit_root, *, developer_dir=DEFAULT_XCODE):
    """Performs static Mach-O, Vulkan routing, PE import/export, and manifest verification on a kit."""
    kit = Path(kit_root).resolve()
    if (kit / 'kit/kit.json').is_file():
        kit = kit / 'kit'
    meta_path = kit / 'kit.json'
    if not meta_path.is_file():
        raise SystemExit(f'{kit}: missing kit.json')
    meta = json.loads(meta_path.read_text())
    if meta.get('schema') != 1 or meta.get('tool') != TOOL_ID:
        raise SystemExit(f'{meta_path}: invalid schema/tool metadata')

    # Verify stage-xe.py compatibility (no symlinks + exact SHA-256 file map).
    stage_xe = runpy.run_path(str(ROOT / 'tools/stage-xe.py'))
    stage_xe['verify_userland_kit'](kit)

    tmp_check = ROOT / 'build/.wine-kit-verify-tmp'
    env = clean_env(developer_dir, tmp_check)
    try:
        tools = {
            n: run_cmd(['/usr/bin/xcrun', '-f', n], env=env).strip()
            for n in ('otool', 'nm', 'lipo')
        }
        run_cmd(['/bin/sh', '-n', kit / 'bin/bigsurf-wine'], env=env)

        wine_root = kit / WINE_REL_ROOT
        win32u_so = wine_root / 'lib/wine/x86_64-unix/win32u.so'
        winemac_so = wine_root / 'lib/wine/x86_64-unix/winemac.so'
        winevulkan_so = wine_root / 'lib/wine/x86_64-unix/winevulkan.so'
        mvk_dylib = wine_root / 'lib/libMoltenVK.dylib'
        loader_dylib = wine_root / 'lib/libvulkan.1.dylib'
        icd_dylib = wine_root / 'lib/libvulkan_intel.dylib'
        libdrm_dylib = wine_root / 'lib/libdrm.2.dylib'
        icd_json = wine_root / 'share/vulkan/icd.d/intel_icd.x86_64.json'
        exe_dir = wine_root / 'bin'

        for req in (win32u_so, winemac_so, winevulkan_so, mvk_dylib, loader_dylib, icd_dylib, libdrm_dylib, icd_json):
            if not req.is_file():
                raise SystemExit(f'missing required runtime component: {req}')

        # 1. Verify win32u.so dlopen("libMoltenVK.dylib") resolves via LC_RPATH to our ANV bridge.
        win32u_bytes = win32u_so.read_bytes()
        if b'libMoltenVK.dylib\x00' not in win32u_bytes:
            raise SystemExit('win32u.so does not contain expected dlopen target "libMoltenVK.dylib"')
        win32u_rpaths = macho_rpaths(win32u_so, tools['otool'], env)
        resolved_mvk = resolve_macho_dep('@rpath/libMoltenVK.dylib', win32u_so, exe_dir, win32u_rpaths)
        if resolved_mvk != mvk_dylib.resolve():
            raise SystemExit(
                f'win32u.so @rpath/libMoltenVK.dylib resolved to {resolved_mvk}, expected {mvk_dylib}'
            )
        if b'BigSurf-ANV-Bridge' not in mvk_dylib.read_bytes():
            raise SystemExit(f'{mvk_dylib} is not the BigSurf MoltenVK-to-ANV bridge')

        # 2. Verify winemac.so uses VK_EXT_metal_surface + CAMetalLayer, and both loader + ANV export it.
        winemac_bytes = winemac_so.read_bytes()
        for needle in (b'vkCreateMetalSurfaceEXT\x00', b'CAMetalLayer\x00'):
            if needle not in winemac_bytes:
                raise SystemExit(f'winemac.so missing {needle!r}')
        for dylib in (mvk_dylib, loader_dylib):
            exports = set(run_cmd([tools['nm'], '-g', '-U', '-j', dylib], env=env).split())
            for sym in ('_vkGetInstanceProcAddr', '_vkGetDeviceProcAddr', '_vkCreateInstance',
                        '_vkCreateMetalSurfaceEXT'):
                if sym not in exports:
                    raise SystemExit(f'{dylib.name} missing required export {sym}')
        icd_exports = set(run_cmd([tools['nm'], '-g', '-U', '-j', icd_dylib], env=env).split())
        if '_vk_icdNegotiateLoaderICDInterfaceVersion' not in icd_exports:
            raise SystemExit('libvulkan_intel.dylib missing _vk_icdNegotiateLoaderICDInterfaceVersion')

        # 3. Verify ICD manifest -> libvulkan_intel.dylib -> @loader_path/libdrm.2.dylib (BigSurfAccel).
        manifest_obj = json.loads(icd_json.read_text())
        resolved_icd = (icd_json.parent / manifest_obj['ICD']['library_path']).resolve()
        if resolved_icd != icd_dylib.resolve():
            raise SystemExit(f'ICD manifest points to {resolved_icd}, expected {icd_dylib}')
        icd_rpaths = macho_rpaths(icd_dylib, tools['otool'], env)
        resolved_drm = resolve_macho_dep('@rpath/libdrm.2.dylib', icd_dylib, exe_dir, icd_rpaths)
        if resolved_drm != libdrm_dylib.resolve():
            raise SystemExit(f'libvulkan_intel.dylib libdrm resolved to {resolved_drm}, expected {libdrm_dylib}')
        if b'BigSurfAccel\x00' not in libdrm_dylib.read_bytes():
            raise SystemExit('staged libdrm.2.dylib lacks BigSurfAccel transport')

        # 4. Verify Mach-O architecture (x86_64) and link closure across Wine Stable.app.
        macho_checked = 0
        for cand in sorted((kit / 'Wine Stable.app').rglob('*')):
            if not cand.is_file() or cand.suffix in (
                '.dll', '.drv', '.exe', '.sys', '.ocx', '.acm', '.ax', '.cpl', '.ds',
                '.tlb', '.nls', '.fon', '.ttf', '.svg', '.icns', '.msstyles', '.inf', '.winmd', '.json'
            ):
                continue
            cputypes = macho_cputypes(cand)
            if cputypes is None:
                continue
            if cputypes != {CPU_TYPE_X86_64}:
                raise SystemExit(f'{cand}: expected x86_64 Mach-O, got {cputypes}')
            rpaths = macho_rpaths(cand, tools['otool'], env)
            for dep in macho_load_dylibs(cand, tools['otool'], env):
                if dep == cand.name and cand.suffix == '.so':
                    continue
                if cand.name in OPTIONAL_GSTREAMER_UNIX_MODULES and '/Library/Frameworks/GStreamer.framework/Libraries' in rpaths:
                    continue
                target = resolve_macho_dep(dep, cand, exe_dir, rpaths)
                if target is None:
                    raise SystemExit(f'{cand.relative_to(kit)}: unresolved Mach-O dependency {dep}')
            run_cmd(['/usr/bin/codesign', '--verify', '--strict', cand], env=env)
            macho_checked += 1

        # 5. Verify PE architectures and DLL import closure for DXVK, VKD3D-Proton, and probes.
        win64_dir = wine_root / 'lib/wine/x86_64-windows'
        win32_dir = wine_root / 'lib/wine/i386-windows'
        avail_x64 = {p.name.lower(): p for p in win64_dir.glob('*.dll')}
        avail_x32 = {p.name.lower(): p for p in win32_dir.glob('*.dll')}
        for dll in DXVK_DLLS:
            p64 = kit / 'dxvk/x64' / dll
            p32 = kit / 'dxvk/x32' / dll
            avail_x64[dll.lower()] = p64
            avail_x32[dll.lower()] = p32
        for dll in VKD3D_DLLS:
            p64 = kit / 'vkd3d-proton/x64' / dll
            p32 = kit / 'vkd3d-proton/x86' / dll
            avail_x64[dll.lower()] = p64
            avail_x32[dll.lower()] = p32

        def check_win_dll_present(imp_name, avail_map, arch_label):
            low = imp_name.lower()
            if low in avail_map:
                return
            # Wine 11 resolves Windows API-set virtual DLLs (`api-ms-win-*`, `ext-ms-win-*`) through
            # PEB `apisetschema.dll` onto `ucrtbase.dll` (CRT sets) and `kernelbase.dll` (Win32 sets).
            if low.startswith('api-ms-win-crt-'):
                if 'apisetschema.dll' in avail_map and 'ucrtbase.dll' in avail_map:
                    return
            elif low.startswith(('api-ms-win-', 'ext-ms-win-')):
                if 'apisetschema.dll' in avail_map and 'kernelbase.dll' in avail_map:
                    return
            raise SystemExit(f'missing {arch_label} DLL {imp_name}')

        for dll in DXVK_DLLS:
            info64 = inspect_pe(kit / 'dxvk/x64' / dll)
            info32 = inspect_pe(kit / 'dxvk/x32' / dll)
            if info64['machine'] != IMAGE_FILE_MACHINE_AMD64:
                raise SystemExit(f'dxvk/x64/{dll}: expected AMD64 PE')
            if info32['machine'] != IMAGE_FILE_MACHINE_I386:
                raise SystemExit(f'dxvk/x32/{dll}: expected I386 PE')
            for imp in info64['imports']:
                check_win_dll_present(imp, avail_x64, f'dxvk/x64/{dll} 64-bit')
            for imp in info32['imports']:
                check_win_dll_present(imp, avail_x32, f'dxvk/x32/{dll} 32-bit')

        for dll in VKD3D_DLLS:
            info64 = inspect_pe(kit / 'vkd3d-proton/x64' / dll)
            info32 = inspect_pe(kit / 'vkd3d-proton/x86' / dll)
            if info64['machine'] != IMAGE_FILE_MACHINE_AMD64:
                raise SystemExit(f'vkd3d-proton/x64/{dll}: expected AMD64 PE')
            if info32['machine'] != IMAGE_FILE_MACHINE_I386:
                raise SystemExit(f'vkd3d-proton/x86/{dll}: expected I386 PE')
            for imp in info64['imports']:
                check_win_dll_present(imp, avail_x64, f'vkd3d-proton/x64/{dll} 64-bit')
            for imp in info32['imports']:
                check_win_dll_present(imp, avail_x32, f'vkd3d-proton/x86/{dll} 32-bit')

        # 6. Verify d3d11_probe.exe (AMD64) and d3d9_probe.exe (I386) symbol-level import closure
        #    and absence of MSVC CRT DLL imports.
        probe11 = inspect_pe(kit / 'probes/d3d11_probe.exe')
        if probe11['machine'] != IMAGE_FILE_MACHINE_AMD64 or probe11['subsystem'] != IMAGE_SUBSYSTEM_WINDOWS_CUI:
            raise SystemExit(f'd3d11_probe.exe unexpected PE header: {probe11}')
        for dll_name, syms in probe11['imports'].items():
            low = dll_name.lower()
            if 'msvcrt' in low or 'ucrt' in low or 'vcruntime' in low:
                raise SystemExit(f'd3d11_probe.exe unexpectedly imports CRT {dll_name}')
            if low not in avail_x64:
                raise SystemExit(f'd3d11_probe.exe imports missing DLL {dll_name}')
            provider_exports = inspect_pe(avail_x64[low])['exports']
            for sym in syms:
                if sym not in provider_exports:
                    raise SystemExit(f'd3d11_probe.exe import {dll_name}!{sym} missing from {avail_x64[low]}')

        probe9 = inspect_pe(kit / 'probes/d3d9_probe.exe')
        if probe9['machine'] != IMAGE_FILE_MACHINE_I386 or probe9['subsystem'] != IMAGE_SUBSYSTEM_WINDOWS_CUI:
            raise SystemExit(f'd3d9_probe.exe unexpected PE header: {probe9}')
        for dll_name, syms in probe9['imports'].items():
            low = dll_name.lower()
            if 'msvcrt' in low or 'ucrt' in low or 'vcruntime' in low:
                raise SystemExit(f'd3d9_probe.exe unexpectedly imports CRT {dll_name}')
            if low not in avail_x32:
                raise SystemExit(f'd3d9_probe.exe imports missing DLL {dll_name}')
            provider_exports = inspect_pe(avail_x32[low])['exports']
            for sym in syms:
                if sym not in provider_exports:
                    raise SystemExit(f'd3d9_probe.exe import {dll_name}!{sym} missing from {avail_x32[low]}')

        return {
            'kit': str(kit),
            'macho_files_verified': macho_checked,
            'd3d11_probe_imports': {k: len(v) for k, v in sorted(probe11['imports'].items())},
            'd3d9_probe_imports': {k: len(v) for k, v in sorted(probe9['imports'].items())},
        }
    finally:
        shutil.rmtree(tmp_check, ignore_errors=True)


def stage_wine_dxvk_kit(output, *, wsi_kit, developer_dir=DEFAULT_XCODE, cache_dir=None,
                        lock_path=LOCK_PATH, with_gecko_mono=False, explicit_lld=None):
    output = Path(output).resolve()
    if output.exists():
        raise SystemExit(f'{output} already exists; choose a new directory or remove it first')

    lock = parse_sources_lock(lock_path)
    archives = fetch_and_verify_archives(lock, cache_dir or vulkan_cache_dir())
    pe_tools = discover_llvm_pe_tools(lock, explicit_lld=explicit_lld)

    stage_xe = runpy.run_path(str(ROOT / 'tools/stage-xe.py'))
    verified_wsi_kit, wsi_meta = stage_xe['verify_userland_kit'](wsi_kit)

    mvk_mod = runpy.run_path(str(ROOT / 'tools/stage-moltenvk-anv.py'))

    work = output / 'work'
    kit = output / 'kit'
    env = clean_env(developer_dir, work / 'tmp')

    try:
        # Step 1: Build x86_64 MoltenVK-to-ANV bridge against the WSI kit.
        bridge_dir = work / 'moltenvk-bridge'
        stack_inputs = mvk_mod['resolve_stack_inputs'](wsi_kit=verified_wsi_kit, arch='x86_64')
        mvk_mod['build_bridge'](bridge_dir, arch='x86_64', inputs=stack_inputs, developer_dir=developer_dir)

        # Step 2: Extract Wine Stable.app (omitting 311 MB Gecko/Mono installers unless requested).
        skip_prefixes = () if with_gecko_mono else (
            f'{WINE_REL_ROOT}/share/wine/gecko',
            f'{WINE_REL_ROOT}/share/wine/mono',
        )
        extract_tar_file(archives['wine-stable']['path'], kit, env=env, skip_prefixes=skip_prefixes)
        wine_root = kit / WINE_REL_ROOT
        if not (wine_root / 'bin/wine').is_file():
            raise SystemExit(f'unexpected Wine archive layout under {kit}')

        upstream_mvk = wine_root / 'lib/libMoltenVK.dylib'
        upstream_mvk_sha256 = sha256(upstream_mvk) if upstream_mvk.is_file() else None
        dereference_symlinks_in_tree(kit / 'Wine Stable.app')

        # Step 3: Replace bundled libMoltenVK.dylib with the ANV bridge and install Khronos loader + ANV ICD.
        wine_lib = wine_root / 'lib'
        wine_icd_dir = wine_root / 'share/vulkan/icd.d'
        wine_icd_dir.mkdir(parents=True, exist_ok=True)
        for dylib_name in ('libMoltenVK.dylib', 'libvulkan.1.dylib', 'libvulkan_intel.dylib', 'libdrm.2.dylib'):
            dst = wine_lib / dylib_name
            shutil.copyfile(bridge_dir / 'lib' / dylib_name, dst)
            dst.chmod(0o755)
            run_cmd(['/usr/bin/codesign', '--force', '--sign', '-', dst], env=env)
        # Also provide unversioned libvulkan.dylib copy for any caller dlopening libvulkan.dylib.
        shutil.copyfile(wine_lib / 'libvulkan.1.dylib', wine_lib / 'libvulkan.dylib')
        (wine_lib / 'libvulkan.dylib').chmod(0o755)
        run_cmd(['/usr/bin/codesign', '--force', '--sign', '-', wine_lib / 'libvulkan.dylib'], env=env)

        shutil.copyfile(
            bridge_dir / 'share/vulkan/icd.d/intel_icd.x86_64.json',
            wine_icd_dir / 'intel_icd.x86_64.json',
        )
        # Upstream Wine leaves several bundled Mach-O dylibs (such as libSDL2-2.0.0.dylib) unsigned;
        # ad-hoc sign every inner Mach-O image first, then seal the outer Wine Stable.app bundle.
        app_exec = (kit / 'Wine Stable.app/Contents/MacOS/wine').resolve()
        for cand in sorted((kit / 'Wine Stable.app').rglob('*')):
            if not cand.is_file() or cand.resolve() == app_exec or cand.suffix in (
                '.dll', '.drv', '.exe', '.sys', '.ocx', '.acm', '.ax', '.cpl', '.ds',
                '.tlb', '.nls', '.fon', '.ttf', '.svg', '.icns', '.msstyles', '.inf', '.winmd', '.json'
            ):
                continue
            if macho_cputypes(cand) is not None:
                run_cmd(['/usr/bin/codesign', '--force', '--sign', '-', cand], env=env)
        run_cmd(['/usr/bin/codesign', '--force', '--sign', '-', kit / 'Wine Stable.app'], env=env)

        # Step 4: Extract DXVK (x64 + x32) and VKD3D-Proton (x64 + x86) DLLs.
        dxvk_extract = work / 'dxvk-extract'
        extract_tar_file(archives['dxvk']['path'], dxvk_extract, env=env)
        dxvk_roots = [p for p in dxvk_extract.iterdir() if p.is_dir()]
        if len(dxvk_roots) != 1:
            raise SystemExit(f'expected single root directory in dxvk archive, got {dxvk_roots}')
        for sub in ('x64', 'x32'):
            (kit / 'dxvk' / sub).mkdir(parents=True, exist_ok=True)
            for dll in DXVK_DLLS:
                dst = kit / 'dxvk' / sub / dll
                shutil.copyfile(dxvk_roots[0] / sub / dll, dst)
                dst.chmod(0o644)

        vkd3d_extract = work / 'vkd3d-extract'
        extract_tar_file(archives['vkd3d-proton']['path'], vkd3d_extract, env=env)
        vkd3d_roots = [p for p in vkd3d_extract.iterdir() if p.is_dir()]
        if len(vkd3d_roots) != 1:
            raise SystemExit(f'expected single root directory in vkd3d-proton archive, got {vkd3d_roots}')
        for sub in ('x64', 'x86'):
            (kit / 'vkd3d-proton' / sub).mkdir(parents=True, exist_ok=True)
            for dll in VKD3D_DLLS:
                dst = kit / 'vkd3d-proton' / sub / dll
                shutil.copyfile(vkd3d_roots[0] / sub / dll, dst)
                dst.chmod(0o644)

        # Step 5: Cross-compile Windows PE probes (`d3d11_probe.exe`, `d3d9_probe.exe`).
        probes = build_pe_probes(work / 'probes', kit / 'probes', pe_tools=pe_tools, env=env)

        # Step 6: Install relocatable `bin/bigsurf-wine` launcher and prefix provisioner.
        stamp_material = json.dumps({
            'archives': {k: v['sha256'] for k, v in sorted(archives.items())},
            'wsi_kit_files': wsi_meta['files'],
            'd3d11_probe': sha256(probes['d3d11_probe']),
            'd3d9_probe': sha256(probes['d3d9_probe']),
        }, sort_keys=True).encode('utf-8')
        kit_stamp = hashlib.sha256(stamp_material).hexdigest()[:16]
        write_launcher_script(kit / 'bin/bigsurf-wine', kit_stamp)

        # Step 7: Write schema-1 `kit.json` and run full static verification before keeping output.
        files = stage_xe['tree_hashes'](kit)
        kit_meta = {
            'schema': 1,
            'tool': TOOL_ID,
            'id': output.name,
            'kit_stamp': kit_stamp,
            'with_gecko_mono': bool(with_gecko_mono),
            'archives': {
                k: {'url': v['url'], 'sha256': v['sha256']}
                for k, v in sorted(archives.items())
            },
            'wsi_kit': {
                'id': wsi_meta.get('id'),
                'path': str(verified_wsi_kit),
                'icd_sha256': sha256(wine_lib / 'libvulkan_intel.dylib'),
                'loader_sha256': sha256(wine_lib / 'libvulkan.1.dylib'),
                'libdrm_sha256': sha256(wine_lib / 'libdrm.2.dylib'),
                'moltenvk_bridge_sha256': sha256(wine_lib / 'libMoltenVK.dylib'),
                'replaced_upstream_moltenvk_sha256': upstream_mvk_sha256,
            },
            'probes': {
                'd3d11_probe.exe': sha256(probes['d3d11_probe']),
                'd3d9_probe.exe': sha256(probes['d3d9_probe']),
            },
            'files': files,
        }
        (kit / 'kit.json').write_text(json.dumps(kit_meta, indent=2, sort_keys=True) + '\n')

        audit = verify_staged_kit(output, developer_dir=developer_dir)
        build_record = {
            'schema': 1,
            'tool': TOOL_ID,
            'tool_sha256': sha256(Path(__file__)),
            'output': str(output),
            'kit_id': output.name,
            'kit_stamp': kit_stamp,
            'file_count': len(files),
            'archives': kit_meta['archives'],
            'wsi_kit': kit_meta['wsi_kit'],
            'probes': kit_meta['probes'],
            'audit': audit,
        }
        (output / 'build.json').write_text(json.dumps(build_record, indent=2, sort_keys=True) + '\n')
        return build_record
    finally:
        shutil.rmtree(work, ignore_errors=True)


def main():
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    sub = parser.add_subparsers(dest='cmd', required=True)

    p_build = sub.add_parser('build', help='Stage the x86_64 WoW64 Wine + DXVK + VKD3D-Proton kit')
    p_build.add_argument('--wsi-kit', required=True, help='Passing build/vulkan-1037-kit directory')
    p_build.add_argument('--output', required=True, help='Destination kit directory (must not exist)')
    p_build.add_argument('--developer-dir', default=str(DEFAULT_XCODE))
    p_build.add_argument('--with-gecko-mono', action='store_true',
                         help='Keep Wine Gecko and Mono installers inside share/wine/')
    p_build.add_argument('--lld', default=None, help='Explicit path to host lld-link binary')

    p_verify = sub.add_parser('verify', help='Statically verify an existing Wine + DXVK kit')
    p_verify.add_argument('--kit', required=True)
    p_verify.add_argument('--developer-dir', default=str(DEFAULT_XCODE))

    args = parser.parse_args()
    if args.cmd == 'build':
        rec = stage_wine_dxvk_kit(
            args.output,
            wsi_kit=args.wsi_kit,
            developer_dir=args.developer_dir,
            with_gecko_mono=args.with_gecko_mono,
            explicit_lld=args.lld,
        )
        print(json.dumps(rec, indent=2, sort_keys=True))
    elif args.cmd == 'verify':
        res = verify_staged_kit(args.kit, developer_dir=args.developer_dir)
        print(json.dumps(res, indent=2, sort_keys=True))


if __name__ == '__main__':
    main()
