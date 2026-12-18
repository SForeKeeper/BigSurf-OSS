"""#105 N6.2: container ingress of the patched ICD (Mesa 9005-bigsurf-container-ingress.patch) in the Surface
userland, under Rosetta on Mesa's i915 noop drm-shim as Lunar Lake. A container of this build's
libbigsurf_air2nir.dylib becomes a pipeline; the same container naming another build, or with a NIR byte changed
under its recorded digest, is refused by vkCreateGraphicsPipelines.

Uses the newest passing build/xe-userland-NNN that stages the frontend library (BSXE_XE_USERLAND overrides) and the
Surface capture's recipes; skips when either or Rosetta is missing.
"""
import json
import os
from pathlib import Path
import platform
import runpy
import subprocess
import tempfile
import unittest

ROOT = Path(__file__).resolve().parents[2]
KIT = runpy.run_path(str(ROOT / 'userspace/SurfinAir/kit/kit_check.py'), run_name='kit_check')
VK_ERROR_UNKNOWN = -13


def userland():
    if os.environ.get('BSXE_XE_USERLAND'):
        return Path(os.environ['BSXE_XE_USERLAND'])
    builds = []
    for path in (ROOT / 'build').glob('xe-userland-[0-9][0-9][0-9]'):
        try:
            ok = json.loads((path / 'build.json').read_text()).get('pass') is True
        except (OSError, ValueError):
            continue
        if ok and (path / 'stage/lib/libbigsurf_air2nir.dylib').exists():
            builds.append(path)
    return max(builds, key=lambda p: p.name) if builds else None


def rosetta():
    return platform.system() == 'Darwin' and subprocess.run(['arch', '-x86_64', '/usr/bin/true'],
                                                            capture_output=True).returncode == 0


class ContainerIngress(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        cls.userland = userland()
        if cls.userland is None or not rosetta() or not (KIT['CAPTURE'] / 'recipes').is_dir():
            raise unittest.SkipTest('needs a userland with libbigsurf_air2nir.dylib, Rosetta and the Surface capture')
        cls.tmp = tempfile.TemporaryDirectory(prefix='bsn-kit-test-')
        cls.work = Path(cls.tmp.name)
        cls.kit = KIT['build_kit'](cls.userland, cls.work, 'x86_64')
        rows = KIT['inputs'](KIT['CAPTURE'], KIT['QUARTZCORE'], cls.work)
        cls.rows = {stage: next(r for r in rows if r[1] == stage) for stage in ('vertex', 'fragment')}

    @classmethod
    def tearDownClass(cls):
        cls.tmp.cleanup()

    def refuse(self, stage):
        manifest = self.work / f'{stage}.tsv'
        KIT['write_manifest']([self.rows[stage]], manifest)
        rc, lines, err = KIT['compile_run'](self.kit, self.userland / 'stage/lib/libbigsurf_air2nir.dylib', manifest,
                                            self.work / stage)
        self.assertEqual(lines[-1]['compiled'], 1, err)
        container = self.work / stage / f'{self.rows[stage][0]}.bsn'
        vs = KIT['vertex_spirv'](self.kit, container, self.work, {}) if stage == 'fragment' else '-'
        rc, lines, err = KIT['run_json']([self.kit, 'refuse', self.userland / 'stage/lib/libvulkan_intel.dylib',
                                          container, vs], env=KIT['anv_env'](self.userland, self.work))
        self.assertEqual(lines[0]['device_id'], 0x64a0)
        self.assertEqual(lines[-1], {'summary': 'refuse', 'as_is': 0, 'other_build_id': VK_ERROR_UNKNOWN,
                                     'changed_payload': VK_ERROR_UNKNOWN}, err[-2000:])

    def test_vertex_container(self):
        self.refuse('vertex')

    def test_fragment_container_after_spirv_vertex_stage(self):
        self.refuse('fragment')


if __name__ == '__main__':
    unittest.main()
