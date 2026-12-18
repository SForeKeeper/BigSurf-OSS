"""Audio build guard (python3 -I, offline): tools/build-audio.py refuses an Info.plist it cannot ship. The esp variant
is OpenCore-injected: the tracked drivers/Audio/Info.plist passes, a library outside the Boot KC (IOAudioFamily) is
refused. The auxkc variant (Audio A4's audio device) must link IOAudioFamily and nothing else outside the Boot KC. A
second personality or a malformed IOPCIMatch is refused in both."""
import copy
import importlib.util
from pathlib import Path
import plistlib
import shutil
import subprocess
import tempfile
import unittest

TOOLS = Path(__file__).resolve().parents[1]
ROOT = TOOLS.parent
spec = importlib.util.spec_from_file_location('build_audio', TOOLS / 'build-audio.py')
build = importlib.util.module_from_spec(spec)
spec.loader.exec_module(build)
INFO = plistlib.loads((ROOT / 'drivers/Audio/Info.plist').read_bytes())


class InfoGuard(unittest.TestCase):
    def personality(self, info):
        return next(iter(info['IOKitPersonalities'].values()))

    def test_tracked_info_passes(self):
        build.validate_info(INFO)

    def test_match_ids_are_data(self):
        info = copy.deepcopy(INFO)
        self.personality(info)['IOPCIMatch'] = '0xa8288086 0xa8298086'   # A1 may name a second ID
        build.validate_info(info)

    def test_refuses_family_outside_boot_kc(self):
        info = copy.deepcopy(INFO)
        info['OSBundleLibraries']['com.apple.iokit.IOAudioFamily'] = '1.1'
        with self.assertRaisesRegex(ValueError, 'Boot KC'):
            build.validate_info(info)

    def test_auxkc_variant_links_ioaudiofamily(self):
        info = build.variant_info(INFO, 'auxkc')
        self.assertIn('com.apple.iokit.IOAudioFamily', info['OSBundleLibraries'])
        build.validate_info(info, 'auxkc')
        self.assertNotIn('com.apple.iokit.IOAudioFamily', INFO['OSBundleLibraries'])   # the source stays esp
        with self.assertRaisesRegex(ValueError, 'Boot KC'):
            build.validate_info(info, 'esp')

    def test_auxkc_variant_refuses_missing_or_other_families(self):
        with self.assertRaisesRegex(ValueError, 'links com.apple.iokit.IOAudioFamily'):
            build.validate_info(build.variant_info(INFO, 'esp'), 'auxkc')
        info = build.variant_info(INFO, 'auxkc')
        info['OSBundleLibraries']['com.apple.iokit.IOGraphicsFamily'] = '1.0'
        with self.assertRaisesRegex(ValueError, 'IOGraphicsFamily'):
            build.validate_info(info, 'auxkc')

    def test_refuses_malformed_match(self):
        for bad in ['a8288086', '0xa828', '0xa8288086,0x1', '']:
            info = copy.deepcopy(INFO)
            self.personality(info)['IOPCIMatch'] = bad
            with self.assertRaisesRegex(ValueError, 'IOPCIMatch'):
                build.validate_info(info)

    def test_refuses_second_personality(self):
        info = copy.deepcopy(INFO)
        info['IOKitPersonalities']['other'] = copy.deepcopy(self.personality(info))
        with self.assertRaisesRegex(ValueError, 'one personality'):
            build.validate_info(info)


class EngineHeaderOverlay(unittest.TestCase):
    """The auxkc build's IOAudioEngine.h: pad slots 15 and 16 become IOAudioFamily 740.1's two virtuals, in vtable
    order between slot 14 and pad slot 17; a header without the expected lines is refused."""
    SDK = ROOT / 'build/typecover-deps/MacKernelSDK/Headers'

    def test_pinned_header_gets_the_740_1_virtuals_in_slot_order(self):
        if not (self.SDK / build.IOAUDIO_ENGINE_HEADER).exists():
            self.skipTest('pinned MacKernelSDK not unpacked')
        with tempfile.TemporaryDirectory() as tmp:
            text = build.overlay_ioaudio_engine(self.SDK, tmp).read_text()
        order = [text.index(s) for s in ['getAttributeForConnection( SInt32', 'calculateSampleTimeoutHiRes(',
                                          'useHiResSampleInterval(', 'ReservedUnused(IOAudioEngine, 17)']]
        self.assertEqual(order, sorted(order))
        self.assertNotIn('ReservedUnused(IOAudioEngine, 15)', text)
        self.assertNotIn('ReservedUnused(IOAudioEngine, 16)', text)

    def test_refuses_a_header_without_the_anchors(self):
        with tempfile.TemporaryDirectory() as tmp:
            sdk = Path(tmp) / 'sdk'
            (sdk / 'IOKit/audio').mkdir(parents=True)
            (sdk / build.IOAUDIO_ENGINE_HEADER).write_text('\tOSMetaClassDeclareReservedUnused(IOAudioEngine, 15);\n')
            with self.assertRaisesRegex(ValueError, 'expected one'):
                build.overlay_ioaudio_engine(sdk, Path(tmp) / 'out')


class KdkSymbolCheck(unittest.TestCase):
    """build-audio.py fails a build with an undefined symbol no declared library exports in the KDK: the A4 auxkc
    build (cca5b5b9, before the header overlay) shows exactly its two IOAudioEngine pad slots."""
    A4 = ROOT / 'build/audio-a4-cca5b5b9-auxkc/build.json'

    def test_the_a4_auxkc_pad_slots_are_unresolved(self):
        if not (build.DEFAULT_KDK.is_dir() and self.A4.is_file()):
            self.skipTest('KDK 25G241 or the A4 auxkc build not on this host')
        import json
        record = json.loads(self.A4.read_text())
        self.assertEqual(build.unresolved_symbols(record['undefined_symbols'], record['libraries'], build.DEFAULT_KDK),
                         ['__ZN13IOAudioEngine24_RESERVEDIOAudioEngine15Ev',
                          '__ZN13IOAudioEngine24_RESERVEDIOAudioEngine16Ev'])

    def test_a_library_without_an_export_source_is_refused(self):
        with self.assertRaisesRegex(ValueError, 'no KDK export source'):
            build.unresolved_symbols(['_x'], {'com.apple.iokit.IOGraphicsFamily': '1.0'}, build.DEFAULT_KDK)


class SofFirmwareProvider(unittest.TestCase):
    def test_rejects_modified_firmware(self):
        with tempfile.TemporaryDirectory() as directory:
            path = Path(directory) / 'sof-lnl.ri'
            path.write_bytes(b'wrong payload')
            for kind in build.SOF_ASSETS:
                with self.subTest(kind=kind), self.assertRaisesRegex(ValueError, 'does not match the pinned'):
                    build.read_sof_asset(path, kind)

    @unittest.skipUnless(shutil.which('xcrun'), 'Mach-O toolchain required')
    def test_provider_returns_exact_bytes_or_no_image(self):
        for kind, (accessor, _, _, _) in build.SOF_ASSETS.items():
            for image in (None, b'\x00\x41\xff\x01'):
                with self.subTest(kind=kind, image=image), tempfile.TemporaryDirectory(prefix='sof image ') as directory:
                    self.check_provider(Path(directory), kind, accessor, image)

    def check_provider(self, output, kind, accessor, image):
        provider, assembly = build.write_sof_provider(output, image, kind)
        main = output / 'check.cpp'
        expected = ('size == 0 && bytes == nullptr' if image is None else
                    'size == 4 && bytes && bytes[0] == 0 && bytes[1] == 65 && '
                    'bytes[2] == 255 && bytes[3] == 1')
        main.write_text(
            '#include <stddef.h>\n#include <stdint.h>\n'
            f'namespace BigSurfAudio {{ const uint8_t *{accessor}(size_t &size); }}\n'
            f'int main() {{ size_t size = 99; const auto *bytes = BigSurfAudio::{accessor}(size);\n'
            f'    return !({expected}); }}\n'
        )
        binary = output / 'check'
        sources = [provider, main] + ([assembly] if assembly is not None else [])
        subprocess.run(['xcrun', 'clang++', *map(str, sources), '-o', str(binary)], check=True)
        subprocess.run([str(binary)], check=True)


if __name__ == '__main__':
    unittest.main()
