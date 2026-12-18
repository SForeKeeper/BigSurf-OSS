#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
"""Host tests for Wine + DXVK + VKD3D-Proton offline staging and PE probes (#1039, #1040).

Production paths exercised:
  - `tools/stage-wine-dxvk.py` (`assert_host_executable_safe`, `build_pe_probes`, `inspect_pe`,
    `stage_wine_dxvk_kit`, and `verify_staged_kit`).
  - `userspace/BigSurfXe/wine-probe/d3d11_probe.c` (`x86_64` PE32+) and
    `userspace/BigSurfXe/wine-probe/d3d9_probe.c` (`i386` PE32 WoW64).
  - `tools/stage-xe.py` (`verify_userland_kit`) over `WINE_DXVK_KIT_TOOL` kits.

Faults and platform mismatches injected:
  1. Foreign-architecture (`x86_64` on `arm64`) Mach-O and Windows PE executables passed to the
     host command runner, verifying zero Rosetta or PE execution can occur during host builds.
  2. Upstream `Wine Stable.app` shipping its own Metal-backed `libMoltenVK.dylib` directly on
     `win32u.so`'s `@loader_path/../../` `LC_RPATH`, plus internal `.dylib` symlinks and Gecko/Mono
     payloads, verifying `stage_wine_dxvk_kit` replaces `libMoltenVK.dylib` with the ANV bridge,
     dereferences symlinks, and catches a regressed non-ANV `libMoltenVK.dylib`.
  3. Archive SHA-256 mismatch against `sources.lock` and missing Windows PE DLL / symbol exports
     in Wine's `x86_64-windows` / `i386-windows` directories.
"""
import io
import json
from pathlib import Path
import platform
import runpy
import shutil
import subprocess
import tarfile
import tempfile
import unittest

HERE = Path(__file__).resolve().parent
ROOT = HERE.parents[1]
STAGE_WINE_PATH = ROOT / 'tools/stage-wine-dxvk.py'
STAGE_XE_PATH = ROOT / 'tools/stage-xe.py'

sw = runpy.run_path(str(STAGE_WINE_PATH))
sxe = runpy.run_path(str(STAGE_XE_PATH))


def default_wsi_kit_dir():
    for base in (ROOT, sw['main_checkout_root']()):
        cand = base / 'build/vulkan-1037-kit'
        if (cand / 'kit/kit.json').is_file():
            return cand
    return None


def default_wine_kit_dir():
    for base in (ROOT, sw['main_checkout_root']()):
        cand = base / 'build/wine-dxvk-1039-kit'
        if (cand / 'kit/kit.json').is_file():
            return cand
    return None


def compile_macho_stub(src_code, out_path, *, arch='x86_64', extra_flags=(), env):
    clang = sw['run_cmd'](['/usr/bin/xcrun', '-f', 'clang'], env=env).strip()
    sdk = sw['run_cmd'](['/usr/bin/xcrun', '--sdk', 'macosx', '--show-sdk-path'], env=env).strip()
    c_file = Path(out_path).with_suffix('.c')
    c_file.write_text(src_code)
    sw['run_cmd']([
        clang,
        '-target', f'{arch}-apple-macos14.4',
        '-isysroot', sdk,
        *extra_flags,
        c_file,
        '-o', out_path,
    ], env=env)
    c_file.unlink()


def compile_pe_dll_stub(dll_name, exports, out_path, *, arch, pe_tools, env, work_dir):
    work_dir = Path(work_dir)
    work_dir.mkdir(parents=True, exist_ok=True)
    is_x64 = arch == 'x86_64'
    target = 'x86_64-pc-windows-msvc' if is_x64 else 'i686-pc-windows-msvc'
    machine = '/MACHINE:X64' if is_x64 else '/MACHINE:X86'

    lines = [
        'int __stdcall _DllMainCRTStartup(void *h, unsigned long r, void *p) {',
        '    (void)h; (void)r; (void)p; return 1;',
        '}',
    ]
    def_exports = []
    for sym in exports:
        lines.append(f'__declspec(dllexport) void __cdecl {sym}(void) {{}}')
        def_exports.append(sym)
    c_path = work_dir / f'{dll_name}.c'
    obj_path = work_dir / f'{dll_name}.obj'
    def_path = work_dir / f'{dll_name}.def'
    c_path.write_text('\n'.join(lines) + '\n')
    sw['write_def_file'](def_path, dll_name, def_exports)
    sw['run_cmd']([
        pe_tools['clang'],
        f'--target={target}',
        '-O2',
        '-fno-builtin',
        '-c', c_path,
        '-o', obj_path,
    ], env=env)
    sw['run_cmd']([
        *pe_tools['lld_link'],
        '/NOLOGO',
        '/Brepro',
        '/DLL',
        '/NOENTRY',
        '/NODEFAULTLIB',
        machine,
        f'/DEF:{def_path}',
        f'/OUT:{out_path}',
        obj_path,
    ], env=env)


def make_tar_gz(src_dir, tar_path):
    with tarfile.open(tar_path, 'w:gz') as tf:
        for item in sorted(Path(src_dir).rglob('*')):
            rel = item.relative_to(src_dir).as_posix()
            tf.add(item, arcname=rel, recursive=False)


def make_tar_zst(src_dir, zst_path, env):
    raw_tar = io.BytesIO()
    with tarfile.open(fileobj=raw_tar, mode='w') as tf:
        for item in sorted(Path(src_dir).rglob('*')):
            rel = item.relative_to(src_dir).as_posix()
            tf.add(item, arcname=rel, recursive=False)
    zstd_bin = shutil.which('zstd', path=env.get('PATH'))
    res = subprocess.run([zstd_bin, '-f', '-o', str(zst_path)], input=raw_tar.getvalue(),
                         capture_output=True, env=env)
    if res.returncode != 0:
        raise RuntimeError(f'zstd failed: {res.stderr.decode()}')


class StageWineDxvkTests(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        cls.lock = sw['parse_sources_lock']()
        cls.pe_tools = sw['discover_llvm_pe_tools'](cls.lock)

    def test_host_architecture_guard_blocks_foreign_macho_and_pe(self):
        """Foreign-arch Mach-O (`x86_64` on `arm64`) and Windows PE binaries are refused before exec."""
        with tempfile.TemporaryDirectory() as td:
            td_path = Path(td)
            env = sw['clean_env'](sw['DEFAULT_XCODE'], td_path / 'tmp')

            foreign_arch = 'x86_64' if platform.machine() == 'arm64' else 'arm64'
            foreign_bin = td_path / 'foreign_tool'
            compile_macho_stub('int main(void) { return 0; }\n', foreign_bin, arch=foreign_arch, env=env)
            foreign_bin.chmod(0o755)
            with self.assertRaisesRegex(SystemExit, 'refusing to execute non-native Mach-O'):
                sw['run_cmd']([foreign_bin], env=env)

            probes = sw['build_pe_probes'](td_path / 'pw', td_path / 'po', pe_tools=self.pe_tools, env=env)
            with self.assertRaisesRegex(SystemExit, 'refusing to execute Windows PE binary'):
                sw['run_cmd']([probes['d3d11_probe']], env=env)

            sh_script = td_path / 'ok.sh'
            sh_script.write_text('#!/bin/sh\necho ok\n')
            sh_script.chmod(0o755)
            self.assertEqual(sw['run_cmd']([sh_script], env=env).strip(), 'ok')

    def test_pe_probes_reproducible_and_crt_free(self):
        """d3d11_probe.exe (AMD64) and d3d9_probe.exe (I386) build deterministically with zero CRT imports."""
        with tempfile.TemporaryDirectory() as td:
            td_path = Path(td)
            env = sw['clean_env'](sw['DEFAULT_XCODE'], td_path / 'tmp')
            p1 = sw['build_pe_probes'](td_path / 'w1', td_path / 'o1', pe_tools=self.pe_tools, env=env)
            p2 = sw['build_pe_probes'](td_path / 'w2', td_path / 'o2', pe_tools=self.pe_tools, env=env)

            self.assertEqual(sw['sha256'](p1['d3d11_probe']), sw['sha256'](p2['d3d11_probe']))
            self.assertEqual(sw['sha256'](p1['d3d9_probe']), sw['sha256'](p2['d3d9_probe']))

            info11 = sw['inspect_pe'](p1['d3d11_probe'])
            self.assertEqual(info11['machine'], sw['IMAGE_FILE_MACHINE_AMD64'])
            self.assertEqual(info11['subsystem'], sw['IMAGE_SUBSYSTEM_WINDOWS_CUI'])
            self.assertTrue(info11['is_pe32_plus'])
            imp11 = {k.lower(): set(v) for k, v in info11['imports'].items()}
            self.assertEqual(set(imp11.keys()), {'kernel32.dll', 'user32.dll', 'd3d11.dll', 'd3dcompiler_47.dll'})
            self.assertIn('D3D11CreateDeviceAndSwapChain', imp11['d3d11.dll'])
            self.assertIn('D3DCompile', imp11['d3dcompiler_47.dll'])

            info9 = sw['inspect_pe'](p1['d3d9_probe'])
            self.assertEqual(info9['machine'], sw['IMAGE_FILE_MACHINE_I386'])
            self.assertEqual(info9['subsystem'], sw['IMAGE_SUBSYSTEM_WINDOWS_CUI'])
            self.assertFalse(info9['is_pe32_plus'])
            imp9 = {k.lower(): set(v) for k, v in info9['imports'].items()}
            self.assertEqual(set(imp9.keys()), {'kernel32.dll', 'user32.dll', 'd3d9.dll'})
            self.assertIn('Direct3DCreate9', imp9['d3d9.dll'])

    def test_synthetic_wine_kit_replaces_bundled_moltenvk_and_catches_faults(self):
        """Staging replaces Wine's bundled `@rpath/libMoltenVK.dylib` with the ANV bridge and catches faults."""
        wsi_kit = default_wsi_kit_dir()
        if wsi_kit is None:
            self.skipTest('build/vulkan-1037-kit not present')

        with tempfile.TemporaryDirectory() as td:
            td_path = Path(td)
            env = sw['clean_env'](sw['DEFAULT_XCODE'], td_path / 'tmp')

            # Construct synthetic Wine Stable.app matching upstream Mach-O rpath + dlopen layout.
            wine_src = td_path / 'wine-src'
            wapp = wine_src / 'Wine Stable.app'
            wine_prefix = wapp / 'Contents/Resources/wine'
            (wapp / 'Contents/MacOS').mkdir(parents=True)
            (wine_prefix / 'bin').mkdir(parents=True)
            (wine_prefix / 'lib/wine/x86_64-unix').mkdir(parents=True)
            (wine_prefix / 'lib/wine/x86_64-windows').mkdir(parents=True)
            (wine_prefix / 'lib/wine/i386-windows').mkdir(parents=True)
            (wine_prefix / 'share/wine/gecko').mkdir(parents=True)
            (wine_prefix / 'share/wine/gecko/wine-gecko.msi').write_bytes(b'gecko-payload')
            (wapp / 'Contents/Info.plist').write_text(
                '<?xml version="1.0" encoding="UTF-8"?>\n'
                '<plist version="1.0"><dict>'
                '<key>CFBundleExecutable</key><string>wine</string>'
                '<key>CFBundleIdentifier</key><string>org.winehq.wine-stable.wine</string>'
                '</dict></plist>\n'
            )

            compile_macho_stub('int main(void) { return 0; }\n', wapp / 'Contents/MacOS/wine', env=env)
            compile_macho_stub('int main(void) { return 0; }\n', wine_prefix / 'bin/wine', env=env)
            (wine_prefix / 'bin/wineboot').symlink_to('wine')

            # Foreign upstream libMoltenVK.dylib sitting directly on win32u.so's @loader_path/../../ rpath.
            upstream_mvk = wine_prefix / 'lib/libMoltenVK.dylib'
            compile_macho_stub(
                'const char *tag = "Upstream-Metal-MoltenVK";\n',
                upstream_mvk,
                extra_flags=('-dynamiclib', '-Wl,-install_name,@rpath/libMoltenVK.dylib'),
                env=env,
            )
            compile_macho_stub(
                'int helper(void) { return 1; }\n',
                wine_prefix / 'lib/libhelper.1.0.dylib',
                extra_flags=('-dynamiclib', '-Wl,-install_name,@rpath/libhelper.1.dylib'),
                env=env,
            )
            (wine_prefix / 'lib/libhelper.1.dylib').symlink_to('libhelper.1.0.dylib')

            compile_macho_stub(
                'const char *dl = "libMoltenVK.dylib";\n',
                wine_prefix / 'lib/wine/x86_64-unix/win32u.so',
                extra_flags=('-bundle', '-Wl,-rpath,@loader_path/', '-Wl,-rpath,@loader_path/../../'),
                env=env,
            )
            compile_macho_stub(
                'const char *s1 = "vkCreateMetalSurfaceEXT";\nconst char *s2 = "CAMetalLayer";\n',
                wine_prefix / 'lib/wine/x86_64-unix/winemac.so',
                extra_flags=('-bundle', '-Wl,-rpath,@loader_path/', '-Wl,-rpath,@loader_path/../../'),
                env=env,
            )
            compile_macho_stub(
                'int wvk(void) { return 0; }\n',
                wine_prefix / 'lib/wine/x86_64-unix/winevulkan.so',
                extra_flags=('-bundle', '-Wl,-rpath,@loader_path/', '-Wl,-rpath,@loader_path/../../'),
                env=env,
            )
            for m in (
                wapp / 'Contents/MacOS/wine',
                wine_prefix / 'bin/wine',
                upstream_mvk,
                wine_prefix / 'lib/libhelper.1.0.dylib',
                wine_prefix / 'lib/wine/x86_64-unix/win32u.so',
                wine_prefix / 'lib/wine/x86_64-unix/winemac.so',
                wine_prefix / 'lib/wine/x86_64-unix/winevulkan.so',
            ):
                sw['run_cmd'](['/usr/bin/codesign', '--force', '--sign', '-', m], env=env)

            # Synthetic Wine Windows system DLLs + DXVK + VKD3D-Proton PE stubs.
            dll_work = td_path / 'dll-work'
            compile_pe_dll_stub('KERNEL32.dll', sw['KERNEL32_EXPORTS_X64'],
                                wine_prefix / 'lib/wine/x86_64-windows/kernel32.dll',
                                arch='x86_64', pe_tools=self.pe_tools, env=env, work_dir=dll_work / 'k64')
            compile_pe_dll_stub('USER32.dll', sw['USER32_EXPORTS_X64'],
                                wine_prefix / 'lib/wine/x86_64-windows/user32.dll',
                                arch='x86_64', pe_tools=self.pe_tools, env=env, work_dir=dll_work / 'u64')
            compile_pe_dll_stub('d3dcompiler_47.dll', sw['D3DCOMPILER_EXPORTS_X64'],
                                wine_prefix / 'lib/wine/x86_64-windows/d3dcompiler_47.dll',
                                arch='x86_64', pe_tools=self.pe_tools, env=env, work_dir=dll_work / 'c64')

            k32_x86_names = [s.split('@')[0] for s in sw['KERNEL32_STDCALL_X86']]
            u32_x86_names = [s.split('@')[0] for s in sw['USER32_STDCALL_X86']]
            compile_pe_dll_stub('KERNEL32.dll', k32_x86_names,
                                wine_prefix / 'lib/wine/i386-windows/kernel32.dll',
                                arch='i386', pe_tools=self.pe_tools, env=env, work_dir=dll_work / 'k32')
            compile_pe_dll_stub('USER32.dll', u32_x86_names,
                                wine_prefix / 'lib/wine/i386-windows/user32.dll',
                                arch='i386', pe_tools=self.pe_tools, env=env, work_dir=dll_work / 'u32')

            dxvk_src = td_path / 'dxvk-src/dxvk-2.7.1'
            (dxvk_src / 'x64').mkdir(parents=True)
            (dxvk_src / 'x32').mkdir(parents=True)
            for dll in sw['DXVK_DLLS']:
                ex64 = sw['D3D11_EXPORTS_X64'] if dll == 'd3d11.dll' else ('DxvkStub',)
                ex32 = ('Direct3DCreate9',) if dll == 'd3d9.dll' else ('DxvkStub',)
                compile_pe_dll_stub(dll, ex64, dxvk_src / 'x64' / dll,
                                    arch='x86_64', pe_tools=self.pe_tools, env=env, work_dir=dll_work / f'dx64_{dll}')
                compile_pe_dll_stub(dll, ex32, dxvk_src / 'x32' / dll,
                                    arch='i386', pe_tools=self.pe_tools, env=env, work_dir=dll_work / f'dx32_{dll}')

            vkd3d_src = td_path / 'vkd3d-src/vkd3d-proton-3.1'
            (vkd3d_src / 'x64').mkdir(parents=True)
            (vkd3d_src / 'x86').mkdir(parents=True)
            for dll in sw['VKD3D_DLLS']:
                compile_pe_dll_stub(dll, ('D3D12CreateDevice',), vkd3d_src / 'x64' / dll,
                                    arch='x86_64', pe_tools=self.pe_tools, env=env, work_dir=dll_work / f'vk64_{dll}')
                compile_pe_dll_stub(dll, ('D3D12CreateDevice',), vkd3d_src / 'x86' / dll,
                                    arch='i386', pe_tools=self.pe_tools, env=env, work_dir=dll_work / f'vk32_{dll}')

            cache_dir = td_path / 'cache'
            cache_dir.mkdir()
            wine_tar = cache_dir / 'wine-stable-11.0_1-osx64.tar.gz'
            dxvk_tar = cache_dir / 'dxvk-2.7.1.tar.gz'
            vkd3d_tar = cache_dir / 'vkd3d-proton-3.1.tar.zst'
            make_tar_gz(wine_src, wine_tar)
            make_tar_gz(td_path / 'dxvk-src', dxvk_tar)
            make_tar_zst(td_path / 'vkd3d-src', vkd3d_tar, env)

            # Build synthetic lock file pointing to our synthetic archive digests.
            lock_lines = []
            for line in sw['LOCK_PATH'].read_text().splitlines():
                if line.startswith('archive\twine-stable\t'):
                    lock_lines.append(
                        f'archive\twine-stable\thttps://example.invalid/{wine_tar.name}\t{sw["sha256"](wine_tar)}'
                    )
                elif line.startswith('archive\tdxvk\t'):
                    lock_lines.append(
                        f'archive\tdxvk\thttps://example.invalid/{dxvk_tar.name}\t{sw["sha256"](dxvk_tar)}'
                    )
                elif line.startswith('archive\tvkd3d-proton\t'):
                    lock_lines.append(
                        f'archive\tvkd3d-proton\thttps://example.invalid/{vkd3d_tar.name}\t{sw["sha256"](vkd3d_tar)}'
                    )
                else:
                    lock_lines.append(line)
            synth_lock = td_path / 'sources.lock'
            synth_lock.write_text('\n'.join(lock_lines) + '\n')

            out_kit = td_path / 'wine-synth-kit'
            rec = sw['stage_wine_dxvk_kit'](
                out_kit,
                wsi_kit=wsi_kit,
                cache_dir=cache_dir,
                lock_path=synth_lock,
            )
            self.assertNotEqual(
                rec['wsi_kit']['moltenvk_bridge_sha256'],
                rec['wsi_kit']['replaced_upstream_moltenvk_sha256'],
            )
            self.assertFalse((out_kit / 'kit' / sw['WINE_REL_ROOT'] / 'share/wine/gecko').exists())
            self.assertEqual([p for p in (out_kit / 'kit').rglob('*') if p.is_symlink()], [])
            sxe['verify_userland_kit'](out_kit)

            # Fault 1: Corrupt cached tarball against locked SHA-256 -> staging aborts.
            bad_lock = td_path / 'bad-sources.lock'
            bad_lock.write_text(synth_lock.read_text().replace(sw['sha256'](dxvk_tar), '0' * 64))
            with self.assertRaisesRegex(SystemExit, 'sha256 .* != locked'):
                sw['stage_wine_dxvk_kit'](td_path / 'bad-out', wsi_kit=wsi_kit, cache_dir=cache_dir,
                                          lock_path=bad_lock)

            # Fault 2: Regress staged libMoltenVK.dylib back to upstream Metal MoltenVK -> audit rejects.
            staged_mvk = out_kit / 'kit' / sw['WINE_REL_ROOT'] / 'lib/libMoltenVK.dylib'
            shutil.copyfile(upstream_mvk, staged_mvk)
            sw['run_cmd'](['/usr/bin/codesign', '--force', '--sign', '-', staged_mvk], env=env)
            sw['run_cmd'](['/usr/bin/codesign', '--force', '--sign', '-', out_kit / 'kit/Wine Stable.app'], env=env)
            meta = json.loads((out_kit / 'kit/kit.json').read_text())
            meta['files'] = sxe['tree_hashes'](out_kit / 'kit', skip=('kit.json',))
            (out_kit / 'kit/kit.json').write_text(json.dumps(meta))
            with self.assertRaisesRegex(SystemExit, 'not the BigSurf MoltenVK-to-ANV bridge'):
                sw['verify_staged_kit'](out_kit)

            # Fault 3: Restore ANV bridge, then remove d3dcompiler_47.dll -> PE symbol closure check rejects.
            out_kit2 = td_path / 'wine-synth-kit-2'
            sw['stage_wine_dxvk_kit'](out_kit2, wsi_kit=wsi_kit, cache_dir=cache_dir, lock_path=synth_lock)
            (out_kit2 / 'kit' / sw['WINE_REL_ROOT'] / 'lib/wine/x86_64-windows/d3dcompiler_47.dll').unlink()
            sw['run_cmd'](['/usr/bin/codesign', '--force', '--sign', '-', out_kit2 / 'kit/Wine Stable.app'], env=env)
            meta2 = json.loads((out_kit2 / 'kit/kit.json').read_text())
            meta2['files'] = sxe['tree_hashes'](out_kit2 / 'kit', skip=('kit.json',))
            (out_kit2 / 'kit/kit.json').write_text(json.dumps(meta2))
            with self.assertRaisesRegex(SystemExit, 'imports missing DLL d3dcompiler_47.dll'):
                sw['verify_staged_kit'](out_kit2)

    def test_staged_wine_dxvk_1039_kit_end_to_end_closure(self):
        """Verifies the real `build/wine-dxvk-1039-kit` Mach-O + Vulkan + PE closure when staged."""
        kit_dir = default_wine_kit_dir()
        if kit_dir is None:
            self.skipTest('build/wine-dxvk-1039-kit not staged')
        audit = sw['verify_staged_kit'](kit_dir)
        self.assertGreaterEqual(audit['macho_files_verified'], 70)
        self.assertIn('d3d11.dll', {k.lower() for k in audit['d3d11_probe_imports']})
        self.assertIn('d3d9.dll', {k.lower() for k in audit['d3d9_probe_imports']})


if __name__ == '__main__':
    unittest.main()
