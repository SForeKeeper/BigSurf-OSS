"""preflight-xe T-CONFIG-OFF for the display profile proves from the profile and fork-edited sources that xe display
is probed only after stage 2's unconditional hardware prechecks, while profiles without `config` stay unchanged.
Run: python3 -I tools/tests/test_preflight_display.py
"""
import importlib.util
import json
import tempfile
import unittest
from pathlib import Path

ROOT = Path(__file__).resolve().parents[2]
spec = importlib.util.spec_from_file_location('preflight_xe', ROOT / 'tools/preflight-xe.py')
pf = importlib.util.module_from_spec(spec)
spec.loader.exec_module(pf)

CONFIG = json.loads((ROOT / 'kexts/BigSurfXe/build-config.json').read_text())
PCI = 'vendor/linux-6.14/drivers/gpu/drm/xe/xe_pci.c'
MODULE = 'glue/xe/bsxe_xe_module.c'
PRISTINE_PCI = ('\txe->info.probe_display = IS_ENABLED(CONFIG_DRM_XE_DISPLAY) &&\n'
                '\t\t\t\t xe_modparam.probe_display &&\n\t\t\t\t desc->has_display;\n')
EDITED_PCI = ('\t/* BigSurf E-DISP-1: the display stays with macOS unless profile disp\'s pre-checks set probe_display */\n'
              '\txe->info.probe_display = IS_ENABLED(CONFIG_DRM_XE_DISPLAY) && xe_modparam.probe_display && '
              'desc->has_display;\n')
CONSTANT_PCI = ('\t/* BigSurf E-DISP-1: the display stays with macOS; xe never probes it */\n'
                '\txe->info.probe_display = 1;\n')
ADMIT = 'glue/xnu/display/bsxe_display_xnu.cpp'
ADMITTED = ('    Decline d = runPrechecks();\n'
            '    bsxe_display_set_probe(d == Decline::None);\n')


class DisplayGate(unittest.TestCase):
    def work(self, d, pci=EDITED_PCI, module_default='false', admit=ADMITTED):
        src = Path(d) / 'src'
        for rel, text in ((PCI, 'static void f(void)\n{\n' + pci + '}\n'),
                          (MODULE, 'struct xe_modparam xe_modparam = {\n\t.probe_display = %s,\n};\n' % module_default),
                          (ADMIT, admit)):
            (src / rel).parent.mkdir(parents=True, exist_ok=True)
            (src / rel).write_text(text)
        return Path(d)

    def gate(self, profile, work):
        return pf.config_gates(CONFIG, profile, work)

    def test_disp_profile_passes_with_the_guarantee(self):
        with tempfile.TemporaryDirectory() as d:
            r = self.gate(CONFIG['stage_profiles']['disp'], self.work(d))
            self.assertTrue(r['pass'], r['details'])
            self.assertEqual(r['details']['enabled_by_profile'], ['DRM_XE_DISPLAY'])

    def test_the_real_tree_holds_the_guarantee(self):
        """The repository's own module default and E-DISP-1 text, as a build lays them out."""
        fspec = importlib.util.spec_from_file_location('fork_xe', ROOT / 'tools/fork-xe.py')
        fx = importlib.util.module_from_spec(fspec)
        fspec.loader.exec_module(fx)
        kext = ROOT / 'kexts/BigSurfXe'
        pci = (kext / PCI).read_text()
        for e in fx.load(kext / 'fork_edits.py'):
            if e.path == PCI:
                pci, _ = fx._apply_one(pci, e)
        with tempfile.TemporaryDirectory() as d:
            src = Path(d) / 'src'
            for rel, text in ((PCI, pci), (MODULE, (kext / MODULE).read_text()), (ADMIT, (kext / ADMIT).read_text())):
                (src / rel).parent.mkdir(parents=True, exist_ok=True)
                (src / rel).write_text(text)
            r = self.gate(CONFIG['stage_profiles']['disp'], Path(d))
            self.assertTrue(r['pass'], r['details'])
            # and the pristine xe_pci.c fails the same check
            (src / PCI).write_text((kext / PCI).read_text())
            self.assertFalse(self.gate(CONFIG['stage_profiles']['disp'], Path(d))['pass'])

    def test_each_missing_piece_fails(self):
        disp = CONFIG['stage_profiles']['disp']
        cases = {
            'E-DISP-1 not applied': (disp, dict(pci=PRISTINE_PCI)),
            'E-DISP-1 forcing a constant': (disp, dict(pci=CONSTANT_PCI)),
            'module default true': (disp, dict(module_default='true')),
            'legacy exact boot argument': (disp, dict(admit='    PE_parse_boot_argn("bigsurf-xe-display", &arg, sizeof arg);\n' + ADMITTED)),
            'precheck call missing': (disp, dict(admit=ADMITTED.split('\n')[1] + '\n')),
            'parameter set twice': (disp, dict(admit=ADMITTED + '    bsxe_display_set_probe(1);\n')),
            'admission unit missing': (disp, dict(admit='')),
            'profile silent on probing': ({k: v for k, v in disp.items() if k != 'display_probe'}, {}),
            'profile asks to probe': (dict(disp, display_probe=True), {}),
        }
        for name, (profile, variant) in cases.items():
            with self.subTest(name), tempfile.TemporaryDirectory() as d:
                r = self.gate(profile, self.work(d, **variant))
                self.assertFalse(r['pass'], r['details'])
                self.assertTrue(r['details']['display_probe_problems'])
        with tempfile.TemporaryDirectory() as d:
            r = self.gate(disp, None)
            self.assertFalse(r['pass'])

    def test_profile_may_not_enable_other_required_off_names(self):
        with tempfile.TemporaryDirectory() as d:
            profile = dict(CONFIG['stage_profiles']['disp'], config={'DRM_XE_DISPLAY': '1', 'HWMON': '1'})
            r = self.gate(profile, self.work(d))
            self.assertFalse(r['pass'])
            self.assertIn('HWMON', r['details']['forbidden_but_defined'])

    def test_profile_config_off_drops_a_global_name(self):
        """disp turns BACKLIGHT_CLASS_DEVICE off (no Linux backlight class device); it is then off, not defined."""
        with tempfile.TemporaryDirectory() as d:
            disp = CONFIG['stage_profiles']['disp']
            self.assertIn('BACKLIGHT_CLASS_DEVICE', CONFIG['config'])
            r = self.gate(disp, self.work(d))
            self.assertTrue(r['pass'], r['details'])
            self.assertEqual(r['details']['profile_off'], ['BACKLIGHT_CLASS_DEVICE'])
            self.assertEqual(r['details']['defined_and_off'], [])

    def test_profiles_without_config_unchanged(self):
        base = pf.config_gates(CONFIG)
        for name in ('d0', 'd1', 'd2'):
            with self.subTest(name):
                self.assertEqual(pf.config_gates(CONFIG, CONFIG['stage_profiles'][name], None), base)
        self.assertTrue(base['pass'], base['details'])
        self.assertIn('DRM_XE_DISPLAY', CONFIG['config_off'])


if __name__ == '__main__':
    unittest.main()
