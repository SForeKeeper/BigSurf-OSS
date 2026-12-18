"""userspace/BigSurfMetal/build.py --video: the decoder's checks against the userland and its copy into the bundle."""
import hashlib, importlib.util, json, shutil, subprocess, tempfile, unittest
from pathlib import Path

ROOT = Path(__file__).resolve().parents[2]
spec = importlib.util.spec_from_file_location('metal_build', ROOT / 'userspace/BigSurfMetal/build.py')
b = importlib.util.module_from_spec(spec); spec.loader.exec_module(b)
HEADER = 'userspace/BigSurfVideo/vt/bsv_dec_vt.h'
ENC_HEADER = 'userspace/BigSurfVideo/vt/bsv_enc_vt.h'
def sha(p): return hashlib.sha256(Path(p).read_bytes()).hexdigest()

def run(argv):
    p = subprocess.run([str(a) for a in argv], capture_output=True, text=True)
    if p.returncode: raise RuntimeError(p.stderr)
    return p.stdout

def clang(out, src, *flags):
    c = out.with_suffix('.c'); c.write_text(src)
    run(['xcrun', 'clang', '-target', 'x86_64-apple-macos14.4', c, '-o', out, *flags])

class VideoBuildTests(unittest.TestCase):
    def setUp(self):
        self.tmp = tempfile.TemporaryDirectory(); self.addCleanup(self.tmp.cleanup); self.root = Path(self.tmp.name)
        self.video = self.root / 'video'; (self.video / 'bin').mkdir(parents=True)
        # As build-video.py V3 links it: system frameworks only, install name @rpath/..., rpath @loader_path/../lib.
        clang(self.video / 'bin' / b.VTDEC, 'int BSVDecVT_API(void){return 1;}', '-dynamiclib',
              '-install_name', '@rpath/libbsvdec_vt.dylib', '-Wl,-rpath,@loader_path/../lib', '-framework', 'CoreVideo')
        clang(self.video / 'bin/bsv-vtlist', 'int main(void){return 0;}', '-Wl,-rpath,@executable_path/../lib')
        self.icd = 'a' * 64
        self.record = {'pass': True, 'stages': ['V0', 'V1', 'V2', 'V3'], 'inputs': {HEADER: sha(ROOT / HEADER)},
                       'files': {'bin/' + b.VTDEC: sha(self.video / 'bin' / b.VTDEC), 'bin/bsv-vtlist': sha(self.video / 'bin/bsv-vtlist'),
                                 'lib/libvulkan_intel.dylib': self.icd}}
        self.base = {'identity': {'video_codecs': 'h264dec,h265dec,av1dec,vp9dec'}}
        self.save()
    def save(self): (self.video / 'build.json').write_text(json.dumps(self.record))
    def refused(self, base=None, icd=None):
        with self.assertRaises(SystemExit): b.check_video(self.video, base or self.base, icd or self.icd)

    def test_matching_video_build_is_accepted(self):
        self.assertEqual(b.check_video(self.video, self.base, self.icd)['stages'][-1], 'V3')

    def test_graphics_userland_without_video_codecs_is_refused(self):
        self.refused(base={'identity': {}})

    def test_video_build_against_another_icd_is_refused(self):
        self.refused(icd='b' * 64)

    def test_decoder_from_another_plugin_interface_is_refused(self):
        self.record['inputs'][HEADER] = 'c' * 64; self.save(); self.refused()

    def test_unpassed_or_pre_v3_or_tampered_build_is_refused(self):
        for change in (lambda r: r.__setitem__('pass', False), lambda r: r.update(stages=['V0', 'V1', 'V2'])):
            saved = json.loads(json.dumps(self.record)); change(self.record); self.save(); self.refused()
            self.record = saved; self.save()
        (self.video / 'bin' / b.VTDEC).write_bytes(b'tampered'); self.refused()

    def test_copy_drops_the_dangling_rpath_and_resolves_inside_the_bundle(self):
        macos = self.root / 'out/BigSurfMTLDriver.bundle/Contents/MacOS'; macos.mkdir(parents=True)
        decoder, vtlist = b.add_decoder(self.video, macos, self.root / 'out', run)
        self.assertEqual(decoder, macos / b.VTDEC); self.assertEqual(b.rpaths(run(['xcrun', 'otool', '-l', decoder])), [])
        deps = run(['xcrun', 'otool', '-L', decoder]).splitlines()[1:]
        self.assertTrue(all(d.strip().startswith(('@rpath/libbsvdec_vt.dylib', '/usr/lib/', '/System/')) for d in deps))
        self.assertEqual(sha(vtlist), self.record['files']['bin/bsv-vtlist'])

    def test_decoder_linking_a_library_the_kit_lacks_is_refused(self):
        lib = self.root / 'libavcodec.61.dylib'
        clang(lib, 'int avcodec_version(void){return 0;}', '-dynamiclib', '-install_name', '@rpath/libavcodec.61.dylib')
        clang(self.video / 'bin' / b.VTDEC, 'int avcodec_version(void); int BSVDecVT_API(void){return avcodec_version();}',
              '-dynamiclib', '-install_name', '@rpath/libbsvdec_vt.dylib', str(lib))
        macos = self.root / 'out/MacOS'; macos.mkdir(parents=True)
        with self.assertRaises(SystemExit): b.add_decoder(self.video, macos, self.root / 'out', run)

    def test_encoder_e6_checks_and_bundle_copy(self):
        enc_dir = self.root / 'video-e6'; (enc_dir / 'bin').mkdir(parents=True)
        clang(enc_dir / 'bin' / b.VTENC, 'int BSVEncVT_API(void){return 1;}', '-dynamiclib',
              '-install_name', '@rpath/libbsvenc_vt.dylib', '-Wl,-rpath,@loader_path/../lib', '-framework', 'CoreVideo')
        clang(enc_dir / 'bin/bsv-vtlist', 'int main(void){return 0;}')
        enc_rec = {'pass': True, 'stages': ['E6'], 'inputs': {ENC_HEADER: sha(ROOT / ENC_HEADER)},
                   'files': {'bin/' + b.VTENC: sha(enc_dir / 'bin' / b.VTENC),
                             'bin/bsv-vtlist': sha(enc_dir / 'bin/bsv-vtlist')}}
        (enc_dir / 'build.json').write_text(json.dumps(enc_rec))
        self.assertEqual(b.check_video_enc(enc_dir)['stages'], ['E6'])

        macos = self.root / 'out-enc/BigSurfMTLDriver.bundle/Contents/MacOS'; macos.mkdir(parents=True)
        encoder, vtlist = b.add_encoder(enc_dir, macos, self.root / 'out-enc', run)
        self.assertEqual(encoder, macos / b.VTENC)
        self.assertEqual(b.rpaths(run(['xcrun', 'otool', '-l', encoder])), [])
        deps = run(['xcrun', 'otool', '-L', encoder]).splitlines()[1:]
        self.assertTrue(all(d.strip().startswith(('@rpath/libbsvenc_vt.dylib', '/usr/lib/', '/System/')) for d in deps))
        self.assertEqual(sha(vtlist), enc_rec['files']['bin/bsv-vtlist'])

        # Tampered header, unpassed build, or foreign library link must be refused.
        bad = dict(enc_rec, inputs={ENC_HEADER: 'd' * 64})
        (enc_dir / 'build.json').write_text(json.dumps(bad))
        with self.assertRaises(SystemExit): b.check_video_enc(enc_dir)
        bad2 = dict(enc_rec, stages=['V3'])
        (enc_dir / 'build.json').write_text(json.dumps(bad2))
        with self.assertRaises(SystemExit): b.check_video_enc(enc_dir)

        foreign = self.root / 'libva.2.dylib'
        clang(foreign, 'int vaInitialize(void){return 0;}', '-dynamiclib', '-install_name', '@rpath/libva.2.dylib')
        clang(enc_dir / 'bin' / b.VTENC, 'int vaInitialize(void); int BSVEncVT_API(void){return vaInitialize();}',
              '-dynamiclib', '-install_name', '@rpath/libbsvenc_vt.dylib', str(foreign))
        with self.assertRaises(SystemExit): b.add_encoder(enc_dir, macos, self.root / 'out-enc', run)

    def test_nvmtl_vtenc_gate_host_contract(self):
        # Compile and run VtEncTests natively on the host architecture (never x86_64 on arm64).
        import platform
        out = self.root / 'VtEncTests'
        run(['xcrun', 'clang', '-target', f'{platform.machine()}-apple-macos14.4', '-Wall', '-Wextra', '-Werror',
             ROOT / 'userspace/BigSurfMetal/tests/VtEncTests.c', '-o', out])
        run([out])

if __name__ == '__main__':
    unittest.main()
