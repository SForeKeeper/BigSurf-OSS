"""Tests for the display Surface tooling: prepare-display-kit.py, stage-display.py install/uninstall/boot-args and
test-display-remote.py, on synthetic builds and a fake ssh transport (no Surface, nothing from refs/). The retired #44
BAR2 modes (inherited, ram-scanout, memory-exerciser, bigsurf-display=1) are gone with their build variants."""

import argparse
import contextlib
import hashlib
import importlib.util
import io
import json
import os
from pathlib import Path
import plistlib
import shutil
import struct
import tempfile
import unittest

HERE = Path(__file__).resolve().parent
ROOT = HERE.parents[1]
BASE_KIT = ROOT / 'private/boot-pm-108-kit'


def load(name, path):
    spec = importlib.util.spec_from_file_location(name, ROOT / path)
    module = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(module)
    return module


prep = load('prepare_display_kit', 'tools/prepare-display-kit.py')
st = load('stage_display', 'tools/stage-display.py')
rd = load('test_display_remote', 'tools/test-display-remote.py')
XE = st.xe_tool()


def sha(data):
    return hashlib.sha256(data).hexdigest()


def macho():
    return struct.pack('<8I', 0xFEEDFACF, 0x01000007, 3, 11, 0, 0, 0, 0) + b'\0' * 256 + b'BigSurfIntelFramebuffer'


class Fixture:
    """A tools/test-display.py-shaped validation (report.json, candidate/) and a base kit."""

    def __init__(self, root, base=None):
        self.root = root
        self.validation = root / 'validation'
        self.candidate = self.validation / 'candidate'
        bundle = self.candidate / 'BigSurfDisplay.kext/Contents'
        (bundle / 'MacOS').mkdir(parents=True)
        (bundle / 'Info.plist').write_bytes((ROOT / 'drivers/Display/Info.plist').read_bytes())
        (bundle / 'MacOS/BigSurfDisplay').write_bytes(macho())
        self.build = {'candidate_only': True, 'hardware_qualified': False, 'installation_performed': False,
                      'bundle': 'framebuffer', 'variant': 'adopt', 'binary_sha256': sha(macho())}
        # #36 R2-A: the early bundle (org.bigsurf.DisplayEarly) beside it, as tools/test-display.py builds it.
        self.early = self.validation / 'candidate-early'
        early = self.early / 'BigSurfDisplayEarly.kext/Contents'
        (early / 'MacOS').mkdir(parents=True)
        (early / 'Info.plist').write_bytes((ROOT / 'drivers/Display/early/Info.plist').read_bytes())
        (early / 'MacOS/BigSurfDisplayEarly').write_bytes(macho() + b'Early')
        self.early_build = {'candidate_only': True, 'hardware_qualified': False, 'installation_performed': False,
                            'bundle': 'early', 'variant': 'early', 'binary_sha256': sha(macho() + b'Early')}
        self.report = {'offline_verdict': 'PASS', 'counts': {'PASS': 10, 'FAIL': 0, 'NOT RUN': 1},
                       'source_hashes': {'a': '1'}, 'source_hashes_after': {'a': '1'},
                       'candidate_binary_sha256': sha(macho()),
                       'early_candidate_binary_sha256': sha(macho() + b'Early'), 'head': 'abc'}
        self.save()
        if base is None:
            base = root / 'base'
            (base / 'Kexts/Other-001.kext/Contents').mkdir(parents=True)
            (base / 'Kexts/Other-001.kext/Contents/Info.plist').write_bytes(
                plistlib.dumps({'CFBundleIdentifier': 'org.bigsurf.Other'}))
            (base / 'kit.json').write_text(json.dumps({'name': 'base-001', 'holder': 'B', 'risk': 'attended',
                                                        'description': 'base'}))
            self.config = {'Kernel': {'Add': [{'BundlePath': 'Other-001.kext', 'Enabled': True}], 'Quirks': {}},
                           'NVRAM': {'Add': {'7C436110-AB2A-4BBB-A880-FE41995C9F82':
                                             {'boot-args': 'keepsyms=1 -v tlbto_us=0 bigsurfwifi=1'}}},
                           'UEFI': {'Output': {'Resolution': '1024x768'}}}
            (base / 'config.plist').write_bytes(plistlib.dumps(self.config))
        self.base = base
        self.deploys = root / 'deploys'
        self.record(self.base / 'config.plist', '20261104T000000-base')
        self.validator = root / 'ocvalidate'
        self.validator.write_text('#!/bin/sh\necho "No issues found."\nexit 0\n')
        os.chmod(self.validator, 0o755)

    def save(self):
        (self.candidate / 'build.json').write_text(json.dumps(self.build))
        self.report['candidate_build_json_sha256'] = sha((self.candidate / 'build.json').read_bytes())
        (self.early / 'build.json').write_text(json.dumps(self.early_build))
        self.report['early_candidate_build_json_sha256'] = sha((self.early / 'build.json').read_bytes())
        (self.validation / 'report.json').write_text(json.dumps(self.report))

    def record(self, config, name):
        (self.deploys / name).mkdir(parents=True)
        shutil.copy2(config, self.deploys / name / 'config.plist')

    def prepare(self, output='out', **kw):
        args = dict(validator=self.validator, deploys=self.deploys)
        args.update(kw)
        return prep.prepare(self.validation, self.base, 'display-44-200', '200', self.root / output, **args)


class PrepareTests(unittest.TestCase):
    def setUp(self):
        self.tmp = tempfile.TemporaryDirectory()
        self.f = Fixture(Path(self.tmp.name))

    def tearDown(self):
        self.tmp.cleanup()

    def refused(self, check, **kw):
        with self.assertRaises(prep.KitError) as caught:
            self.f.prepare(**kw)
        self.assertIn(check, str(caught.exception))
        self.assertFalse((self.f.root / 'out').exists())
        return str(caught.exception)

    def test_kit_layout_and_manifest(self):
        manifest = self.f.prepare()
        out = self.f.root / 'out'
        config = plistlib.loads((out / 'kit/config.plist').read_bytes())
        self.assertEqual(config['Kernel']['Add'][:-1], self.f.config['Kernel']['Add'])
        entry = config['Kernel']['Add'][-1]
        self.assertEqual((entry['BundlePath'], entry['ExecutablePath'], entry['Enabled']),
                         ('BigSurfDisplayEarly-200.kext', 'Contents/MacOS/BigSurfDisplayEarly', True))
        self.assertEqual({k: v for k, v in config.items() if k != 'Kernel'},
                         {k: v for k, v in self.f.config.items() if k != 'Kernel'})   # boot-args unchanged
        self.assertEqual((out / 'uninstall-kit/config.plist').read_bytes(), (self.f.base / 'config.plist').read_bytes())
        for part in ('kit', 'uninstall-kit'):
            meta = json.loads((out / part / 'kit.json').read_text())
            self.assertEqual((meta['holder'], meta['risk']), ('C', 'attended'))
        self.assertEqual(manifest['changed_files'], ['config.plist', 'kit.json'])
        self.assertEqual(manifest['added_files'], ['Kexts/BigSurfDisplayEarly-200.kext/Contents/Info.plist',
                                                   'Kexts/BigSurfDisplayEarly-200.kext/Contents/MacOS/BigSurfDisplayEarly'])
        self.assertEqual((manifest['variant'], manifest['boot_mode'], manifest['bundle']),
                         ('ram-early', 'ram-early', 'early'))
        boot = manifest['boot_args']
        self.assertEqual(boot['required'], ['bigsurf-ram=3'] + WINDOW)
        self.assertIn('bigsurfxe=1', boot['forbidden'])
        self.assertIn('bigsurf-display=*', boot['forbidden'])
        self.assertEqual(boot['proposed'], 'keepsyms=1 tlbto_us=0 bigsurfwifi=1 bigsurf-ram=3 ' + ' '.join(WINDOW))
        self.assertEqual(boot['command'], "python3 -I tools/surface.py boot-args "
                                          "'keepsyms=1 tlbto_us=0 bigsurfwifi=1 bigsurf-ram=3 " + ' '.join(WINDOW) + "'")
        self.assertEqual(manifest['firmware_resolution'], {'value': '1024x768', 'width': 1024, 'height': 768})
        self.assertFalse(manifest['hardware_qualified'])
        self.assertEqual(manifest['kit_files'], prep.tree_hashes(out, skip=('manifest.json',)))
        st.verify_kit(out)   # the stage-display.py manifest contract

    def test_live_boot_args_with_xe_armed_are_planned_without_it(self):
        manifest = self.f.prepare(boot_args='keepsyms=1 -v tlbto_us=0 bigsurfxe=1 bigsurfwifi=1 msgbuf=4194304')
        boot = manifest['boot_args']
        self.assertEqual(boot['planned_from'], 'given')
        self.assertEqual(boot['proposed'], 'keepsyms=1 tlbto_us=0 bigsurfwifi=1 msgbuf=4194304 bigsurf-ram=3 '
                         + ' '.join(WINDOW))
        self.assertEqual(boot['removed'], ['-v', 'bigsurfxe=1'])

    def test_refuses_base_config_with_xe_armed(self):
        self.f.config['NVRAM']['Add']['7C436110-AB2A-4BBB-A880-FE41995C9F82']['boot-args'] = 'keepsyms=1 bigsurfxe=1'
        (self.f.base / 'config.plist').write_bytes(plistlib.dumps(self.f.config))
        shutil.rmtree(self.f.deploys)
        self.f.record(self.f.base / 'config.plist', '20261104T000000-base')
        self.refused('DK-BOOTARGS')

    def test_refuses_base_that_is_not_installed(self):
        other = self.f.root / 'other.plist'
        other.write_bytes(b'<plist>lane D on top</plist>')
        self.f.record(other, '20261104T100000-xe-d1-121')
        message = self.refused('DK-BASE-INSTALLED')
        self.assertIn('20261104T100000-xe-d1-121', message)
        self.assertIn('another kit', message)
        manifest = self.f.prepare(force_base=True)
        self.assertTrue([c for c in manifest['checks'] if c['check'] == 'DK-BASE-INSTALLED'][0]['details']['forced'])

    def test_refusals(self):
        self.f.early_build['variant'] = 'adopt'   # a framebuffer build record never goes into an OpenCore kit
        self.f.save()
        self.refused('DK-BUILD')
        self.f.early_build['variant'] = 'early'
        self.f.save()
        self.f.report['offline_verdict'] = 'FAIL'
        self.f.save()
        self.refused('DK-VALIDATION')
        self.f.report['offline_verdict'] = 'PASS'
        self.f.save()
        info = self.f.early / 'BigSurfDisplayEarly.kext/Contents/Info.plist'
        data = plistlib.loads(info.read_bytes())
        data['IOKitPersonalities']['BigSurf Lunar Lake Display Early']['IOProbeScore'] = 1
        info.write_bytes(plistlib.dumps(data))
        self.refused('DK-BUNDLE-PLIST')

    def test_deploy_record_as_base_copies_only_kit_items(self):
        record = self.f.deploys / '20261104T000000-base'
        shutil.copy2(self.f.base / 'kit.json', record / 'kit.json')
        (record / 'esp-before.tar').write_bytes(b'x' * 100)
        self.f.base = record
        self.f.prepare()
        self.assertEqual(sorted(p.name for p in (self.f.root / 'out/kit').iterdir()), ['Kexts', 'config.plist',
                                                                                       'kit.json'])

    @unittest.skipUnless(BASE_KIT.is_dir() and prep.OCVALIDATE.is_file(), 'needs private/boot-pm-108-kit and '
                                                                           'build/oc ocvalidate')
    def test_real_base_kit_passes_ocvalidate(self):
        f = Fixture(Path(self.tmp.name) / 'real', base=BASE_KIT)
        f.config = plistlib.loads((BASE_KIT / 'config.plist').read_bytes())
        manifest = prep.prepare(f.validation, BASE_KIT, 'display-44-201', '201', f.root / 'out',
                                validator=prep.OCVALIDATE, deploys=f.deploys)
        self.assertEqual(manifest['ocvalidate']['result'], {'kit': 'passed', 'uninstall': 'passed'})
        self.assertIn('No issues found', (f.root / 'out/ocvalidate-kit.log').read_text())
        self.assertNotIn('bigsurfxe=1', manifest['boot_args']['proposed'].split())
        self.assertIn('bigsurf-ram=3', manifest['boot_args']['proposed'].split())
        self.assertFalse([t for t in manifest['boot_args']['proposed'].split() if t.startswith('bigsurf-display')])
        self.assertNotIn('-v', manifest['boot_args']['proposed'].split())
        self.assertEqual(manifest['firmware_resolution']['value'], '1024x768')

    def test_probe_variant(self):
        # #36 R2-A: the probe kit carries only the early bundle (org.bigsurf.DisplayEarly), never the
        # IOFramebuffer bundle OpenCore cannot inject.
        manifest = self.f.prepare('out-p', variant='probe', probe_level=2,
                                  boot_args='keepsyms=1 bigsurf-display=1 bigsurf-ram=3 bigsurfxe=1')
        self.assertEqual((manifest['boot_mode'], manifest['probe_level']), ('probe', 2))
        self.assertEqual((manifest['bundle'], manifest['bundle_id'], manifest['kext']),
                         ('early', 'org.bigsurf.DisplayEarly', 'BigSurfDisplayEarly-200.kext'))
        self.assertEqual(manifest['entry']['ExecutablePath'], 'Contents/MacOS/BigSurfDisplayEarly')
        self.assertEqual(manifest['added_files'], ['Kexts/BigSurfDisplayEarly-200.kext/Contents/Info.plist',
                                                   'Kexts/BigSurfDisplayEarly-200.kext/Contents/MacOS/BigSurfDisplayEarly'])
        self.assertFalse((self.f.root / 'out-p/kit/Kexts/BigSurfDisplay-200.kext').exists())
        self.assertEqual(manifest['boot_args']['proposed'], 'keepsyms=1 bigsurf-display-probe=2 '
                         'bigsurf-ggtt-start=0x1000000 bigsurf-ggtt-bytes=0x1000000')
        self.assertIn('bigsurf-display=*', manifest['boot_args']['forbidden'])
        st.verify_kit(self.f.root / 'out-p')
        # A framebuffer build record or a foreign early binary is refused.
        self.refused('DK-BUILD', variant='probe', build=self.f.candidate)
        self.f.report['early_candidate_binary_sha256'] = sha(b'other')
        self.f.save()
        self.refused('DK-VALIDATION', variant='probe')
        with self.assertRaises(prep.KitError):
            self.f.prepare('out-x', variant='native')

    def test_ram_early_variant(self):
        # #36 R2-B: the ram kit carries only the early bundle and arms bigsurf-ram=3 without bigsurf-display=1.
        manifest = self.f.prepare(variant='ram-early')
        self.assertEqual((manifest['variant'], manifest['boot_mode'], manifest['bundle'], manifest['kext']),
                         ('ram-early', 'ram-early', 'early', 'BigSurfDisplayEarly-200.kext'))
        self.assertEqual(manifest['boot_args']['proposed'], 'keepsyms=1 tlbto_us=0 bigsurfwifi=1 bigsurf-ram=3 '
                         'bigsurf-ggtt-start=0x1000000 bigsurf-ggtt-bytes=0x1000000')
        self.assertIn('bigsurf-display=*', manifest['boot_args']['forbidden'])
        meta = json.loads((self.f.root / 'out/kit/kit.json').read_text())
        self.assertIn('redirected', ' '.join(meta['expect']))
        st.verify_kit(self.f.root / 'out')

    def test_probe_without_xe(self):
        # The installed base carries BigSurfXe (Lane D's kit): a probe kit refuses it unless --without-xe,
        # which drops exactly that entry (and its bundle) from the kit while the uninstall kit restores the
        # installed config byte for byte and stage-display.py install still sees the installed base.
        xe = {'BundlePath': 'BigSurfXe-135.kext', 'Enabled': True, 'Comment': 'inert without bigsurfxe=1'}
        self.f.config['Kernel']['Add'].append(xe)
        (self.f.base / 'config.plist').write_bytes(plistlib.dumps(self.f.config))
        (self.f.base / 'Kexts/BigSurfXe-135.kext/Contents').mkdir(parents=True)
        (self.f.base / 'Kexts/BigSurfXe-135.kext/Contents/Info.plist').write_bytes(
            plistlib.dumps({'CFBundleIdentifier': 'org.bigsurf.Xe'}))
        self.f.record(self.f.base / 'config.plist', '20261105T164308-xe-d2-135')
        self.refused('DK-NO-XE', variant='probe')
        self.refused('DK-NO-XE', variant='ram-early')
        manifest = self.f.prepare(variant='probe', without_xe=True)
        out = self.f.root / 'out'
        config = plistlib.loads((out / 'kit/config.plist').read_bytes())
        self.assertEqual([e['BundlePath'] for e in config['Kernel']['Add']],
                         ['Other-001.kext', 'BigSurfDisplayEarly-200.kext'])
        self.assertFalse((out / 'kit/Kexts/BigSurfXe-135.kext').exists())
        self.assertEqual((out / 'uninstall-kit/config.plist').read_bytes(), (self.f.base / 'config.plist').read_bytes())
        self.assertEqual(manifest['base_config_sha256'], prep.sha256((self.f.base / 'config.plist').read_bytes()))
        self.assertEqual(manifest['removed_files'], ['Kexts/BigSurfXe-135.kext/Contents/Info.plist'])
        self.assertEqual(manifest['without_xe']['removed_entries'], [xe])
        st.verify_kit(out)

    def test_without_xe_needs_an_entry(self):
        with self.assertRaises(prep.KitError) as caught:
            self.f.prepare(without_xe=True)
        self.assertIn('no BigSurfXe', str(caught.exception))

    def test_cli(self):
        with contextlib.redirect_stdout(io.StringIO()) as out:
            prep.main(['--validation', str(self.f.validation), '--base-kit', str(self.f.base), '--name', 'k',
                       '--serial', '202', '--output', str(self.f.root / 'cli'), '--ocvalidate', str(self.f.validator),
                       '--deploys', str(self.f.deploys), '--variant', 'ram-early'])
        printed = json.loads(out.getvalue())
        self.assertTrue(printed['boot_args_command'].startswith("python3 -I tools/surface.py boot-args '"))
        self.assertEqual(printed['install'], f'python3 -I tools/stage-display.py install {self.f.root / "cli"}')


class BootArgsTests(unittest.TestCase):
    def test_plan(self):
        plan = st.boot_args_plan('keepsyms=1 debug=0x100 -v tlbto_us=0 bigsurfwifi=1 bigsurfxe=1 msgbuf=4194304')
        self.assertEqual(plan['proposed'], 'keepsyms=1 debug=0x100 tlbto_us=0 bigsurfwifi=1 msgbuf=4194304 '
                                           'bigsurf-ram=3 ' + ' '.join(WINDOW))
        self.assertEqual((plan['added'], plan['removed']), (['bigsurf-ram=3'] + WINDOW, ['-v', 'bigsurfxe=1']))
        self.assertEqual(plan['mode'], 'ram-early')
        self.assertEqual(plan['command'], "python3 -I tools/surface.py boot-args "
                                          "'keepsyms=1 debug=0x100 tlbto_us=0 bigsurfwifi=1 msgbuf=4194304 "
                                          "bigsurf-ram=3 " + ' '.join(WINDOW) + "'")
        plan = st.boot_args_plan('keepsyms=1 bigsurf-display=1 bigsurf-display=2 bigsurf-ram=1 bigsurf-ggtt-start=0x1 '
                                 'bigsurf-gpu-test=2 bigsurfxe=0')
        self.assertEqual(plan['proposed'], 'keepsyms=1 bigsurf-ram=3 ' + ' '.join(WINDOW))
        self.assertFalse(st.boot_args_plan(plan['proposed'])['changed'])
        disarm = st.boot_args_plan('keepsyms=1 -v bigsurf-ram=3 ' + ' '.join(WINDOW), arm=False)
        self.assertEqual((disarm['proposed'], disarm['removed']), ('keepsyms=1 -v', ['bigsurf-ram=3'] + WINDOW))
        self.assertEqual(st.boot_args_plan('')['proposed'], 'bigsurf-ram=3 ' + ' '.join(WINDOW))

    def test_never_proposes_display_arm(self):
        for mode in st.ALL_MODES:
            tlbto = 'keep' if mode in st.XE_MODES else None
            self.assertNotIn('bigsurf-display=1', st.boot_args_plan('bigsurf-display=1', mode=mode,
                                                                    tlbto=tlbto)['proposed'].split())

    def test_never_proposes_xe(self):
        for current in ('bigsurfxe=1', 'bigsurfxe=1 bigsurfxe=1', 'a bigsurfxe=1 b', 'bigsurfxe=1 bigsurf-display=1',
                        '-v bigsurfxe=1 bigsurf-ram=3 -v'):
            for mode in st.MODES:
                with self.subTest(current=current, mode=mode):
                    proposed = st.boot_args_plan(current, mode=mode)['proposed'].split()
                    self.assertNotIn('bigsurfxe=1', proposed)
                    self.assertNotIn('-v', proposed)

    def test_ram_early_and_probe_modes(self):
        window = WINDOW
        plan = st.boot_args_plan('keepsyms=1 -v bigsurfxe=1 bigsurf-ggtt-start=0x2000 bigsurf-display-probe=1 '
                                 'bigsurf-gpu-test=2 msgbuf=4194304', mode='ram-early')
        self.assertEqual(plan['proposed'].split(), ['keepsyms=1', 'msgbuf=4194304', 'bigsurf-ram=3'] + window)
        self.assertEqual(plan['removed'], ['-v', 'bigsurfxe=1', 'bigsurf-ggtt-start=0x2000', 'bigsurf-display-probe=1',
                                           'bigsurf-gpu-test=2'])
        self.assertFalse(st.boot_args_plan(plan['proposed'], mode='ram-early')['changed'])   # stable once applied
        probe = st.boot_args_plan(plan['proposed'], mode='probe', probe_level=2)
        self.assertEqual(probe['proposed'].split(), ['keepsyms=1', 'msgbuf=4194304'] + window +
                         ['bigsurf-display-probe=2'])   # the window is kept in place, IONDRV keeps the display
        self.assertEqual(probe['removed'], ['bigsurf-ram=3'])
        back = st.boot_args_plan(probe['proposed'], mode='ram-early')
        self.assertEqual(back['proposed'].split(), ['keepsyms=1', 'msgbuf=4194304'] + window + ['bigsurf-ram=3'])
        disarm = st.boot_args_plan('keepsyms=1 -v ' + plan['proposed'], arm=False)
        self.assertEqual(disarm['proposed'], 'keepsyms=1 -v msgbuf=4194304')
        self.assertEqual(st.boot_args_plan('', mode='ram-early',
                                           window=st.ggtt_window('0x2000000', 0x301000))['proposed'],
                         'bigsurf-ram=3 bigsurf-ggtt-start=0x2000000 bigsurf-ggtt-bytes=0x301000')
        for start, size in ((0x1000001, 0x1000), (0x1000000, 0), (0x1000000, 0x10001000), (0x0, 0x1000),
                            (0xfee00000, 0x1000), ('x', 1)):
            with self.subTest(start=start, size=size), self.assertRaises(st.StageError):
                st.ggtt_window(start, size)
        for bad in (dict(mode='native'), dict(mode='probe', probe_level=3)):
            with self.subTest(bad=bad), self.assertRaises(st.StageError):
                st.boot_args_plan('', **bad)

    def test_ram_early_mode(self):
        plan = st.boot_args_plan('keepsyms=1 -v bigsurfxe=1 bigsurf-display=1 bigsurf-display-probe=1', mode='ram-early')
        self.assertEqual(plan['proposed'].split(), ['keepsyms=1', 'bigsurf-ram=3', 'bigsurf-ggtt-start=0x1000000',
                                                    'bigsurf-ggtt-bytes=0x1000000'])
        self.assertEqual(plan['removed'], ['-v', 'bigsurfxe=1', 'bigsurf-display=1', 'bigsurf-display-probe=1'])

    def test_live_value_modes(self):
        t = FakeTransport({XE['BOOT_ARGS_COMMAND']: (0, b'keepsyms=1 bigsurf-display=1\n\x01\n')})
        out = st.boot_args(t, mode='probe', probe_level=1)
        self.assertEqual(out['proposed'], 'keepsyms=1 bigsurf-display-probe=1 bigsurf-ggtt-start=0x1000000 '
                                          'bigsurf-ggtt-bytes=0x1000000')
        self.assertEqual([c for c, _, _ in t.calls], [XE['BOOT_ARGS_COMMAND']])
        with contextlib.redirect_stderr(io.StringIO()) as err:
            self.assertEqual(st.kit_main(['boot-args', '--mode', 'ram-early', '--ggtt-bytes', '0x123']), 2)
        self.assertIn('GGTT window', err.getvalue())   # refused before any ssh

    def test_live_value(self):
        t = FakeTransport({XE['BOOT_ARGS_COMMAND']: (0, b'keepsyms=1 bigsurfxe=1\n\x01\nboot-args\tkeepsyms=1 '
                                                        b'tlbto_us=0 bigsurfxe=1\n')})
        out = st.boot_args(t, mode='ram-early')
        self.assertEqual(out['proposed'], 'keepsyms=1 tlbto_us=0 bigsurf-ram=3 ' + ' '.join(WINDOW))   # NVRAM
        self.assertIn('Not applied', out['note'])
        self.assertEqual([c for c, _, _ in t.calls], [XE['BOOT_ARGS_COMMAND']])   # read only
        t = FakeTransport({XE['BOOT_ARGS_COMMAND']: (0, b'keepsyms=1 bigsurf-ram=3\n\x01\n')})
        self.assertEqual(st.boot_args(t, disarm=True)['proposed'], 'keepsyms=1')

    def test_cli_dispatch_keeps_freeze(self):
        seen = []
        original = st.kit_main
        st.kit_main = lambda argv: seen.append(argv) or 0
        try:
            self.assertEqual(st.main(['--host', 'x', 'boot-args', '--disarm']), 0)
        finally:
            st.kit_main = original
        self.assertEqual(seen, [['--host', 'x', 'boot-args', '--disarm']])
        with contextlib.redirect_stderr(io.StringIO()), self.assertRaises(SystemExit):
            st.main(['--validation', 'v'])   # the original freeze CLI still parses (and needs its arguments)


class FakeTransport:
    def __init__(self, answers=None, host='me@surface'):
        self.host, self.sudo_password = host, 'pw'
        self.answers = answers or {}
        self.calls = []

    def run(self, command, data=None, timeout=300, secret=False):
        self.calls.append((command, data, secret))
        code, out = self.answers.get(command, (0, b''))
        return XE['Result'](code, out, b'')


class StageKitTests(unittest.TestCase):
    def setUp(self):
        self.tmp = tempfile.TemporaryDirectory()
        self.f = Fixture(Path(self.tmp.name))
        self.f.prepare()
        self.kit = self.f.root / 'out'
        self.manifest = json.loads((self.kit / 'manifest.json').read_text())
        self.access = self.f.root / 'access.json'
        self.access.write_text(json.dumps({'user': 'me', 'host': 'surface', 'sudo_password': 'pw'}))
        self.runs = []

    def tearDown(self):
        self.tmp.cleanup()

    def esp(self, config):
        return FakeTransport({f'cat {XE["MOUNT"]}/EFI/OC/config.plist': (0, config)})

    def runner(self, argv):
        self.runs.append(argv)
        return XE['Result'](0)

    def test_install_from_base(self):
        t = self.esp((self.f.base / 'config.plist').read_bytes())
        record = st.install(self.kit, t, runner=self.runner, access_path=self.access)
        self.assertTrue(record['performed'])
        self.assertEqual(self.runs[0][1:3], ['-I', str(ROOT / 'tools/surface.py')])
        self.assertEqual(self.runs[0][-2:], ['install', str(self.kit.resolve() / 'kit')])
        self.assertEqual([c for c, _, _ in t.calls], [f'sudo -n {XE["HELPER"]} mount-ro',
                                                      f'cat {XE["MOUNT"]}/EFI/OC/config.plist',
                                                      f'sudo -n {XE["HELPER"]} unmount'])

    def test_install_refuses_foreign_esp_config(self):
        with self.assertRaisesRegex(st.StageError, 'neither the kit base'):
            st.install(self.kit, self.esp(b'lane-d-kit'), runner=self.runner, access_path=self.access)
        self.assertEqual(self.runs, [])
        st.install(self.kit, self.esp(b'lane-d-kit'), runner=self.runner, access_path=self.access, force_base=True)
        self.assertEqual(len(self.runs), 1)

    def test_install_is_idempotent_and_uninstall(self):
        staged = (self.kit / 'kit/config.plist').read_bytes()
        self.assertFalse(st.install(self.kit, self.esp(staged), runner=self.runner,
                                    access_path=self.access)['performed'])
        with self.assertRaisesRegex(st.StageError, 'nothing of ours'):
            st.uninstall(self.kit, self.esp(b'other'), runner=self.runner, access_path=self.access)
        st.uninstall(self.kit, self.esp(staged), runner=self.runner, access_path=self.access, reboot=True)
        self.assertEqual(self.runs[0][-3:], ['install', str(self.kit.resolve() / 'uninstall-kit'), '--reboot'])

    def test_tamper_host_and_foreign_manifest(self):
        with self.assertRaisesRegex(st.StageError, 'differs'):
            st.install(self.kit, FakeTransport(host='me@elsewhere'), runner=self.runner, access_path=self.access)
        (self.kit / 'kit/config.plist').write_bytes(b'edited')
        with self.assertRaisesRegex(st.StageError, 'differs from its manifest'):
            st.verify_kit(self.kit)
        self.manifest['tool'] = 'tools/prepare-xe-kit.py'
        (self.kit / 'manifest.json').write_text(json.dumps(self.manifest))
        with self.assertRaisesRegex(st.StageError, 'not a tools/prepare-display-kit.py'):
            st.verify_kit(self.kit)


# ---------------------------------------------------------------------------
# test-display-remote.py against a fake Surface

def ioreg(entries):
    return plistlib.dumps(entries)


def dm(width, height, flags=0x7, depth=0, refresh=0):
    return struct.pack('<IIIiIHH3I', width, height, refresh, depth, flags, 0, 0, 0, 0, 0)


PANEL_TIMING = [715201000, 2880, 2980, 2888, 2920, 1920, 2000, 1986, 1994, 1]
PANEL_REFRESH = (PANEL_TIMING[0] << 16) // (PANEL_TIMING[2] * PANEL_TIMING[6])


def framebuffer(width=1024, height=768, **changes):
    """A post-removal BigSurfFramebuffer on DisplayEarly's RAM block, with known inherited panel timing."""
    entry = {'IOObjectClass': 'BigSurfIntelFramebuffer', 'IOClass': 'BigSurfIntelFramebuffer',
             'BigSurfDisplayCapability': 'adopted-early-ram',
             'BigSurfFramebufferAperture': 0x123400000, 'BigSurfFramebufferApertureBytes': 0x301000,
             'BigSurfFramebufferRangeIndex': 3, 'IOFBMemorySize': 0x301000,
             'IOFBConfig': {'IOFBModes': [{'ID': 1, 'DM': dm(width, height, refresh=PANEL_REFRESH), 'DF': 1}]},
             'IORegistryEntryChildren': [
                 {'IOObjectClass': 'IODisplayConnect', 'IORegistryEntryChildren': [{'IOObjectClass': 'AppleDisplay'}]},
                 {'IOObjectClass': 'IOFramebufferUserClient', 'IOUserClientCreator': 'pid 191, WindowServer'}]}
    entry.update(changes)
    return {k: v for k, v in entry.items() if v is not None}


def gfx0(child='IONDRVFramebuffer', **props):
    entry = {'IOObjectClass': 'IOPCIDevice', 'IORegistryEntryName': 'GFX0',
             'vendor-id': bytes.fromhex('86800000'), 'device-id': bytes.fromhex('a0640000'),
             'subsystem-vendor-id': bytes.fromhex('14140000'), 'subsystem-id': bytes.fromhex('93000000'),
             'IORegistryEntryChildren': [{'IOObjectClass': child}, {'IOObjectClass': 'BigSurfDisplayEarly'}]}
    entry.update(props)
    return {k: v for k, v in entry.items() if v is not None}


H1_INHERITED = ('ddi2=0x8 vrr=0xa4000036 ps=0x80000200 win-pos=0x0 win-size=0xb400780 pipesrc=0x3ff02ff '
                'htotal=0xbb70b3f vtotal=0x7b6077f plane-size=0x2ff03ff stride=0x40')
# #46 model: the 2880x1920 GOP mode, scaler off (PS_1A_CTRL 0x200), stride 11520 = 180 x 64.
NATIVE_INHERITED = ('ddi2=0x8 vrr=0xa4000036 ps=0x200 win-pos=0x0 win-size=0xb400780 pipesrc=0xb3f077f '
                    'htotal=0xbb70b3f vtotal=0x7b6077f plane-size=0x77f0b3f stride=0xb4')


def early_entry(**props):
    """#36 R2-B: BigSurfDisplayEarly redirected (H4/H5 values)."""
    names = rd.EARLY_PROPERTIES
    values = {'IOObjectClass': rd.EARLY_CLASS, rd.RAM_STATE: 'redirected', rd.RAM_RESULT: 0,
              names['failed_step']: 'none', rd.RAM_INHERITED_PTE: 0, names['bytes']: 0x301000,
              rd.PENDING_PROPERTIES['writes']: 769, rd.PENDING_PROPERTIES['barriers']: 12,
              rd.PENDING_PROPERTIES['underrun']: 0, rd.PENDING_PROPERTIES['pat_writes']: 2,
              names['ndrv_range']: 3, names['device_index']: 3, 'BigSurfRamScanoutPhysical': 0x123400000,
              'BigSurfRamScanoutStep': 'done', rd.PANEL_TIMING: PANEL_TIMING,
              # H1 inherited state: a 1024x768 source on the 2880x1920 transcoder.
              rd.RAM_INHERITED: H1_INHERITED}
    values.update(props)
    return {k: v for k, v in values.items() if v is not None}


PROFILER = json.dumps({'SPDisplaysDataType': [{'_name': 'spdisplays_display', 'spdisplays_device-id': '0x64a0',
                                               'spdisplays_ndrvs': [{'_name': 'Color LCD',
                                                                     '_spdisplays_pixels': '1024 x 768'}]}]})
CPU = 'pid 191\n1000\n0:01.00\n' + '0.5\n' * 6 + '0:01.05\n1005\n'
BASE_BOOT = 'keepsyms=1 debug=0x100 -lilubetaall -vsmcbeta tlbto_us=0 bigsurfwifi=1 msgbuf=4194304'
BOOT = BASE_BOOT + ' bigsurf-ram=3 bigsurf-ggtt-start=0x1000000 bigsurf-ggtt-bytes=0x1000000'   # ram-early (H5)
REDIRECT_LOG = json.dumps({'eventMessage': 'BigSurfDisplay early redirect state=redirected at=none result=0 undo=0 '
                                           'ram=0x123400000'}) + '\n'
IONDRV = ioreg([{'IOObjectClass': 'IONDRVFramebuffer'}])
DEFAULTS = {
    'lease': json.dumps({'holder': 'C', 'since': 'x'}),
    'clock': '{ sec = 1000, usec = 0 } Wed Nov  4 10:00:00 2026\n1400\n',
    'pmset': ' displaysleep         0\n sleep                0\n',
    'display-assertion': '1\n',
    'bigsurf-framebuffer': b'',
    'probe-service': b'',
    'early-service': ioreg([early_entry()]),
    'iondrv': IONDRV,
    'framebuffers': IONDRV,
    'gfx0': ioreg([gfx0()]),
    'ioreg-summary': '+-o IONDRVFramebuffer\n',
    'system-profiler': PROFILER,
    'windowserver-defaults': 'unset\n',
    'windowserver-pid': '191\n',
    'windowserver-cpu': CPU,
    'log-show': REDIRECT_LOG,
    'echo': 'bigsurf-display-alive\n',
    'panics': '',
    'boot-args': f'{BOOT}\n\x01\nboot-args\t{BOOT}\n',
    'xe-service': b'',
    'processes': 'ps -axww -o args=\n/usr/sbin/sshd -i\n/System/Library/CoreServices/WindowServer -daemon\n',
    'aux-loaded': 'No variant specified, falling back to release\n',
    'aux-unloaded': 'No variant specified, falling back to release\n',
}
EARLY_ROWS = {'RUN-PRECHECKS', 'EARLY-SERVICE', 'EARLY-REDIRECT', 'RAM-INHERITED-PTE', 'RAM-GGTT-WRITES',
              'RAM-UNDERRUN', 'RAM-PAT-WRITES', 'EARLY-NDRV-RANGE', 'EARLY-IONDRV-OWNER', 'LOG-NO-REFUSAL',
              'RAM-LOG-REDIRECT', 'EARLY-FINDINGS', 'LIVENESS-WINDOWSERVER', 'LIVENESS-EARLY', 'LIVENESS-SSH',
              'EARLY-MAP-BYTES', 'EARLY-PLANE-SIZE', 'EARLY-PIPESRC'}   # the last three: with an expected mode (#46)


class FakeSurface:
    """ssh stand-in: answers rd.QUERIES and stage-xe's boot-args read; any other command fails the test."""

    def __init__(self, test, **overrides):
        self.test = test
        self.host = 'owner@surface.example'
        self.answers = dict(DEFAULTS, **overrides)
        self.names = {command: name for name, command in rd.QUERIES.items()}
        self.commands = []

    def run(self, command, data=None, timeout=300, secret=False):
        self.commands.append(command)
        self.test.assertIsNone(data)
        self.test.assertFalse(secret)
        if command == XE['BOOT_ARGS_COMMAND']:
            name = 'boot-args'
        else:
            name = self.names.get(command)
            self.test.assertIsNotNone(name, f'unexpected remote command {command!r}')
        value = self.answers[name]
        return XE['Result'](0, value if isinstance(value, bytes) else value.encode(), b'')


class RemoteTests(unittest.TestCase):
    def setUp(self):
        self.tmp = tempfile.TemporaryDirectory()
        self.root = Path(self.tmp.name)

    def tearDown(self):
        self.tmp.cleanup()

    def run_remote(self, name='run', collect=False, force=False, expect='1024x768', kit=None, mode='ram-early',
                   extra=None, **overrides):
        fake = FakeSurface(self, **overrides)
        args = argparse.Namespace(output=self.root / name, host=None, access=None, lease_holder='C', kit=kit,
                                  expect_mode=expect, collect=collect, force_precheck=force, mode=mode,
                                  **(extra or {}))
        with contextlib.redirect_stdout(io.StringIO()):
            code, summary = rd.remote(args, transport=fake, tool=XE)
        rows = {r['check']: r['status'] for r in summary['acceptance']}
        return code, summary, rows, fake, args.output

    def assert_read_only(self, fake, allow=()):
        for command in fake.commands:
            for banned in ('sudo', 'sysctl -w', 'nvram boot-args=', 'surface.py', 'bigsurf-esp', 'kmutil', 'kextload',
                           'reboot', 'shutdown', 'defaults write', 'rm '):
                if banned not in allow:
                    self.assertNotIn(banned, command)

    def test_all_prechecks_pass(self):
        code, summary, rows, fake, out = self.run_remote()
        self.assertEqual(code, 0, rows)
        self.assertTrue(summary['passed'])
        self.assertTrue(summary['run_conditions_met'])
        self.assertEqual(set(rows), EARLY_ROWS)
        self.assertEqual({k: v for k, v in rows.items() if v != 'info'}, {k: 'pass' for k in rows if k != 'EARLY-FINDINGS'})
        for path in ('commands.jsonl', 'prechecks.json', 'report.json', 'summary.json', 'summary.txt',
                     'liveness.json', 'log-show.ndjson', 'capture/bigsurf-framebuffer.plist', 'capture/iondrv.plist',
                     'capture/early-service.plist', 'capture/system-profiler.json', 'capture/ioreg-summary.txt',
                     'after/early-service.plist'):
            self.assertTrue((out / path).is_file(), path)
        report = json.loads((out / 'report.json').read_text())
        self.assertEqual(set(report['evidence_sha256']) - {'report.json', 'summary.json', 'summary.txt'},
                         {str(p.relative_to(out)) for p in out.rglob('*') if p.is_file()}
                         - {'report.json', 'summary.json', 'summary.txt'})
        for row in summary['acceptance']:   # the verdict-table shape of test-gpu-xe.py
            self.assertEqual(set(row), {'check', 'status', 'step', 'reason'})
        self.assertIn(rd.QUERIES['log-show'], fake.commands)
        self.assertIn('eventMessage CONTAINS "BigSurfFramebuffer"', rd.QUERIES['log-show'])
        self.assert_read_only(fake)
        self.assertIn('Verdicts:', (out / 'summary.txt').read_text())

    def test_xe_armed_refuses_even_forced(self):
        armed = BOOT + ' bigsurfxe=1'
        for force in (False, True):
            with self.subTest(force=force):
                code, summary, rows, fake, out = self.run_remote(f'xe-{force}', force=force,
                                                                 **{'boot-args': f'{armed}\n\x01\n'})
                self.assertEqual(code, 3)
                self.assertTrue(summary['refused_by_prechecks'])
                failed = [c['check'] for c in json.loads((out / 'prechecks.json').read_text()) if not c['pass']]
                self.assertEqual(failed, ['RUN-BOOTARGS-NO-XE'])
                self.assertNotIn(rd.QUERIES['system-profiler'], fake.commands)   # nothing captured
                self.assertFalse((out / 'capture').exists())

    def test_lease_held_by_d_refuses(self):
        code, summary, rows, fake, out = self.run_remote(lease=json.dumps({'holder': 'D'}), force=True)
        self.assertEqual(code, 3)
        self.assertEqual(rows['RUN-PRECHECKS'], 'fail')
        self.assertIn('not overridable: RUN-LEASE', summary['acceptance'][0]['reason'])

    def test_run_conditions(self):
        code, _, rows, _, out = self.run_remote(clock='{ sec = 1000, usec = 0 }\n1100\n',
                                                **{'boot-args': 'keepsyms=1 -v\n\x01\n'})
        self.assertEqual(code, 3)
        failed = sorted(c['check'] for c in json.loads((out / 'prechecks.json').read_text()) if not c['pass'])
        self.assertEqual(failed, ['RUN-BOOTARGS-DISPLAY', 'RUN-BOOTARGS-NO-V', 'RUN-UPTIME'])
        code, summary, rows, _, _ = self.run_remote('forced', force=True, clock='{ sec = 1000, usec = 0 }\n1100\n')
        self.assertEqual((code, rows['RUN-PRECHECKS'], summary['forced_prechecks']), (0, 'forced', ['RUN-UPTIME']))
        busy = 'pid 191\n1000\n0:01.00\n' + '95.0\n' * 6 + '0:05.80\n1005\n'
        code, _, rows, _, _ = self.run_remote('busy', **{'windowserver-cpu': busy})
        self.assertEqual(code, 3)

    def test_collect_after_hang(self):
        code, summary, rows, fake, out = self.run_remote(collect=True, lease=json.dumps({'holder': 'D'}),
                                                         clock='{ sec = 1000, usec = 0 }\n1010\n')
        self.assertEqual(code, 0)   # no prechecks in collect; the registry verdicts still apply
        self.assertTrue(summary['collect'])
        self.assertNotIn('RUN-PRECHECKS', rows)
        live = json.loads((out / 'liveness.json').read_text())
        self.assertIn('bigsurf-ram=3', live['boot_args']['running'])
        self.assertIn('panics', live)
        self.assert_read_only(fake)

    def test_output_must_not_exist_and_transport_is_read_only(self):
        (self.root / 'exists').mkdir()
        with self.assertRaises(SystemExit):
            self.run_remote('exists')
        logged = rd.LoggedTransport(FakeSurface(self), self.root / 'c.jsonl')
        with self.assertRaises(RuntimeError):
            logged.run('anything', data=b'pw\n', secret=True)

    def early_surface(self, **props):
        # #36 R2-B: BigSurfDisplayEarly redirected; IONDRV is the framebuffer on the appended range.
        return {'early-service': ioreg([early_entry(**props)]), 'bigsurf-framebuffer': b'', 'iondrv': IONDRV,
                'framebuffers': IONDRV, 'gfx0': ioreg([gfx0()]), 'boot-args': f'{BOOT}\n\x01\n',
                'log-show': REDIRECT_LOG}

    def test_ram_early_mode(self):
        code, summary, rows, fake, _ = self.run_remote('early', mode='ram-early', **self.early_surface())
        self.assertEqual(code, 0, rows)
        self.assertEqual(set(rows), EARLY_ROWS)
        self.assertIn(rd.QUERIES['early-service'], fake.commands)
        self.assert_read_only(fake)
        cases = {'rolled-back': ({rd.RAM_STATE: 'rolled-back', rd.EARLY_PROPERTIES['failed_step']: 'verify'},
                                 'EARLY-REDIRECT'),
                 'range': ({rd.EARLY_PROPERTIES['ndrv_range']: 1}, 'EARLY-NDRV-RANGE'),
                 'writes': ({rd.PENDING_PROPERTIES['writes']: 768}, 'RAM-GGTT-WRITES'),
                 'barriers': ({rd.PENDING_PROPERTIES['barriers']: 3}, 'RAM-GGTT-WRITES'),
                 'underrun': ({rd.PENDING_PROPERTIES['underrun']: 2}, 'RAM-UNDERRUN'),
                 'pat': ({rd.PENDING_PROPERTIES['pat_writes']: 3}, 'RAM-PAT-WRITES'),
                 'pte': ({rd.RAM_INHERITED_PTE: 5}, 'RAM-INHERITED-PTE')}
        for name, (props, check) in cases.items():
            with self.subTest(case=name):
                code, _, rows, _, _ = self.run_remote(name, mode='ram-early', **self.early_surface(**props))
                self.assertEqual((code, rows[check]), (1, 'fail'))
        # the K3-K5 counters absent: not-run, never a pass
        code, _, rows, _, _ = self.run_remote('pending', mode='ram-early', **self.early_surface(
            **{name: None for name in rd.PENDING_PROPERTIES.values()}))
        self.assertEqual(code, 1)
        self.assertEqual((rows['RAM-GGTT-WRITES'], rows['RAM-UNDERRUN'], rows['RAM-PAT-WRITES']),
                         ('not-run', 'not-run', 'not-run'))
        surface = self.early_surface()
        surface['log-show'] = ''
        _, _, rows, _, _ = self.run_remote('nolog', mode='ram-early', **surface)
        self.assertEqual(rows['RAM-LOG-REDIRECT'], 'fail')
        # Prechecks: any bigsurf-display value conflicts (2 belongs to the #44 adopt modes); the window is required.
        for token in ('bigsurf-display=1', 'bigsurf-display=2'):
            with self.subTest(token=token):
                code, _, rows, _, out = self.run_remote(f'armed-{token[-1]}', mode='ram-early', **dict(
                    self.early_surface(), **{'boot-args': f'{BOOT} {token}\n\x01\n'}))
                failed = [c['check'] for c in json.loads((out / 'prechecks.json').read_text()) if not c['pass']]
                self.assertEqual((code, failed), (3, ['RUN-BOOTARGS-NO-CONFLICT']))
        self.assertEqual(rd.boot_args_view(['bigsurf-ram=3'], 'ram-early')[0],
                         ['bigsurf-ggtt-start=...', 'bigsurf-ggtt-bytes=...'])

    def probe_surface(self, level=1, **props):
        boot = BASE_BOOT + f' bigsurf-display-probe={level} bigsurf-ggtt-start=0x1000000 bigsurf-ggtt-bytes=0x1000000'
        names = rd.PROBE_PROPERTIES
        values = {'IOObjectClass': rd.PROBE_CLASS, names['level']: level, names['state']: 'completed',
                  names['result']: 0, 'BigSurfProbePlane': 'matched', 'BigSurfProbeDma': 'identity-qualified'}
        if level == 2:
            values.update({names['exercise']: 'completed', names['exercise_result']: 0})
        values.update(props)
        return {'probe-service': ioreg([values]), 'early-service': b'', 'bigsurf-framebuffer': b'', 'iondrv': IONDRV,
                'framebuffers': IONDRV, 'gfx0': ioreg([gfx0()]), 'boot-args': f'{boot}\n\x01\n', 'log-show': ''}

    def test_probe_mode(self):
        for level in (1, 2):
            with self.subTest(level=level):
                code, summary, rows, fake, _ = self.run_remote(f'probe-{level}', mode='probe',
                                                               **self.probe_surface(level))
                self.assertEqual(code, 0, rows)
                want = {'RUN-PRECHECKS', 'PROBE-SERVICE', 'PROBE-BASELINE-OWNER', 'PROBE-RESULT', 'PROBE-FINDINGS',
                        'LOG-NO-REFUSAL', 'LIVENESS-WINDOWSERVER', 'LIVENESS-PROBE', 'LIVENESS-SSH'}
                self.assertEqual(set(rows), want | ({'PROBE-EXERCISE'} if level == 2 else set()))
                self.assertEqual(rows['PROBE-FINDINGS'], 'info')
                findings = [r for r in summary['acceptance'] if r['check'] == 'PROBE-FINDINGS'][0]['reason']
                self.assertIn('identity-qualified', findings)
                self.assertIn(rd.QUERIES['probe-service'], fake.commands)
                self.assert_read_only(fake)
        cases = {'level': (dict(props={rd.PROBE_PROPERTIES['level']: 1}, level=2), 'PROBE-SERVICE'),
                 'refused': (dict(props={rd.PROBE_PROPERTIES['state']: 'refused-plane'}), 'PROBE-RESULT'),
                 'exercise': (dict(props={rd.PROBE_PROPERTIES['exercise']: 'failed-retained'}, level=2),
                              'PROBE-EXERCISE')}
        for name, (spec, check) in cases.items():
            with self.subTest(case=name):
                code, _, rows, _, _ = self.run_remote(name, mode='probe',
                                                      **self.probe_surface(spec.get('level', 1), **spec['props']))
                self.assertEqual((code, rows[check]), (1, 'fail'))
        took = dict(self.probe_surface(), **{'bigsurf-framebuffer': ioreg([framebuffer()]),
                                             'framebuffers': ioreg([{'IOObjectClass': 'BigSurfIntelFramebuffer'}]),
                                             'iondrv': b''})
        code, _, rows, _, _ = self.run_remote('took', mode='probe', **took)
        self.assertEqual((code, rows['PROBE-BASELINE-OWNER'], rows['LIVENESS-PROBE']), (1, 'fail', 'fail'))
        code, _, rows, _, out = self.run_remote('armed', mode='probe', **dict(
            self.probe_surface(), **{'boot-args': f'{BASE_BOOT} bigsurf-display=1 bigsurf-display-probe=1\n\x01\n'}))
        self.assertEqual(code, 3)
        failed = [c['check'] for c in json.loads((out / 'prechecks.json').read_text()) if not c['pass']]
        self.assertEqual(failed, ['RUN-BOOTARGS-DISPLAY', 'RUN-BOOTARGS-NO-CONFLICT'])   # no window; display=1

    def test_parsers(self):
        self.assertEqual(rd.parse_mode_info(dm(2880, 1920, 0xb))['flags'], 0xb)
        self.assertEqual(0xb & rd.MODE_FLAGS, rd.MODE_FLAGS)   # IOFBConfig's Valid|Safe|AlwaysShow passes FB-MODE
        captured = bytes.fromhex('40060000b004000000000000000000000b00000000000000000000000000000000000000')
        self.assertEqual(rd.parse_mode_info(captured), {'width': 1600, 'height': 1200, 'refresh_1616': 0,
                                                        'max_depth_index': 0, 'flags': 0xb})   # 10-30 IONDRV capture
        with self.assertRaises(rd.FormatError):
            rd.parse_mode_info(b'\0' * 8)
        self.assertEqual(rd.number(bytes.fromhex('a0640000')), 0x64a0)
        self.assertIsNone(rd.number(True))
        log = rd.parse_log_ndjson('\n'.join(json.dumps({'eventMessage': m}) for m in
                                            ('BigSurfDisplay: GPU resources retained because shutdown is incomplete (3)',
                                             'unrelated', 'BigSurfGPU stage2 prepare begin')))
        self.assertEqual((len(log['lines']), len(log['failures'])), (2, 1))
        view = rd.parse_framebuffer(framebuffer())
        self.assertEqual((view['capability'], view['memory_size'], view['modes'][0]['width']),
                         ('adopted-early-ram', 0x301000, 1024))


# ---------------------------------------------------------------------------
# #102 ram-early-xe: stage-display.py plan, prepare-display-kit.py --with-xe, test-display-remote.py rows

import subprocess

H5 = ('keepsyms=1 debug=0x100 -lilubetaall -vsmcbeta tlbto_us=0 bigsurfwifi=1 msgbuf=4194304 bigsurf-ram=3 '
      'bigsurf-ggtt-start=0x1000000 bigsurf-ggtt-bytes=0x1000000')
WINDOW = ['bigsurf-ggtt-start=0x1000000', 'bigsurf-ggtt-bytes=0x1000000']


class RamEarlyXeBootArgsTests(unittest.TestCase):
    def test_keep_and_drop(self):
        keep = st.boot_args_plan(H5 + ' -v', mode='ram-early-xe', tlbto='keep')
        self.assertEqual(keep['proposed'], H5 + ' bigsurfxe=1 bigsurf-ram-xe=1')
        self.assertEqual((keep['added'], keep['removed']), (['bigsurfxe=1', 'bigsurf-ram-xe=1'], ['-v']))
        self.assertEqual(keep['required'], ['bigsurf-ram=3'] + WINDOW + ['bigsurfxe=1', 'bigsurf-ram-xe=1'])
        self.assertEqual(keep['tlbto'], {'choice': 'keep', 'kept': ['tlbto_us=0']})
        drop = st.boot_args_plan(H5, mode='ram-early-xe', tlbto='drop')
        self.assertNotIn('tlbto_us=0', drop['proposed'].split())
        self.assertEqual(drop['removed'], ['tlbto_us=0'])
        self.assertEqual(drop['tlbto'], {'choice': 'drop', 'kept': []})
        for plan in (keep, drop):   # stable once applied
            self.assertFalse(st.boot_args_plan(plan['proposed'], mode='ram-early-xe',
                                               tlbto=plan['tlbto']['choice'])['changed'])

    def test_never_adds_tlbto_and_keeps_other_values(self):
        plan = st.boot_args_plan('keepsyms=1', mode='ram-early-xe', tlbto='keep')
        self.assertEqual(plan['proposed'].split(), ['keepsyms=1', 'bigsurf-ram=3'] + WINDOW +
                         ['bigsurfxe=1', 'bigsurf-ram-xe=1'])
        plan = st.boot_args_plan('tlbto_us=5000 bigsurfxe=0 bigsurf-ram-xe=2 bigsurf-display=1 '
                                 'bigsurf-display-probe=1 bigsurf-gpu-test=2', mode='ram-early-xe', tlbto='keep')
        self.assertEqual(plan['proposed'].split(), ['tlbto_us=5000', 'bigsurf-ram=3'] + WINDOW +
                         ['bigsurfxe=1', 'bigsurf-ram-xe=1'])
        self.assertEqual(st.boot_args_plan('tlbto_us=5000', mode='ram-early-xe', tlbto='drop')['removed'],
                         ['tlbto_us=5000'])

    def test_tlbto_is_explicit_and_only_here(self):
        for tlbto in (None, 'auto', ''):
            with self.subTest(tlbto=tlbto), self.assertRaisesRegex(st.StageError, '--tlbto keep|drop'):
                st.boot_args_plan(H5, mode='ram-early-xe', tlbto=tlbto)
        for mode in st.MODES:
            with self.subTest(mode=mode), self.assertRaisesRegex(st.StageError, 'belongs to'):
                st.boot_args_plan(H5, mode=mode, tlbto='keep')
        with self.assertRaises(st.StageError):
            st.boot_args_plan(H5, arm=False, tlbto='drop')
        # The display-only modes are unchanged: they keep tlbto_us and never propose bigsurfxe=1 (with or
        # without the contract token, which they drop as a display argument of another mode).
        for mode in st.MODES:
            with self.subTest(mode=mode):
                proposed = st.boot_args_plan(H5 + ' bigsurfxe=1 bigsurf-ram-xe=1', mode=mode)['proposed'].split()
                self.assertIn('tlbto_us=0', proposed)
                self.assertNotIn('bigsurfxe=1', proposed)
                self.assertNotIn('bigsurf-ram-xe=1', proposed)
        self.assertEqual(st.ALL_MODES, st.MODES + ('ram-early-xe', 'ram-early-fb-xe'))

    def test_disarm_and_cli(self):
        # --disarm keeps refusing while bigsurfxe=1 is there (as before): stage-xe.py boot-args --disarm first
        with self.assertRaisesRegex(st.StageError, 'bigsurfxe=1'):
            st.boot_args_plan(H5 + ' bigsurfxe=1 bigsurf-ram-xe=1', arm=False)
        disarm = st.boot_args_plan(H5 + ' bigsurf-ram-xe=1', arm=False)
        self.assertEqual(disarm['proposed'], 'keepsyms=1 debug=0x100 -lilubetaall -vsmcbeta tlbto_us=0 '
                                             'bigsurfwifi=1 msgbuf=4194304')
        for argv in (['boot-args', '--mode', 'ram-early-xe'], ['boot-args', '--mode', 'ram-early', '--tlbto', 'keep'],
                     ['boot-args', '--disarm', '--tlbto', 'drop']):
            with self.subTest(argv=argv), contextlib.redirect_stderr(io.StringIO()) as err:
                self.assertEqual(st.kit_main(argv), 2)   # refused before any ssh
                self.assertIn('tlbto', err.getvalue())
        t = FakeTransport({XE['BOOT_ARGS_COMMAND']: (0, f'{H5}\n\x01\n'.encode())})
        out = st.boot_args(t, mode='ram-early-xe', tlbto='drop')
        self.assertEqual(out['proposed'], H5.replace('tlbto_us=0 ', '') + ' bigsurfxe=1 bigsurf-ram-xe=1')
        self.assertEqual([c for c, _, _ in t.calls], [XE['BOOT_ARGS_COMMAND']])


def git_blob(rev, path):
    return subprocess.run(['git', '-C', str(ROOT), 'show', f'{rev}:{path}'], capture_output=True,
                          check=True).stdout


def contract_files(rev='HEAD'):
    """{path: sha256} of the files the contract commits changed, at `rev` (what a build of `rev` lists)."""
    out = {}
    for commit in prep.XE_CONTRACT_COMMITS:
        names = subprocess.run(['git', '-C', str(ROOT), 'diff-tree', '--no-commit-id', '--name-only', '-r', commit],
                               capture_output=True, check=True, text=True).stdout.split()
        for path in names:
            if path.startswith('kexts/BigSurfXe/glue/'):
                out[path] = sha(git_blob(rev, path))
    return out


@unittest.skipUnless((ROOT / '.git').exists(), 'needs the repository history (git)')
class RamEarlyXeKitTests(unittest.TestCase):
    """prepare-display-kit.py --variant ram-early-xe --with-xe on a synthetic prepare-xe-kit.py output."""

    def setUp(self):
        self.tmp = tempfile.TemporaryDirectory()
        self.f = Fixture(Path(self.tmp.name))
        self.xe = self.f.root / 'xe-kit'
        kit = self.xe / 'kit'
        shutil.copytree(self.f.base, kit)
        bundle = kit / 'Kexts/BigSurfXe-136.kext/Contents'
        (bundle / 'MacOS').mkdir(parents=True)
        (bundle / 'Info.plist').write_bytes(plistlib.dumps({'CFBundleIdentifier': 'org.bigsurf.BigSurfXe'}))
        (bundle / 'MacOS/BigSurfXe').write_bytes(macho() + b'Xe')
        self.entry = {'Arch': 'x86_64', 'BundlePath': 'BigSurfXe-136.kext', 'Enabled': True,
                      'Comment': 'BigSurfXe D2 (xe-d2-136); inert without bigsurfxe=1'}
        config = json.loads(json.dumps(self.f.config))
        config['Kernel']['Add'].append(self.entry)
        (kit / 'config.plist').write_bytes(plistlib.dumps(config))
        self.build_json = self.f.root / 'xe-build/build.json'
        self.build_json.parent.mkdir()
        self.build = {'pass': True, 'candidate_only': True, 'stage_profile': 'd2', 'uapi': True,
                      'input_digest': 'abc', 'input_files': dict(contract_files(), **{'kexts/BigSurfXe/x.c': '0'})}
        self.manifest = {'schema': 1, 'tool': 'tools/prepare-xe-kit.py', 'name': 'xe-d2-136', 'profile': 'd2',
                         'boot_profile': 'ram', 'entry': self.entry}
        self.save()
        self.f.base = kit

    def save(self):
        self.build_json.write_text(json.dumps(self.build))
        self.manifest.update({
            'build': {'build_json': str(self.build_json), 'build_json_sha256': sha(self.build_json.read_bytes()),
                      'binary_sha256': sha(macho() + b'Xe')},
            'staged_config_sha256': sha((self.xe / 'kit/config.plist').read_bytes())})
        (self.xe / 'manifest.json').write_text(json.dumps(self.manifest))

    def tearDown(self):
        self.tmp.cleanup()

    def prepare(self, output='out', **kw):
        args = dict(variant='ram-early-xe', with_xe=True, tlbto='keep', force_base=True)
        args.update(kw)
        return self.f.prepare(output, **args)

    def refused(self, check, **kw):
        with self.assertRaises(prep.KitError) as caught:
            self.prepare(**kw)
        self.assertIn(check, str(caught.exception))
        self.assertFalse((self.f.root / 'out').exists())
        return str(caught.exception)

    def test_combined_kit(self):
        manifest = self.prepare(boot_args=H5 + ' -v')
        out = self.f.root / 'out'
        config = plistlib.loads((out / 'kit/config.plist').read_bytes())
        self.assertEqual([e['BundlePath'] for e in config['Kernel']['Add']],
                         ['Other-001.kext', 'BigSurfXe-136.kext', 'BigSurfDisplayEarly-200.kext'])
        self.assertTrue((out / 'kit/Kexts/BigSurfXe-136.kext/Contents/MacOS/BigSurfXe').is_file())
        self.assertEqual((out / 'uninstall-kit/config.plist').read_bytes(),
                         (self.f.base / 'config.plist').read_bytes())
        self.assertEqual((manifest['variant'], manifest['boot_mode'], manifest['issue'], manifest['bundle']),
                         ('ram-early-xe', 'ram-early-xe', 102, 'early'))
        contract = [c for c in manifest['checks'] if c['check'] == 'DK-XE-CONTRACT'][0]
        self.assertTrue(contract['pass'], contract)
        self.assertNotIn('DK-NO-XE', [c['check'] for c in manifest['checks']])
        self.assertEqual([c['commit'][:7] for c in contract['details']['commits']], list(prep.XE_CONTRACT_COMMITS))
        self.assertEqual(manifest['with_xe']['kept_entries'], [self.entry])
        boot = manifest['boot_args']
        self.assertEqual(boot['proposed'], H5 + ' bigsurfxe=1 bigsurf-ram-xe=1')
        self.assertEqual(boot['tlbto'], {'choice': 'keep', 'kept': ['tlbto_us=0']})
        self.assertEqual(boot['tlbto_variants']['drop']['proposed'],
                         H5.replace('tlbto_us=0 ', '') + ' bigsurfxe=1 bigsurf-ram-xe=1')
        self.assertIn('bigsurfxe=1 without bigsurf-ram-xe=1', boot['forbidden'])
        self.assertIn('--tlbto keep|drop', boot['how'])
        meta = json.loads((out / 'kit/kit.json').read_text())
        self.assertIn('ProviderOpen=yielded', ' '.join(meta['expect']))
        st.verify_kit(out)
        installed = [c for c in manifest['checks'] if c['check'] == 'DK-BASE-INSTALLED'][0]
        self.assertTrue(installed['details']['forced'])   # the xe kit is not installed yet

    def test_working_tree_xe_sources_are_accepted(self):
        current = contract_files()
        for path in current:
            working = ROOT / path
            if working.is_file():
                current[path] = sha(working.read_bytes())
        self.build['input_files'] = current
        self.save()
        self.prepare()

    def test_stale_xe_sources_are_refused(self):
        stale = dict(self.build['input_files'])
        path = 'kexts/BigSurfXe/glue/stages/StageCore.cpp'   # changed by 6f4087a
        stale[path] = sha(git_blob('6f4087a^', path))
        self.build['input_files'] = stale
        self.save()
        message = self.refused('DK-XE-CONTRACT')
        self.assertIn('predates', message)
        self.build['input_files'] = {'kexts/BigSurfXe/x.c': '0'}   # none of the contract files listed
        self.save()
        self.assertIn('none of the files', self.refused('DK-XE-CONTRACT'))

    def test_contract_refusals(self):
        cases = {'profile': ('boot_profile', None, "want 'ram'"),
                 'tool': ('tool', 'tools/prepare-display-kit.py', 'not a tools/prepare-xe-kit.py'),
                 'binary': ('build', None, 'binary')}
        for name, (key, value, text) in cases.items():
            with self.subTest(case=name):
                saved = json.loads((self.xe / 'manifest.json').read_text())
                broken = dict(saved, **{key: value})
                if key == 'build':
                    broken['build'] = dict(saved['build'], binary_sha256='0' * 64)
                (self.xe / 'manifest.json').write_text(json.dumps(broken))
                self.assertIn(text, self.refused('DK-XE-CONTRACT'))
                (self.xe / 'manifest.json').write_text(json.dumps(saved))
        self.build['pass'] = False
        self.save()
        self.assertIn('did not pass', self.refused('DK-XE-CONTRACT'))
        self.build['pass'] = True
        self.save()
        self.build_json.write_text(json.dumps(dict(self.build, pass_=1)))   # changed after the xe kit
        self.assertIn('not the one the xe kit recorded', self.refused('DK-XE-CONTRACT'))
        self.save()
        self.prepare('ok')   # restored: passes again
        disabled = plistlib.loads((self.f.base / 'config.plist').read_bytes())
        disabled['Kernel']['Add'][-1]['Enabled'] = False
        (self.f.base / 'config.plist').write_bytes(plistlib.dumps(disabled))
        self.save()
        self.assertIn('enabled BigSurfXe entries []', self.refused('DK-XE-CONTRACT'))
        self.assertIn('no xe kit manifest', self.refused('DK-XE-CONTRACT', xe_manifest=self.f.root / 'nope.json'))

    def test_option_rules(self):
        for kw, text in ((dict(with_xe=False), '--with-xe'), (dict(tlbto=None), '--tlbto'),
                         (dict(variant='ram-early'), '--with-xe'), (dict(without_xe=True), 'exclude'),
                         (dict(variant='ram-early', with_xe=False), '--tlbto')):
            with self.subTest(kw=kw), self.assertRaisesRegex(prep.KitError, text):
                self.prepare(**kw)
        # ram-early on the same base still refuses the enabled BigSurfXe (DK-NO-XE unchanged)
        self.assertIn('DK-NO-XE', self.refused('DK-NO-XE', variant='ram-early', with_xe=False, tlbto=None))

    def test_cli(self):
        with contextlib.redirect_stdout(io.StringIO()) as out:
            prep.main(['--validation', str(self.f.validation), '--base-kit', str(self.f.base), '--name', 'k',
                       '--serial', '214', '--output', str(self.f.root / 'cli'), '--ocvalidate', str(self.f.validator),
                       '--deploys', str(self.f.deploys), '--force-base', '--variant', 'ram-early-xe', '--with-xe',
                       '--tlbto', 'drop'])
        printed = json.loads(out.getvalue())
        self.assertEqual((printed['variant'], printed['boot_mode']), ('ram-early-xe', 'ram-early-xe'))
        self.assertNotIn('tlbto_us=0', printed['boot_args_proposed'].split())


class RamEarlyXeRemoteTests(RemoteTests):
    """test-display-remote.py --mode ram-early-xe (inherits the fixtures; the inherited tests are not rerun)."""

    BOOT_XE = BOOT + ' bigsurfxe=1 bigsurf-ram-xe=1'

    def xe_surface(self, xe_state='armed-idle', boot=None, log_extra=(), **props):
        names = rd.XE_CONTRACT_PROPERTIES
        values = {names['open']: 'yielded', names['contract']: 1, names['idle']: True, names['pat_index']: 3,
                  names['window_base']: 0x1000000, names['window_bytes']: 0x1000000, names['gpu']: 0x1000000}
        values.update(props)
        surface = self.early_surface(**values)
        boot = boot or self.BOOT_XE
        log = [json.dumps({'eventMessage': m}) for m in (
            'BigSurfDisplay early redirect state=redirected at=none result=0 undo=0 ram=0x123400000',
            'BigSurfDisplay early xe contract open=yielded yield=0 pat-index=3 idle=1') + tuple(log_extra)]
        surface.update({'boot-args': f'{boot}\n\x01\n', 'log-show': '\n'.join(log) + '\n',
                        'xe-service': ioreg([{'IOObjectClass': 'BigSurfXe', 'BigSurfXeState': xe_state}])})
        return surface

    def test_ram_early_xe_mode(self):
        code, summary, rows, fake, out = self.run_remote('xe', mode='ram-early-xe', **self.xe_surface())
        self.assertEqual(code, 0, rows)
        self.assertEqual(summary['mode'], 'ram-early-xe')
        for check in ('EARLY-XE-CONTRACT', 'EARLY-XE-WINDOW', 'EARLY-XE-SERVICE', 'RAM-LOG-XE-CONTRACT',
                      'EARLY-REDIRECT', 'EARLY-IONDRV-OWNER', 'LIVENESS-EARLY'):
            self.assertEqual(rows[check], 'pass', check)
        self.assertIn(rd.QUERIES['xe-service'], fake.commands)
        prechecks = {c['check']: c for c in json.loads((out / 'prechecks.json').read_text())}
        self.assertTrue(prechecks['RUN-BOOTARGS-NO-XE']['pass'])
        self.assertEqual(prechecks['RUN-BOOTARGS-TLBTO-NOTE']['value'], ['tlbto_us=0'])
        self.assert_read_only(fake)
        names = rd.XE_CONTRACT_PROPERTIES
        cases = {'held': ({names['open']: 'held'}, 'EARLY-XE-CONTRACT'),
                 'contract': ({names['contract']: 0}, 'EARLY-XE-CONTRACT'),
                 'busy': ({names['idle']: False}, 'EARLY-XE-CONTRACT'),
                 'no-pat': ({names['pat_index']: None}, 'EARLY-XE-CONTRACT'),
                 'window': ({names['window_base']: 0x2000000}, 'EARLY-XE-WINDOW'),
                 'outside': ({names['gpu']: 0x1f00000}, 'EARLY-XE-WINDOW')}
        for name, (props, check) in cases.items():
            with self.subTest(case=name):
                code, _, rows, _, _ = self.run_remote(name, mode='ram-early-xe', **self.xe_surface(**props))
                self.assertEqual((code, rows[check]), (1, 'fail'))
        code, _, rows, _, _ = self.run_remote('gated', mode='ram-early-xe', **self.xe_surface('gated:2'))
        self.assertEqual((code, rows['EARLY-XE-SERVICE']), (1, 'fail'))
        surface = self.xe_surface()
        surface['log-show'] = surface['log-show'].replace('open=yielded', 'open=held')
        code, _, rows, _, _ = self.run_remote('log', mode='ram-early-xe', **surface)
        self.assertEqual((code, rows['RAM-LOG-XE-CONTRACT']), (1, 'fail'))
        dropped = self.BOOT_XE.replace('tlbto_us=0 ', '')
        code, _, rows, _, out = self.run_remote('drop', mode='ram-early-xe', **self.xe_surface(boot=dropped))
        self.assertEqual(code, 0, rows)
        note = [c for c in json.loads((out / 'prechecks.json').read_text()) if c['check'] == 'RUN-BOOTARGS-TLBTO-NOTE']
        self.assertEqual(note[0]['value'], [])

    def test_ram_early_xe_prechecks(self):
        no_contract = self.BOOT_XE.replace(' bigsurf-ram-xe=1', '')
        for force in (False, True):
            with self.subTest(force=force):
                code, _, _, fake, out = self.run_remote(f'nc-{force}', mode='ram-early-xe', force=force,
                                                        **self.xe_surface(boot=no_contract))
                failed = [c['check'] for c in json.loads((out / 'prechecks.json').read_text()) if not c['pass']]
                self.assertEqual((code, failed), (3, ['RUN-BOOTARGS-DISPLAY', 'RUN-BOOTARGS-NO-XE']))
                self.assertNotIn(rd.QUERIES['xe-service'], fake.commands)
        no_xe = self.BOOT_XE.replace(' bigsurfxe=1', '')
        code, _, _, _, out = self.run_remote('nx', mode='ram-early-xe', **self.xe_surface(boot=no_xe))
        failed = [c for c in json.loads((out / 'prechecks.json').read_text()) if not c['pass']]
        self.assertEqual((code, [c['check'] for c in failed]), (3, ['RUN-BOOTARGS-DISPLAY']))
        self.assertIn('bigsurfxe=1', failed[0]['details'])
        # ram-early is unchanged: bigsurfxe=1 refuses even with the contract token, which is a conflict there.
        code, _, _, _, out = self.run_remote('re', mode='ram-early', force=True, **self.xe_surface())
        failed = [c['check'] for c in json.loads((out / 'prechecks.json').read_text()) if not c['pass']]
        self.assertEqual((code, failed), (3, ['RUN-BOOTARGS-NO-XE', 'RUN-BOOTARGS-NO-CONFLICT']))
        self.assertEqual(rd.boot_args_view(self.BOOT_XE.split(), 'ram-early-xe'), ([], []))
        self.assertEqual(rd.boot_args_view(self.BOOT_XE.split() + ['bigsurf-display=1'], 'ram-early-xe')[1],
                         ['bigsurf-display=1'])


for _name in [n for n in vars(RemoteTests) if n.startswith('test_')]:
    setattr(RamEarlyXeRemoteTests, _name, None)   # run only the ram-early-xe tests in the subclass


# ---------------------------------------------------------------------------
# #44 AuxKC framebuffer: stage-display.py ram-early-fb(-xe), test-display-remote.py FB/AUX rows

FB_ROWS = {'FB-ADOPT', 'FB-SOLE', 'FB-SERVICE', 'FB-APERTURE', 'FB-MODE', 'FB-CONSOLE', 'FB-WINDOWSERVER',
           'FB-PROFILER', 'FB-NATIVE', 'LIVENESS-FRAMEBUFFER'}


def assigned(bars):
    """GFX0 assigned-addresses bytes for {register: (base, size)} (64-bit memory BARs, bus 0 dev 2)."""
    return b''.join(struct.pack('<5I', 0x83001000 | reg, base >> 32, base & 0xffffffff, size >> 32,
                                size & 0xffffffff) for reg, (base, size) in bars.items())


SURFACE_BARS = {0x10: (0x2014000000, 0x1000000), 0x18: (0x2000000000, 0x10000000)}   # LOAD-ROUTE.md


class AdoptBootArgsTests(unittest.TestCase):
    def test_fb_modes(self):
        plan = st.boot_args_plan(H5 + ' -v bigsurf-display=1', mode='ram-early-fb')
        self.assertEqual(plan['proposed'], H5 + ' bigsurf-display=2')
        self.assertEqual((plan['added'], plan['removed']), (['bigsurf-display=2'], ['-v', 'bigsurf-display=1']))
        self.assertFalse(st.boot_args_plan(plan['proposed'], mode='ram-early-fb')['changed'])
        back = st.boot_args_plan(plan['proposed'], mode='ram-early')   # H2 -> H1: the token goes
        self.assertEqual((back['proposed'], back['removed']), (H5, ['bigsurf-display=2']))
        self.assertEqual(st.boot_args_plan(plan['proposed'], arm=False)['removed'],
                         ['bigsurf-ram=3'] + WINDOW + ['bigsurf-display=2'])
        xe = st.boot_args_plan(H5, mode='ram-early-fb-xe', tlbto='keep')
        self.assertEqual(xe['proposed'], H5 + ' bigsurfxe=1 bigsurf-ram-xe=1 bigsurf-display=2')
        self.assertEqual(xe['tlbto'], {'choice': 'keep', 'kept': ['tlbto_us=0']})
        with self.assertRaisesRegex(st.StageError, 'ram-early-fb-xe needs an explicit --tlbto'):
            st.boot_args_plan(H5, mode='ram-early-fb-xe')
        with self.assertRaisesRegex(st.StageError, 'belongs to'):
            st.boot_args_plan(H5, mode='ram-early-fb', tlbto='keep')
        self.assertNotIn('bigsurfxe=1', st.boot_args_plan(H5 + ' bigsurfxe=1', mode='ram-early-fb')['proposed'])
        # the same token order tools/stage-xe.py --ram-scanout keeps (bigsurf-display=2 stays there, c9b1006)
        self.assertFalse(XE['boot_args_plan'](xe['proposed'], ram=True, tlbto='keep')['changed'])


class AdoptRemoteTests(RemoteTests):
    """test-display-remote.py ram-early-fb / ram-early-fb-xe / ram-early --aux-inert (inherits the fixtures)."""

    def fb_surface(self, boot=None, fb=None, gfx=None, early=None):
        fb_entry = framebuffer(**(fb or {}))
        gfx_props = dict({'BigSurfFramebufferAdopt': 'adopted', 'assigned-addresses': assigned(SURFACE_BARS)},
                         **(gfx or {}))
        return {'early-service': ioreg([early_entry(**(early or {}))]), 'bigsurf-framebuffer': ioreg([fb_entry]),
                'iondrv': b'', 'framebuffers': ioreg([{'IOObjectClass': 'BigSurfIntelFramebuffer'}]),
                'gfx0': ioreg([gfx0('BigSurfIntelFramebuffer', **gfx_props)]),
                'boot-args': f'{boot or BOOT + " bigsurf-display=2"}\n\x01\n', 'log-show': REDIRECT_LOG}

    def test_fb_mode(self):
        code, summary, rows, fake, out = self.run_remote('fb', mode='ram-early-fb', **self.fb_surface())
        self.assertEqual(code, 0, rows)
        self.assertEqual(set(rows), (EARLY_ROWS - {'EARLY-IONDRV-OWNER'}) | FB_ROWS)
        self.assert_read_only(fake)   # no kmutil in H2
        self.assertNotIn(rd.QUERIES['aux-loaded'], fake.commands)
        reasons = {r['check']: r['reason'] for r in summary['acceptance']}
        self.assertIn('outside BAR0 0x2014000000+0x1000000, BAR2 0x2000000000+0x10000000', reasons['FB-APERTURE'])
        report = json.loads((out / 'report.json').read_text())
        self.assertEqual(report['framebuffer']['capability'], 'adopted-early-ram')
        inside = 0x2000100000   # an aperture in BAR2: the #36 hazard, even when DisplayEarly says so
        cases = {'refused': (dict(gfx={'BigSurfFramebufferAdopt': 'refused-console'}), 'FB-ADOPT'),
                 'no-verdict': (dict(gfx={'BigSurfFramebufferAdopt': None}), 'FB-ADOPT'),
                 'capability': (dict(fb={'BigSurfDisplayCapability': 'inherited-linear-scanout'}), 'FB-SERVICE'),
                 'memsize': (dict(fb={'IOFBMemorySize': 0x300000}), 'FB-SERVICE'),
                 'aperture': (dict(fb={'BigSurfFramebufferAperture': 0x123500000}), 'FB-APERTURE'),
                 'bytes': (dict(early={rd.EARLY_PROPERTIES['bytes']: 0x302000}), 'FB-APERTURE'),
                 'range': (dict(fb={'BigSurfFramebufferRangeIndex': 2}), 'FB-APERTURE'),
                 'early-range': (dict(fb={'BigSurfFramebufferRangeIndex': 4},
                                      early={rd.EARLY_PROPERTIES['device_index']: 4,
                                             rd.EARLY_PROPERTIES['ndrv_range']: 4}), 'FB-APERTURE'),
                 'bar2': (dict(fb={'BigSurfFramebufferAperture': inside},
                               early={'BigSurfRamScanoutPhysical': inside}), 'FB-APERTURE'),
                 'mode': (dict(fb={'IOFBConfig': {'IOFBModes': [{'ID': 1, 'DM': dm(1600, 1200, flags=0)}]}}),
                          'FB-MODE'),
                 'size': (dict(fb={'IOFBConfig': {'IOFBModes': [{'ID': 1, 'DM': dm(1600, 1200)}]}}), 'FB-CONSOLE'),
                 'no-ws': (dict(fb={'IORegistryEntryChildren': []}), 'FB-WINDOWSERVER')}
        for name, (kw, check) in cases.items():
            with self.subTest(case=name):
                code, summary, rows, _, _ = self.run_remote(name, mode='ram-early-fb', **self.fb_surface(**kw))
                self.assertEqual((code, rows[check]), (1, 'fail'), summary['acceptance'])
        reason = [r['reason'] for r in self.run_remote('bar2-why', mode='ram-early-fb', **self.fb_surface(
            fb={'BigSurfFramebufferAperture': inside}, early={'BigSurfRamScanoutPhysical': inside}))[1]['acceptance']
            if r['check'] == 'FB-APERTURE'][0]
        self.assertIn('overlaps BAR2', reason)
        code, _, rows, _, _ = self.run_remote('nobars', mode='ram-early-fb',
                                              **self.fb_surface(gfx={'assigned-addresses': None}))
        self.assertEqual((code, rows['FB-APERTURE']), (1, 'not-run'))
        # IONDRV beside ours (or instead of it) is never a pass
        both = dict(self.fb_surface(), iondrv=IONDRV, framebuffers=ioreg([{'IOObjectClass': 'BigSurfIntelFramebuffer'},
                                                                          {'IOObjectClass': 'IONDRVFramebuffer'}]))
        code, _, rows, _, _ = self.run_remote('both', mode='ram-early-fb', **both)
        self.assertEqual((code, rows['FB-SOLE'], rows['LIVENESS-EARLY']), (1, 'fail', 'fail'))
        declined = dict(self.early_surface(), **{'boot-args': f'{BOOT} bigsurf-display=2\n\x01\n',
                                                 'gfx0': ioreg([gfx0(BigSurfFramebufferAdopt='refused-console')])})
        code, _, rows, _, _ = self.run_remote('declined', mode='ram-early-fb', **declined)
        self.assertEqual((code, rows['FB-ADOPT'], rows['FB-SOLE'], rows['LIVENESS-FRAMEBUFFER']),
                         (1, 'fail', 'fail', 'fail'))
        # expected mode unknown: not-run blocks `passed`
        code, _, rows, _, _ = self.run_remote('noexpect', mode='ram-early-fb', expect=None, **self.fb_surface())
        self.assertEqual((code, rows['FB-CONSOLE']), (1, 'not-run'))

    def test_fb_prechecks(self):
        code, _, _, _, out = self.run_remote('notoken', mode='ram-early-fb', **self.fb_surface(boot=BOOT))
        failed = [c for c in json.loads((out / 'prechecks.json').read_text()) if not c['pass']]
        self.assertEqual((code, [c['check'] for c in failed]), (3, ['RUN-BOOTARGS-DISPLAY']))
        self.assertIn('bigsurf-display=2', failed[0]['details'])
        code, _, _, _, out = self.run_remote('one', mode='ram-early-fb',
                                             **self.fb_surface(boot=BOOT + ' bigsurf-display=2 bigsurf-display=1'))
        failed = [c['check'] for c in json.loads((out / 'prechecks.json').read_text()) if not c['pass']]
        self.assertEqual((code, failed), (3, ['RUN-BOOTARGS-NO-CONFLICT']))
        self.assertEqual(rd.boot_args_view((BOOT + ' bigsurf-display=2').split(), 'ram-early-fb'), ([], []))

    def test_fb_xe_mode(self):
        boot = BOOT + ' bigsurfxe=1 bigsurf-ram-xe=1 bigsurf-display=2'
        names = rd.XE_CONTRACT_PROPERTIES
        early = {names['open']: 'yielded', names['contract']: 1, names['idle']: True, names['pat_index']: 3,
                 names['window_base']: 0x1000000, names['window_bytes']: 0x1000000, names['gpu']: 0x1000000}
        surface = self.fb_surface(boot=boot, early=early)
        surface['log-show'] = REDIRECT_LOG + json.dumps({'eventMessage': 'BigSurfDisplay early xe contract open=yielded '
                                                                         'yield=0 pat-index=3 idle=1'}) + '\n'
        surface['xe-service'] = ioreg([{'IOObjectClass': 'BigSurfXe', 'BigSurfXeState': 'armed-idle'}])
        code, summary, rows, fake, out = self.run_remote('fbxe', mode='ram-early-fb-xe', **surface)
        self.assertEqual(code, 0, rows)
        self.assertEqual(set(rows), (EARLY_ROWS - {'EARLY-IONDRV-OWNER'}) | FB_ROWS |
                         {'EARLY-XE-CONTRACT', 'EARLY-XE-WINDOW', 'EARLY-XE-SERVICE', 'RAM-LOG-XE-CONTRACT'})
        self.assertIn(rd.QUERIES['xe-service'], fake.commands)
        code, _, _, _, out = self.run_remote('fbxe-noc', mode='ram-early-fb-xe',
                                             **dict(surface, **{'boot-args': boot.replace(' bigsurf-ram-xe=1', '')
                                                                + '\n\x01\n'}))
        failed = [c['check'] for c in json.loads((out / 'prechecks.json').read_text()) if not c['pass']]
        self.assertEqual((code, failed), (3, ['RUN-BOOTARGS-DISPLAY', 'RUN-BOOTARGS-NO-XE']))

    def aux_surface(self, **overrides):
        listing = ('Index Refs Address Size Wired Name (Version) UUID <Linked Against>\n'
                   '  210    0 0xffffff7f9a6e1000 0x9000 0x9000 org.bigsurf.Display (0.1.0) 1234 <38 9 6 5 3 1>\n')
        surface = dict(self.early_surface(), **{'aux-loaded': listing})
        surface.update(overrides)
        return surface

    def test_aux_inert(self):
        code, summary, rows, fake, out = self.run_remote('aux', extra={'aux_inert': True}, **self.aux_surface())
        self.assertEqual(code, 0, rows)
        self.assertEqual(set(rows), EARLY_ROWS | {'AUX-IN-COLLECTION', 'AUX-INERT'})
        self.assert_read_only(fake, allow=('kmutil',))
        kmutil = [c for c in fake.commands if 'kmutil' in c]
        self.assertEqual(kmutil, [rd.QUERIES['aux-loaded'], rd.QUERIES['aux-unloaded']])
        self.assertLess(fake.commands.index(rd.QUERIES['processes']), fake.commands.index(kmutil[0]))
        self.assertTrue((out / 'capture/aux-loaded.txt').is_file())
        unloaded = self.aux_surface(**{'aux-loaded': '', 'aux-unloaded': 'org.bigsurf.Display (0.1.0)\n'})
        code, summary, rows, _, _ = self.run_remote('aux-unl', extra={'aux_inert': True}, **unloaded)
        self.assertEqual((code, rows['AUX-IN-COLLECTION']), (0, 'pass'))
        code, _, rows, _, _ = self.run_remote('aux-none', extra={'aux_inert': True},
                                              **self.aux_surface(**{'aux-loaded': ''}))
        self.assertEqual((code, rows['AUX-IN-COLLECTION']), (1, 'fail'))
        started = self.aux_surface(gfx0=ioreg([gfx0(BigSurfFramebufferAdopt='refused-no-early')]))
        code, _, rows, _, _ = self.run_remote('aux-started', extra={'aux_inert': True}, **started)
        self.assertEqual((code, rows['AUX-INERT']), (1, 'fail'))
        legacy = self.aux_surface(framebuffers=ioreg([{'IOObjectClass': 'BigSurfFramebuffer'}]))
        code, _, rows, _, _ = self.run_remote('aux-legacy', extra={'aux_inert': True}, **legacy)
        self.assertEqual((code, rows['AUX-INERT']), (1, 'fail'))
        # the same commands as tools/stage-auxkc.py (one guard, one record set)
        aux = rd.aux_tool()
        self.assertEqual((rd.QUERIES['processes'], rd.QUERIES['aux-loaded'], rd.QUERIES['aux-unloaded']),
                         (aux['GUARDS']['processes'], aux['RECORD']['aux-loaded'], aux['RECORD']['aux-unloaded']))
        with self.assertRaises(SystemExit):
            self.run_remote('aux-fb', mode='ram-early-fb', extra={'aux_inert': True}, **self.fb_surface())

    def test_aux_guards(self):
        live = {'measurement': {'processes': '/usr/sbin/dtrace -q -o /Users/Shared/i36/run/dtrace.txt\n'},
                'session': {'processes': '/bin/sh /Users/Shared/i36/session.sh fbwrite\n'},
                'reader': {'processes': '/usr/bin/kmutil showloaded\n'},
                'xe': {'xe-service': ioreg([{'IOObjectClass': 'BigSurfXe', 'BigSurfXeState': 'gated:2'}])}}
        want = {'measurement': 'RUN-NO-MEASUREMENT', 'session': 'RUN-NO-MEASUREMENT', 'reader': 'RUN-NO-CONFIG-READER',
                'xe': 'RUN-NO-XE-STAGE'}
        for name, overrides in live.items():
            for force in (False, True):
                with self.subTest(case=name, force=force):
                    code, _, _, fake, out = self.run_remote(f'{name}-{force}', force=force, extra={'aux_inert': True},
                                                            **self.aux_surface(**overrides))
                    failed = [c['check'] for c in json.loads((out / 'prechecks.json').read_text()) if not c['pass']]
                    self.assertEqual((code, failed), (3, [want[name]]))
                    self.assertFalse([c for c in fake.commands if c.startswith('kmutil')])
        # --collect: no prechecks, but kmutil still runs only behind the guards
        code, summary, rows, fake, _ = self.run_remote('collect', collect=True, extra={'aux_inert': True},
                                                       **self.aux_surface(**live['measurement']))
        self.assertEqual(rows['AUX-IN-COLLECTION'], 'not-run')
        self.assertFalse([c for c in fake.commands if c.startswith('kmutil')])


for _name in [n for n in vars(RemoteTests) if n.startswith('test_')]:
    setattr(AdoptRemoteTests, _name, None)   # run only the #44 tests in the subclass


class NativeResolutionTests(AdoptRemoteTests):
    """#46: --resolution in the stage and kit tools, and the 2880x1920 verdict rows."""

    def test_stage_windows_follow_the_resolution(self):
        self.assertEqual(st.scanout_bytes(1024, 768), 0x301000)
        self.assertEqual(st.scanout_bytes(2880, 1920), 0x1519000)
        self.assertEqual(st.ggtt_window(), WINDOW)   # 1024x768 default unchanged
        native = st.ggtt_window(resolution='2880x1920')
        self.assertEqual(native, ['bigsurf-ggtt-start=0x1000000', 'bigsurf-ggtt-bytes=0x2000000'])
        self.assertEqual(st.ggtt_window(size=0x1519000, resolution='2880x1920')[1], 'bigsurf-ggtt-bytes=0x1519000')
        for size in (0x1000000, 0x1518000):
            with self.subTest(size=size), self.assertRaisesRegex(st.StageError, 'refused-window-small'):
                st.ggtt_window(size=size, resolution='2880x1920')
        with self.assertRaisesRegex(st.StageError, 'resolution'):
            st.ggtt_window(resolution='1600x1200')
        plan = st.boot_args_plan(H5, mode='ram-early-fb', window=native)
        self.assertEqual(plan['proposed'], H5.replace('bigsurf-ggtt-bytes=0x1000000', 'bigsurf-ggtt-bytes=0x2000000')
                         + ' bigsurf-display=2')
        self.assertEqual(plan['removed'], ['bigsurf-ggtt-bytes=0x1000000'])
        with contextlib.redirect_stderr(io.StringIO()) as err:
            self.assertEqual(st.kit_main(['boot-args', '--mode', 'ram-early', '--resolution', '2880x1920',
                                          '--ggtt-bytes', '0x1000000']), 2)
        self.assertIn('refused-window-small', err.getvalue())   # refused before any ssh
        with contextlib.redirect_stderr(io.StringIO()), self.assertRaises(SystemExit):
            st.kit_main(['boot-args', '--mode', 'ram-early', '--resolution', '1600x1200'])

    def test_stage_drops_obsolete_runtime_modes_token(self):
        live = H5 + ' bigsurf-display=2 bigsurf-modes=1'
        self.assertNotIn('bigsurf-modes=1', st.boot_args_plan(live, mode='ram-early-fb')['proposed'])
        self.assertNotIn('bigsurf-modes=1', st.boot_args_plan(live, arm=False)['proposed'])

    def test_kit_sets_resolution_and_window(self):
        with tempfile.TemporaryDirectory() as tmp:
            f = Fixture(Path(tmp))
            manifest = f.prepare(resolution='2880x1920')
            out = f.root / 'out'
            config = plistlib.loads((out / 'kit/config.plist').read_bytes())
            self.assertEqual(config['UEFI']['Output']['Resolution'], '2880x1920')
            self.assertEqual({k: v for k, v in config.items() if k not in ('Kernel', 'UEFI')},
                             {k: v for k, v in f.config.items() if k not in ('Kernel', 'UEFI')})
            self.assertEqual((out / 'uninstall-kit/config.plist').read_bytes(), (f.base / 'config.plist').read_bytes())
            self.assertEqual(manifest['firmware_resolution'], {'value': '2880x1920', 'width': 2880, 'height': 1920})
            self.assertEqual(manifest['base_firmware_resolution']['value'], '1024x768')
            self.assertEqual(manifest['resolution']['ram_bytes'], 0x1519000)
            boot = manifest['boot_args']
            self.assertEqual(boot['required'], ['bigsurf-ram=3', 'bigsurf-ggtt-start=0x1000000',
                                                'bigsurf-ggtt-bytes=0x2000000'])
            self.assertIn('--resolution 2880x1920', boot['how'])
            self.assertIn('UEFI.Output.Resolution 1024x768 -> 2880x1920', ' '.join(manifest['allowlist']))
            self.assertTrue([c for c in manifest['checks'] if c['check'] == 'DK-RESOLUTION'][0]['pass'])
            self.assertIn('2880x1920', json.loads((out / 'kit/kit.json').read_text())['description'])
            st.verify_kit(out)
            # without --resolution: the base's mode and the 1024x768 window, the config as before
            plain = f.prepare('plain')
            self.assertEqual(plain['boot_args']['required'], ['bigsurf-ram=3'] + WINDOW)
            self.assertEqual(plistlib.loads((f.root / 'plain/kit/config.plist').read_bytes())['UEFI'], f.config['UEFI'])
            # a base on an unsupported GOP mode is refused unless --resolution picks one
            other = Fixture(Path(tmp) / 'max')
            other.config['UEFI']['Output']['Resolution'] = 'Max'
            (other.base / 'config.plist').write_bytes(plistlib.dumps(other.config))
            shutil.rmtree(other.deploys)
            other.record(other.base / 'config.plist', '20261104T000000-base')
            with self.assertRaisesRegex(prep.KitError, 'DK-RESOLUTION'):
                other.prepare()
            self.assertEqual(other.prepare('fixed', resolution='1024x768')['firmware_resolution']['value'], '1024x768')

    def native_early(self, **props):
        # 5401 PTEs for 0x1519000 bytes, one barrier per 63 writes (RAM-GGTT-WRITES scales with the block)
        return dict({rd.EARLY_PROPERTIES['bytes']: 0x1519000, rd.RAM_INHERITED: NATIVE_INHERITED,
                     rd.PENDING_PROPERTIES['writes']: 5401, rd.PENDING_PROPERTIES['barriers']: 86}, **props)

    def test_native_early_rows(self):
        boot = BOOT.replace('bigsurf-ggtt-bytes=0x1000000', 'bigsurf-ggtt-bytes=0x2000000')
        surface = dict(self.early_surface(**self.native_early()), **{'boot-args': f'{boot}\n\x01\n'})
        code, summary, rows, _, _ = self.run_remote('native', mode='ram-early', expect='2880x1920', **surface)
        self.assertEqual(code, 0, summary['acceptance'])
        self.assertEqual(set(rows), EARLY_ROWS)
        reasons = {r['check']: r['reason'] for r in summary['acceptance']}
        self.assertIn('scaler off', reasons['EARLY-PIPESRC'])
        cases = {'bytes': ({rd.EARLY_PROPERTIES['bytes']: 0x301000}, 'EARLY-MAP-BYTES'),
                 'plane': ({rd.RAM_INHERITED: NATIVE_INHERITED.replace('plane-size=0x77f0b3f', 'plane-size=0x2ff03ff')},
                           'EARLY-PLANE-SIZE'),
                 'stride': ({rd.RAM_INHERITED: NATIVE_INHERITED.replace('stride=0xb4', 'stride=0xc0')}, 'EARLY-PLANE-SIZE'),
                 'pipesrc': ({rd.RAM_INHERITED: NATIVE_INHERITED.replace('pipesrc=0xb3f077f', 'pipesrc=0x3ff02ff')},
                             'EARLY-PIPESRC'),
                 'h1': ({rd.RAM_INHERITED: H1_INHERITED}, 'EARLY-PIPESRC')}
        for name, (props, check) in cases.items():
            with self.subTest(case=name):
                s = dict(self.early_surface(**self.native_early(**props)), **{'boot-args': f'{boot}\n\x01\n'})
                code, _, rows, _, _ = self.run_remote(name, mode='ram-early', expect='2880x1920', **s)
                self.assertEqual((code, rows[check]), (1, 'fail'))
        # the 1:1 scaler is the same source; an early binary before plane-size: not-run
        one = NATIVE_INHERITED.replace('ps=0x200', 'ps=0x80000200')
        s = dict(self.early_surface(**self.native_early(**{rd.RAM_INHERITED: one})), **{'boot-args': f'{boot}\n\x01\n'})
        code, summary, rows, _, _ = self.run_remote('one', mode='ram-early', expect='2880x1920', **s)
        self.assertEqual(code, 0)
        self.assertIn('scaler on (ps 0x80000200), window 2880x1920', [r['reason'] for r in summary['acceptance']
                                                                       if r['check'] == 'EARLY-PIPESRC'][0])
        old = NATIVE_INHERITED.split(' plane-size')[0]
        s = dict(self.early_surface(**self.native_early(**{rd.RAM_INHERITED: old})), **{'boot-args': f'{boot}\n\x01\n'})
        code, _, rows, _, _ = self.run_remote('old', mode='ram-early', expect='2880x1920', **s)
        self.assertEqual((code, rows['EARLY-PLANE-SIZE'], rows['EARLY-PIPESRC']), (1, 'not-run', 'pass'))
        # no expected mode: no mode rows (as before #46)
        _, _, rows, _, _ = self.run_remote('none', mode='ram-early', expect=None, **self.early_surface())
        self.assertEqual(set(rows), EARLY_ROWS - {'EARLY-MAP-BYTES', 'EARLY-PLANE-SIZE', 'EARLY-PIPESRC'})

    def native_fb(self, flags=0x7 | rd.NATIVE_FLAGS, timing=PANEL_TIMING, refresh=PANEL_REFRESH, **early):
        boot = BOOT.replace('bigsurf-ggtt-bytes=0x1000000', 'bigsurf-ggtt-bytes=0x2000000') + ' bigsurf-display=2'
        values = dict(early)
        values[rd.PANEL_TIMING] = timing
        return self.fb_surface(boot=boot, early=self.native_early(**values), fb={
            'BigSurfFramebufferApertureBytes': 0x1519000, 'IOFBMemorySize': 0x1519000,
            'IOFBConfig': {'IOFBModes': [{'ID': 1, 'DM': dm(2880, 1920, flags=flags,
                                                            refresh=refresh), 'DF': 1}]}},
            ) | {'system-profiler': PROFILER.replace('1024 x 768', '2880 x 1920')}

    def test_inherited_mode_flags_and_refresh(self):
        code, summary, rows, _, _ = self.run_remote('fb-native', mode='ram-early-fb', expect='2880x1920',
                                                    **self.native_fb())
        self.assertEqual(code, 0, summary['acceptance'])
        self.assertEqual(set(rows), (EARLY_ROWS - {'EARLY-IONDRV-OWNER'}) | FB_ROWS)
        self.assertEqual((rows['FB-NATIVE'], rows['FB-CONSOLE'], rows['FB-MODE']), ('pass', 'pass', 'pass'))
        for name, kw in {'no-flags': dict(flags=0x7), 'zero-refresh': dict(refresh=0),
                         'timing-active': dict(timing=PANEL_TIMING[:1] + [2879] + PANEL_TIMING[2:])}.items():
            with self.subTest(case=name):
                code, _, rows, _, _ = self.run_remote(name, mode='ram-early-fb', expect='2880x1920',
                                                      **self.native_fb(**kw))
                self.assertEqual((code, rows['FB-NATIVE']), (1, 'fail'))
        # A scaled 1024x768 inherited source has known panel timing but no Native/HiRes flags or IOFB0Hz.
        code, _, rows, _, _ = self.run_remote('fb-h2', mode='ram-early-fb', **self.fb_surface())
        self.assertEqual((code, rows['FB-NATIVE'], rows['FB-SERVICE']), (0, 'pass', 'pass'))
        native_config = {'IOFBModes': [{'ID': 1, 'DM': dm(1024, 768, flags=0x7 | rd.NATIVE_FLAGS,
                                                            refresh=PANEL_REFRESH), 'DF': 1}]}
        code, _, rows, _, _ = self.run_remote('fb-h2-native', mode='ram-early-fb',
                                              **self.fb_surface(fb={'IOFBConfig': native_config}))
        self.assertEqual((code, rows['FB-NATIVE']), (1, 'fail'))
        # When DisplayEarly cannot publish valid timing, IOFB0Hz is the explicit unknown-refresh contract.
        unknown_config = {'IOFB0Hz': True, 'IOFBModes': [{'ID': 1, 'DM': dm(1024, 768), 'DF': 1}]}
        unknown = self.fb_surface(fb={'IOFB0Hz': True, 'IOFBConfig': unknown_config},
                                  early={rd.PANEL_TIMING: None})
        code, _, rows, _, _ = self.run_remote('fb-unknown', mode='ram-early-fb', **unknown)
        self.assertEqual((code, rows['FB-SERVICE'], rows['FB-NATIVE']), (0, 'pass', 'pass'))
        code, _, rows, _, _ = self.run_remote('fb-known-zero', mode='ram-early-fb',
                                              **self.fb_surface(fb={'IOFB0Hz': True}))
        self.assertEqual((code, rows['FB-SERVICE']), (1, 'fail'))
        code, _, rows, _, _ = self.run_remote('fb-unknown-no-zero', mode='ram-early-fb',
                                              **self.fb_surface(early={rd.PANEL_TIMING: None}))
        self.assertEqual((code, rows['FB-SERVICE']), (1, 'fail'))


if __name__ == '__main__':
    unittest.main()
