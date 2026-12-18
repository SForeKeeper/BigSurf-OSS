"""N2 execution evidence and recoverable frontend/adapter diagnostics."""
import hashlib
import json
import os
from pathlib import Path
import subprocess
import tempfile
import unittest
import runpy
compare = runpy.run_path(str(Path(__file__).resolve().parents[2]/"userspace/SurfinAir/corpus/compare.py"))["compare"]

CPU = Path(os.environ['BIGSURF_N2_CPU']).resolve() if os.environ.get('BIGSURF_N2_CPU') else None
CORPUS = Path(os.environ['BIGSURF_N1_CORPUS']).resolve() if os.environ.get('BIGSURF_N1_CORPUS') else None
RUN = Path(os.environ['BIGSURF_N2_RUN']).resolve() if os.environ.get('BIGSURF_N2_RUN') else None
METAL = Path(os.environ['BIGSURF_METAL_BIN']).resolve() if os.environ.get('BIGSURF_METAL_BIN') else None


@unittest.skipUnless(CPU and CORPUS and RUN, 'set N2 CPU, corpus and run paths')
class CpuTests(unittest.TestCase):
    def invoke(self, root, spec):
        path = root/'case.json'; path.write_text(json.dumps(spec))
        return subprocess.run([CPU, CORPUS, path, root/'output.bin'], capture_output=True,
                              text=True, timeout=60, env=dict(os.environ, AIR2IR3_NIR_VALIDATE='1'))

    def test_all_declared_cases_meet_cpu_native_oracle_contract(self):
        report = json.loads((RUN/'results.json').read_text())
        self.assertEqual(hashlib.sha256(CPU.read_bytes()).hexdigest(), report['cpu_sha256'])
        cases = json.loads((CORPUS/'cases.json').read_text())['cases']
        self.assertEqual([c['id'] for c in cases], [r['id'] for r in report['cases']])
        self.assertTrue(report['pass'])
        self.assertIn('fused-rounding', [c['id'] for c in cases])
        for name in ('float-scalar-round','half-scalar-round','float2-fract','float3-fract','half3-fract','float-strict-fract'):self.assertIn(name,[c['id'] for c in cases])
        for name in ('blend-half-grid','blend-half-grid-source'):self.assertIn(name,[c['id'] for c in cases])
        for mask in (0,5,15):self.assertIn(f'dual-fetch-mask-{mask}',[c['id'] for c in cases])
        self.assertIn('framebuffer-discard-order',[c['id'] for c in cases]);self.assertIn('framebuffer-discard-all',[c['id'] for c in cases])
        for fmt in ('rgba8unorm','bgra8unorm'):
            for draws in (1,2):self.assertIn(f'framebuffer-saved-{fmt}-{draws}', [c['id'] for c in cases])
        self.assertIn('nan-comparisons', [c['id'] for c in cases])
        self.assertIn('derivative-float', [c['id'] for c in cases])
        self.assertIn('derivative-half', [c['id'] for c in cases])
        self.assertIn('dual-output', [c['id'] for c in cases]);self.assertIn('dual-output-blend', [c['id'] for c in cases])
        for case, result in zip(cases, report['cases']):
            with self.subTest(case=case['id']):
                self.assertTrue(result['pass']); self.assertEqual(result['exit'], 0)
                actual = (RUN/(case['id']+'.bin')).read_bytes()
                self.assertTrue(compare(case, actual, (CORPUS/case['expected']).read_bytes()))
                self.assertTrue(compare(case, actual, (CORPUS/'outputs'/(case['id']+'.bin')).read_bytes()))

    def test_sparse_resources_require_complete_bindings_and_extents(self):
        original=json.loads((RUN/'sparse-textures.json').read_text())
        for mode,message in [('texture','missing CPU sampled texture'),('sampler','missing CPU sampler'),('extent','sampled texture byte extent'),('duplicate','texture slot duplicate/range')]:
            with self.subTest(mode=mode),tempfile.TemporaryDirectory() as tmp:
                case=json.loads(json.dumps(original))
                if mode=='texture':case['textures'].pop()
                elif mode=='sampler':case['samplers'].pop()
                elif mode=='extent':case['textures'][1]['width']=3
                else:case['textures'][1]['slot']=case['textures'][0]['slot']
                result=self.invoke(Path(tmp),case)
                self.assertEqual(result.returncode,2);self.assertIn(message,result.stderr)
                self.assertFalse((Path(tmp)/'output.bin').exists())
        pixels=(RUN/'sparse-textures.bin').read_bytes()
        self.assertEqual(pixels,bytes([255,128,0,255])*(64*8))
        self.assertEqual((RUN/'volume-texture.bin').read_bytes(),bytes([255,0,0,255])*(64*8))

    def test_auxiliary_saved_contents_and_write_masks(self):
        import struct
        for mask in (0,5,15):
            before=[8,-4,2,0.25];written=[-2,0.5,4,1]
            values=[written[i] if mask&(1<<i) else before[i] for i in range(4)]
            self.assertEqual((RUN/f'dual-output-preserve-{mask}.bin').read_bytes(),bytes([255,0,0,255])*512+struct.pack('<4e',*values)*512)
        original=json.loads((RUN/'dual-output-preserve-5.json').read_text())
        for change,message in (({'write_mask':16},'auxiliary write mask range'),({'input':'inputs/aux-initial-5.bin','width':1},'auxiliary input extent')):
            with self.subTest(change=change),tempfile.TemporaryDirectory() as tmp:
                case=json.loads(json.dumps(original))
                if 'width' in change:case['width']=change['width']
                else:case['auxiliary_target'].update(change)
                result=self.invoke(Path(tmp),case)
                self.assertEqual(result.returncode,2,result.stderr);self.assertIn(message,result.stderr)
                self.assertFalse((Path(tmp)/'output.bin').exists())

    def test_auxiliary_attachment_contract(self):
        original=json.loads((RUN/'dual-output.json').read_text())
        for target in ({'index':2,'format':'rgba16float'},{'index':1,'format':'rgba8unorm'}):
            with self.subTest(target=target),tempfile.TemporaryDirectory() as tmp:
                result=self.invoke(Path(tmp),dict(original,auxiliary_target=target))
                self.assertEqual(result.returncode,2);self.assertIn('CPU auxiliary target requires',result.stderr)
                self.assertFalse((Path(tmp)/'output.bin').exists())
        import struct
        expected=bytes([255,0,0,255])*512+struct.pack('<4e',-2,0.5,4,1)*512
        for name in ('dual-output','dual-output-blend'):
            self.assertEqual((RUN/(name+'.bin')).read_bytes(),expected)

    def test_missing_entry_wrong_stage_and_missing_buffer_are_errors(self):
        original = json.loads((RUN/'integer-branch-guard.json').read_text())
        vertex_air = json.loads((RUN/'solid-red.json').read_text())['vertex_air']
        for change, diagnostic in (({'entry': 'missing_entry'}, 'not found'),
                                   ({'entry': 'fullscreen', 'entry_air': vertex_air}, 'not the requested stage'),
                                   ({'buffers': []}, 'missing buffer')):
            with self.subTest(change=change), tempfile.TemporaryDirectory() as tmp:
                result = self.invoke(Path(tmp), dict(original, **change))
                self.assertEqual(result.returncode, 2, result.stderr)
                self.assertIn(diagnostic, result.stderr)
                self.assertFalse((Path(tmp)/'output.bin').exists())

    def test_malformed_air_is_an_error(self):
        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp); (root/'bad.air').write_bytes(b'not bitcode')
            case = json.loads((RUN/'integer-branch-guard.json').read_text())
            # A relative path from the corpus is accepted by the test harness;
            # this test exercises the parser rather than corpus integrity checking.
            case['entry_air'] = os.path.relpath(root/'bad.air', CORPUS)
            result = self.invoke(root, case)
            self.assertEqual(result.returncode, 2, result.stderr)
            self.assertIn('bitcode parse failed', result.stderr)

    @unittest.skipUnless(METAL, 'set BIGSURF_METAL_BIN for the unsupported-feature fixture')
    def test_unused_constexpr_sampler_does_not_reject_vertex_entry(self):
        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp)
            source = root/'mixed.metal'
            source.write_text('''#include <metal_stdlib>
using namespace metal;
struct V { float4 position [[position]]; };
vertex V no_sample(uint i [[vertex_id]]) {
    const float2 positions[3] = {float2(-1,-1), float2(3,-1), float2(-1,3)};
    return V{float4(positions[i], 0, 1)};
}
fragment float4 sampling(texture2d<float> image [[texture(0)]]) {
    constexpr sampler s(coord::normalized, filter::nearest);
    return image.sample(s, float2(0.5));
}
''')
            build = subprocess.run([METAL/'metal', '-std=metal3.0', '-mmacosx-version-min=14.4',
                                    '-c', source, '-o', root/'mixed.air'], capture_output=True, text=True, timeout=60)
            self.assertEqual(build.returncode, 0, build.stderr)
            case = json.loads((RUN/'solid-red.json').read_text())
            case['vertex'] = 'no_sample'
            case['vertex_air'] = os.path.relpath(root/'mixed.air', CORPUS)
            result = self.invoke(root, case)
            self.assertEqual(result.returncode, 0, result.stderr)
            self.assertEqual((root/'output.bin').read_bytes(), (CORPUS/case['expected']).read_bytes())

    @unittest.skipUnless(METAL, 'set BIGSURF_METAL_BIN for framebuffer-input fixtures')
    def test_framebuffer_inputs_and_missing_attachment_contract(self):
        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp)
            source = root/'fetch.metal'
            source.write_text("""#include <metal_stdlib>
using namespace metal;
fragment float4 unused_color(float4 previous [[color(0)]]) {
    return float4(1, 0, 0, 1);
}
fragment float4 live_color(float4 previous [[color(0)]]) {
    return previous;
}
fragment half4 half_color(half4 previous [[color(0)]]) { return previous; }
fragment float4 missing_color(float4 previous [[color(1)]]) {
    return previous;
}
""")
            build = subprocess.run([METAL/'metal', '-std=metal3.0', '-mmacosx-version-min=14.4',
                                    '-c', source, '-o', root/'fetch.air'], capture_output=True, text=True, timeout=60)
            self.assertEqual(build.returncode, 0, build.stderr)
            case = json.loads((RUN/'solid-red.json').read_text())
            case['fragment_air'] = os.path.relpath(root/'fetch.air', CORPUS)
            case['fragment'] = 'unused_color'
            result = self.invoke(root, case)
            self.assertEqual(result.returncode, 0, result.stderr)
            self.assertEqual((root/'output.bin').read_bytes(), (CORPUS/case['expected']).read_bytes())
            (root/'output.bin').unlink()
            case['fragment'] = 'live_color'
            result = self.invoke(root, case)
            self.assertEqual(result.returncode, 0, result.stderr)
            self.assertEqual((root/'output.bin').read_bytes(), bytes(case['width']*case['height']*4))
            (root/'output.bin').unlink()
            case['fragment']='half_color'
            result=self.invoke(root,case)
            self.assertEqual(result.returncode,0,result.stderr)
            self.assertEqual((root/'output.bin').read_bytes(),bytes(case['width']*case['height']*4))
            (root/'output.bin').unlink()
            case['fragment'] = 'missing_color'
            result = self.invoke(root, case)
            self.assertEqual(result.returncode, 2, result.stderr)
            self.assertIn('CPU framebuffer fetch requires attachment zero', result.stderr)
            self.assertFalse((root/'output.bin').exists())
            import struct
            saved=struct.pack('<4e',0.25,0.5,0.75,1)*(case['width']*case['height'])
            (root/'aux.bin').write_bytes(saved)
            case['auxiliary_target']=dict(index=1,format='rgba16float',write_mask=0,input=os.path.relpath(root/'aux.bin',CORPUS))
            result=self.invoke(root,case)
            self.assertEqual(result.returncode,0,result.stderr)
            self.assertEqual((root/'output.bin').read_bytes(),bytes([64,128,191,255])*(case['width']*case['height'])+saved)

    @unittest.skipUnless(METAL, 'set BIGSURF_METAL_BIN for the unsupported-feature fixture')
    def test_unsupported_constexpr_comparison_is_explicit(self):
        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp)
            source = root/'unsupported.metal'
            source.write_text('''#include <metal_stdlib>
using namespace metal;
fragment float4 constexpr_sample(texture2d<float> image [[texture(0)]]) {
    constexpr sampler s(coord::normalized, filter::nearest, compare_func::less);
    return image.sample(s, float2(0.5));
}
''')
            build = subprocess.run([METAL/'metal', '-std=metal3.0', '-mmacosx-version-min=14.4',
                                    '-c', source, '-o', root/'unsupported.air'], capture_output=True, text=True, timeout=60)
            self.assertEqual(build.returncode, 0, build.stderr)
            case = json.loads((RUN/'solid-red.json').read_text())
            case['texture'] = json.loads((RUN/'constexpr-edge.json').read_text())['texture']
            case['fragment'] = 'constexpr_sample'
            case['fragment_air'] = os.path.relpath(root/'unsupported.air', CORPUS)
            result = self.invoke(root, case)
            self.assertEqual(result.returncode, 2, result.stderr)
            self.assertIn('constexpr sampler comparison unsupported', result.stderr)
            self.assertFalse((root/'output.bin').exists())


if __name__ == '__main__':
    unittest.main()
