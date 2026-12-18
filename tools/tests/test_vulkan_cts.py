#!/usr/bin/env python3
"""Host verification for #481: upstream Khronos deqp-vk + Metal-route compilation over ANV + Surface guards.

Exercises only production code:
  1. Upstream Khronos `deqp-vk` (`vulkan-cts-1.4.7.1`) running real `dEQP-VK.*` cases over the staged
     `libvulkan.1.dylib` + `libvulkan_intel.dylib` (ANV) + `libdrm.2.dylib` + `libbsxe_xe_noop_drm_shim.dylib`
     on Lunar Lake (`INTEL_STUB_GPU_PLATFORM=lnl`).
  2. `bsxe-metal-route --compile-only` compiling all `cts_metal.metal` `.spv` (`libnvmtl_translate.dylib`)
     and `.bsn` (`libbigsurf_air2nir.dylib`) compute and graphics shaders into live Xe2 pipelines inside ANV
     with `shaderInt8`, `shaderInt64`, and `shaderFloatControls2` enabled.
  3. Production `tools/stage-xe.py` kit verification and `tools/test-gpu-xe.py` Surface guards (requiring
     `deqp.exit == '0'`, non-empty passing `deqp.qpa`, and `executed == True` on hardware runs).
"""

import importlib.util
import json
import os
import platform
import runpy
import subprocess
import sys
import tempfile
import unittest
from pathlib import Path

HERE = Path(__file__).resolve().parent
ROOT = HERE.parents[1]
SHIM_BUILD_PY = ROOT / 'userspace/BigSurfXe/shim/build.py'
BUILD_CTS_PY = ROOT / 'tools/build-vulkan-cts.py'

_TEMP_DIR = None
KIT_BUILD = None
SHIM_DIR = None


def _rosetta_available() -> bool:
    return platform.system() == 'Darwin' and (
        platform.machine() == 'x86_64' or
        subprocess.run(['arch', '-x86_64', '/usr/bin/true'], capture_output=True).returncode == 0
    )


def _load_module(name: str, path: Path):
    spec = importlib.util.spec_from_file_location(name, path)
    mod = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(mod)
    return mod


def setUpModule():
    global _TEMP_DIR, KIT_BUILD, SHIM_DIR
    if not _rosetta_available():
        raise unittest.SkipTest('requires macOS with x86_64 / Rosetta')

    _TEMP_DIR = tempfile.TemporaryDirectory(prefix='bsxe-test-vk-cts-')
    tmp_root = Path(_TEMP_DIR.name)

    reuse = os.environ.get('BSXE_VK_CTS_BUILD')
    if reuse:
        KIT_BUILD = Path(reuse).resolve()
    else:
        KIT_BUILD = tmp_root / 'vk-cts-kit'
        env = dict(os.environ, TMPDIR=str(tmp_root))
        subprocess.run([sys.executable, '-I', str(BUILD_CTS_PY), '--output', str(KIT_BUILD)],
                       env=env, check=True)

    bjson = json.loads((KIT_BUILD / 'build.json').read_text())
    userland = Path(bjson['userland']).resolve()
    shim_mod = _load_module('bsxe_shim_build_cts', SHIM_BUILD_PY)
    shim_mod.B1_WORK = str(userland.parent / 'xe-userland.work')
    SHIM_DIR = tmp_root / 'xe-shim'
    old_path = os.environ.get('PATH', '')
    os.environ['PATH'] = f'/opt/homebrew/bin:{old_path}'
    try:
        shim_mod.build(SHIM_DIR, userland)
    finally:
        os.environ['PATH'] = old_path


def tearDownModule():
    if _TEMP_DIR is not None:
        _TEMP_DIR.cleanup()


class UpstreamVulkanCtsTests(unittest.TestCase):
    def test_upstream_deqp_vk_executes_against_anv_and_xe_shim(self):
        """Runs Khronos deqp-vk against staged libvulkan.1.dylib + libvulkan_intel.dylib + xe noop shim."""
        kit = KIT_BUILD / 'kit'
        deqp = kit / 'bin/deqp-vk'
        icd_json = kit / 'share/vulkan/icd.d/intel_icd.x86_64.json'
        shim_dylib = SHIM_DIR / 'libbsxe_xe_noop_drm_shim.dylib'
        self.assertTrue(deqp.is_file())
        self.assertTrue(shim_dylib.is_file())

        cases = [
            'dEQP-VK.info.device',
            'dEQP-VK.api.driver_properties.driver_id_match',
            'dEQP-VK.api.smoke.create_sampler',
            'dEQP-VK.api.smoke.create_shader',
        ]
        with tempfile.TemporaryDirectory(prefix='deqp-anv-run-') as run_tmp:
            tmp_p = Path(run_tmp)
            caselist = tmp_p / 'smoke.txt'
            caselist.write_text('\n'.join(cases) + '\n')
            qpa = tmp_p / 'smoke.qpa'
            # Notice NO DYLD_LIBRARY_PATH is passed: libvulkan_intel.dylib resolves libdrm.2.dylib via @loader_path.
            env = {
                'PATH': '/usr/bin:/bin',
                'HOME': run_tmp,
                'TMPDIR': run_tmp,
                'VK_DRIVER_FILES': str(icd_json),
                'VK_ICD_FILENAMES': str(icd_json),
                'DYLD_INSERT_LIBRARIES': str(shim_dylib),
                'INTEL_STUB_GPU_PLATFORM': 'lnl',
                'MESA_SHADER_CACHE_DISABLE': 'true',
            }
            res = subprocess.run([
                str(deqp),
                f'--deqp-vk-library-path={kit / "lib/libvulkan.1.dylib"}',
                f'--deqp-archive-dir={kit / "share/vulkan-cts"}',
                f'--deqp-caselist-file={caselist}',
                f'--deqp-log-filename={qpa}',
                '--deqp-shadercache=disable',
                '--deqp-log-images=disable',
                '--deqp-log-shader-sources=disable',
            ], cwd=run_tmp, env=env, capture_output=True, text=True, timeout=60)
            self.assertEqual(res.returncode, 0, msg=f'stdout:\n{res.stdout}\nstderr:\n{res.stderr}')
            qpa_text = qpa.read_text()
            self.assertEqual(qpa_text.count('<Result StatusCode="Pass">'), len(cases))

    def test_metal_spirv_and_bsn_nir_pipelines_compile_in_anv(self):
        """Compiles all cts_metal.metal .spv and .bsn shaders through ANV vkCreate*Pipelines."""
        kit = KIT_BUILD / 'kit'
        route_bin = kit / 'bin/bsxe-metal-route'
        icd_json = kit / 'share/vulkan/icd.d/intel_icd.x86_64.json'
        shim_dylib = SHIM_DIR / 'libbsxe_xe_noop_drm_shim.dylib'

        with tempfile.TemporaryDirectory(prefix='metal-route-anv-') as run_tmp:
            env = {
                'PATH': '/usr/bin:/bin',
                'HOME': run_tmp,
                'TMPDIR': run_tmp,
                'VK_DRIVER_FILES': str(icd_json),
                'VK_ICD_FILENAMES': str(icd_json),
                'DYLD_INSERT_LIBRARIES': str(shim_dylib),
                'INTEL_STUB_GPU_PLATFORM': 'lnl',
                'MESA_SHADER_CACHE_DISABLE': 'true',
            }
            res = subprocess.run([
                str(route_bin),
                '--compile-only',
                '--vk-lib', str(kit / 'lib/libvulkan.1.dylib'),
                '--shaders', str(kit / 'share/vulkan-cts/shaders'),
            ], env=env, capture_output=True, text=True, timeout=60)
            self.assertEqual(res.returncode, 0, msg=f'stdout:\n{res.stdout}\nstderr:\n{res.stderr}')
            records = [json.loads(line) for line in res.stdout.splitlines() if line.strip()]
            cases = [r for r in records if r.get('schema') == 'bsxe-vk-cts/1']
            summary = next(r for r in records if r.get('schema') == 'bsxe-vk-cts-summary/1')
            self.assertEqual(len(cases), 9)  # 5 SPIR-V routes + 4 BSN NIR routes
            self.assertTrue(all(r['pass'] is True and r['executed'] is False for r in cases))
            self.assertTrue(summary['pass'])
            self.assertFalse(summary['executed'])

    def test_surface_kit_and_deqp_exit_guards(self):
        """Verifies stage-xe.py accepts vk-cts-kit and judge_test fails when deqp.exit/deqp.qpa/executed are missing."""
        stage_mod = runpy.run_path(str(ROOT / 'tools/stage-xe.py'))
        kit_dir, meta = stage_mod['verify_userland_kit'](KIT_BUILD)
        self.assertEqual(kit_dir, (KIT_BUILD / 'kit').resolve())
        self.assertEqual(meta['tool'], 'tools/build-vulkan-cts.py')
        self.assertTrue(meta['libdrm_has_bigsurf_accel'])

        gpu_mod = runpy.run_path(str(ROOT / 'tools/test-gpu-xe.py'))
        judge = gpu_mod['judge_test']
        good_stdout = (
            '{"schema":"bsxe-vk-cts/1","case":"metal_route.compute_buf.spirv","route":"metal-spirv",'
            '"pass":true,"executed":true,"sha256":"' + ('a' * 64) + '"}\n'
            '{"schema":"bsxe-vk-cts-summary/1","pass":true,"total":1,"passed":1,"failed":0,"executed":true}\n'
        ).encode()
        good_qpa = (
            '#beginTestCaseResult dEQP-VK.api.smoke.create_shader\n'
            '<?xml version="1.0" encoding="UTF-8"?>\n'
            '<TestCaseResult><Result StatusCode="Pass">ok</Result></TestCaseResult>\n'
            '#endTestCaseResult\n'
        ).encode()

        # Missing deqp.exit MUST fail (Finding 2).
        st, _, _, _ = judge('vk-cts', {'exit': b'0\n', 'stdout': good_stdout, 'deqp.qpa': good_qpa}, None, False)
        self.assertEqual(st, 'fail')

        # Non-zero deqp.exit MUST fail.
        st, _, _, _ = judge('vk-cts', {'exit': b'0\n', 'stdout': good_stdout, 'deqp.exit': b'127\n', 'deqp.qpa': good_qpa},
                            None, False)
        self.assertEqual(st, 'fail')

        # Empty/missing deqp.qpa MUST fail.
        st, _, _, _ = judge('vk-cts', {'exit': b'0\n', 'stdout': good_stdout, 'deqp.exit': b'0\n'}, None, False)
        self.assertEqual(st, 'fail')

        # Compile-only (executed: false) MUST fail on Surface judge_test.
        compile_stdout = good_stdout.replace(b'"executed":true', b'"executed":false')
        st, _, _, _ = judge('vk-cts', {'exit': b'0\n', 'stdout': compile_stdout, 'deqp.exit': b'0\n', 'deqp.qpa': good_qpa},
                            None, False)
        self.assertEqual(st, 'fail')

        # Complete passing dEQP + executed Metal-route passes.
        st, _, _, _ = judge('vk-cts', {'exit': b'0\n', 'stdout': good_stdout, 'deqp.exit': b'0\n', 'deqp.qpa': good_qpa},
                            None, False)
        self.assertEqual(st, 'pass')


if __name__ == '__main__':
    unittest.main()
