"""Reconstruct clipped derivatives from independently captured quad inputs."""
import json
import os
from pathlib import Path
import struct
import unittest

ROOT=os.environ.get('BIGSURF_QUAD_PROFILE_EVIDENCE')

@unittest.skipUnless(ROOT,'set quad profile evidence root')
class ClippedHelpers(unittest.TestCase):
    def test_all_covered_derivatives_follow_half_inputs(self):
        root=Path(ROOT);base=root/'quad-clipped-helpers'
        report=json.loads((base/'intel-results.json').read_text())
        self.assertEqual(len(report['runs']),6)
        self.assertTrue(all(r['exit']==0 and r['bytes']==256*128*8 for r in report['runs']))
        for plane,covered,differences in [('clip-near',8017,115),('clip-far',9254,154)]:
            identity=list(struct.iter_unpack('<4e',(root/'quad-clipped-identity'/plane/'native.rgba16').read_bytes()))
            data={};raw={}
            for backend in ['native','intel']:
                raw[backend]={p:(base/(plane+'-'+p)/('native.rgba16' if backend=='native' else 'intel/ca-perspective-38.rgba16')).read_bytes() for p in ['quad_x','quad_y','dxdy']}
                self.assertTrue(all(len(b)==256*128*8 for b in raw[backend].values()))
                data[backend]={p:list(struct.iter_unpack('<4e',b)) for p,b in raw[backend].items()}
                old=root/'quad-geometry-controls'/plane/('native.rgba16' if backend=='native' else 'intel-clip-v2/ca-perspective-38.rgba16')
                self.assertEqual(raw[backend]['dxdy'],old.read_bytes())
            self.assertEqual(raw['native']['quad_x'],raw['intel']['quad_x'])
            count=diff=0
            for i,ids in enumerate(identity):
                if ids==(0,0,0,1):continue
                count+=1
                for backend in data:
                    u,v=data[backend]['quad_x'][i],data[backend]['quad_y'][i]
                    dx=lambda q:q[0]-q[1] if i%256&1 else q[1]-q[0]
                    dy=lambda q:q[0]-q[2] if i//256&1 else q[2]-q[0]
                    expected=struct.pack('<4e',dx(u),dx(v),dy(u),dy(v))
                    self.assertEqual(expected,raw[backend]['dxdy'][i*8:i*8+8],(plane,backend,i%256,i//256))
                diff+=raw['native']['dxdy'][i*8:i*8+8]!=raw['intel']['dxdy'][i*8:i*8+8]
            self.assertEqual((count,diff),(covered,differences))

    def test_half_inputs_match_truncated_float_interpolation(self):
        root=Path(ROOT);base=root/'quad-clipped-float-y'
        report=json.loads((base/'intel-results.json').read_text())
        self.assertEqual(len(report['runs']),2)
        self.assertTrue(all(r['exit']==0 for r in report['runs']))
        for plane,covered in [('clip-near',8017),('clip-far',9254)]:
            identity=list(struct.iter_unpack('<4e',(root/'quad-clipped-identity'/plane/'native.rgba16').read_bytes()))
            for backend in ['native','intel']:
                suffix='native.rgba16' if backend=='native' else 'intel/ca-perspective-38.rgba16'
                floats=list(struct.iter_unpack('<4e',(base/plane/suffix).read_bytes()))
                halves=list(struct.iter_unpack('<4e',(root/'quad-clipped-helpers'/(plane+'-quad_y')/suffix).read_bytes()))
                count=0
                for i,ids in enumerate(identity):
                    if ids==(0,0,0,1):continue
                    encoded=bytes(map(int,floats[i]));value=struct.unpack('<f',encoded)[0]
                    bits=struct.unpack('<H',struct.pack('<e',value))[0]
                    nearest=struct.unpack('<e',struct.pack('<H',bits))[0]
                    if abs(nearest)>abs(value):bits-=1
                    truncated=struct.unpack('<e',struct.pack('<H',bits))[0]
                    self.assertEqual(truncated,halves[i][0],(plane,backend,i%256,i//256))
                    count+=1
                self.assertEqual(count,covered)

    def test_cyclic_index_order_preserves_native_float_interpolation(self):
        root=Path(ROOT);base=root/'quad-clipped-order'
        rows=json.loads((base/'native-results.json').read_text())
        self.assertEqual(len(rows),4)
        for row in rows:
            self.assertEqual(row['exit'],0)
            plane,rotation=row['id'].rsplit('-rotate-',1);rotation=int(rotation)
            original=root/'quad-clipped-float-y'/plane;rotated=base/row['id']
            before=(original/'assets/draw-0038-index-0.bin').read_bytes()
            after=(rotated/'assets/draw-0038-index-0.bin').read_bytes()
            self.assertEqual(before[108:],after[108:])
            for offset in range(0,108,6):
                tri=struct.unpack_from('<3H',before,offset)
                self.assertEqual(struct.unpack_from('<3H',after,offset),tri[rotation:]+tri[:rotation])
            self.assertEqual((original/'native.rgba16').read_bytes(),(rotated/'native.rgba16').read_bytes())

    def test_reflected_float_domain_uses_measured_identity(self):
        root=Path(ROOT)
        expected={'clip-near-x':5756,'clip-near-y':7937,'clip-near-xy':5747,
                  'clip-far-x':3081,'clip-far-y':8917,'clip-far-xy':3072}
        for name,count in expected.items():
            identity=list(struct.iter_unpack('<4e',(root/'quad-clipped-mirror-identity'/name/'native.rgba16').read_bytes()))
            values=list(struct.iter_unpack('<4e',(root/'quad-clipped-mirror'/name/'native.rgba16').read_bytes()))
            mask=[v!=(0,0,0,1) for v in identity]
            self.assertEqual(mask,[v!=(0,0,0,1) for v in values])
            self.assertEqual(sum(mask),count)
            for i,covered in enumerate(mask):
                if covered:self.assertTrue(20<=i%256<166 and 19<=i//256<119)

    def test_native_basis_reconstructs_isolated_triangle(self):
        root=Path(ROOT);base=root/'quad-clipped-basis'
        def read(path):
            return [None if v==(0,0,0,1) else struct.unpack('<f',bytes(map(int,v)))[0] for v in struct.iter_unpack('<4e',path.read_bytes())]
        rows=json.loads((base/'native-results.json').read_text())
        self.assertEqual(len(rows),32);self.assertTrue(all(v['exit']==0 for v in rows))
        for row in rows:
            if row['mode']!='original':continue
            stem=row['id'].removesuffix('-original');original=read(base/row['id']/'native.rgba16')
            weights=[read(base/(stem+'-basis'+str(j))/'native.rgba16') for j in range(3)]
            vertices=(base/row['id']/'assets/draw-0038-vertex-1.bin').read_bytes()
            uv=[struct.unpack_from('<f',vertices,idx*48+20)[0] for idx in row['indices']]
            full=root/'quad-clipped-float-y'/row['plane'] if row['axis']=='none' else root/'quad-clipped-mirror'/(row['plane']+'-'+row['axis'])
            full=read(full/'native.rgba16')
            for i,value in enumerate(original):
                self.assertTrue(all((w[i] is None)==(value is None) for w in weights))
                if value is None:continue
                self.assertEqual(value,full[i])
                self.assertLess(abs(sum(w[i] for w in weights)-1),2e-6)
                self.assertLess(abs(sum(w[i]*v for w,v in zip(weights,uv))-value),2e-6)

    def test_biased_identity_distinguishes_clear_color_collision(self):
        root=Path(ROOT);collisions=[]
        for plane in ['clip-near','clip-far']:
            for axis in ['positive','negative']:
                name=plane+'-'+axis;base=root/'quad-clipped-shear'/name
                old=list(struct.iter_unpack('<4e',(base/'identity.rgba16').read_bytes()))
                values=list(struct.iter_unpack('<4e',(base/'native.rgba16').read_bytes()))
                biased=list(struct.iter_unpack('<4e',(root/'quad-clipped-shear-biased'/name/'native.rgba16').read_bytes()))
                self.assertEqual([v[0]>0 for v in biased],[v!=(0,0,0,1) for v in values])
                for i,v in enumerate(biased):
                    if v[0]<=0:continue
                    self.assertEqual(tuple(x-1 for x in v),old[i])
                    self.assertTrue(20<=i%256<166 and 19<=i//256<119)
                    if old[i]==(0,0,0,1):collisions.append((name,i%256,i//256))
        self.assertEqual(collisions,[('clip-far-negative',23,103)])

    def test_depth_swap_preserves_geometry_and_coverage(self):
        root=Path(ROOT);base=root/'quad-clipped-depth-swap'
        commands=json.loads((base/'commands.json').read_text())
        self.assertEqual(len(commands),8);self.assertTrue(all(r['exit']==0 for r in commands))
        for plane in ['clip-near','clip-far']:
            for variant in ['original','shear-negative']:
                target=base/(plane+'-'+variant)
                source=root/'quad-clipped-float-y'/plane if variant=='original' else root/'quad-clipped-shear'/(plane+'-negative')
                old=struct.unpack('<16f',(source/'assets/draw-0038-vertex-2.bin').read_bytes()[:64])
                new=struct.unpack('<16f',(target/'assets/draw-0038-vertex-2.bin').read_bytes()[:64])
                for i in range(16):
                    expected=old[i] if i%4!=2 else struct.unpack('<f',struct.pack('<f',old[i+1]-old[i]))[0]
                    self.assertEqual(new[i],expected)
                identity=list(struct.iter_unpack('<4e',(target/'identity.rgba16').read_bytes()))
                before=list(struct.iter_unpack('<4e',(source/'native.rgba16').read_bytes()))
                after=list(struct.iter_unpack('<4e',(target/'native.rgba16').read_bytes()))
                mask=[v[0]>0 for v in identity]
                self.assertEqual(mask,[v!=(0,0,0,1) for v in before])
                self.assertEqual(mask,[v!=(0,0,0,1) for v in after])
                for i,covered in enumerate(mask):
                    if not covered:continue
                    a=struct.unpack('<f',bytes(map(int,before[i])))[0]
                    b=struct.unpack('<f',bytes(map(int,after[i])))[0]
                    self.assertLess(abs(a-b),2e-6)

    def test_unit_w_controls_preserve_projected_input_geometry(self):
        root=Path(ROOT);base=root/'quad-clipped-unit-w'
        commands=json.loads((base/'commands.json').read_text())
        self.assertEqual(len(commands),8);self.assertTrue(all(r['exit']==0 for r in commands))
        for plane in ['clip-near','clip-far']:
            for variant in ['original','shear-negative']:
                target=base/(plane+'-'+variant)
                source=root/'quad-clipped-float-y'/plane if variant=='original' else root/'quad-clipped-shear'/(plane+'-negative')
                indices=struct.unpack('<54H',(source/'assets/draw-0038-index-0.bin').read_bytes()[:108])
                old=(source/'assets/draw-0038-vertex-1.bin').read_bytes()
                new=(target/'assets/draw-0038-vertex-1.bin').read_bytes()
                for idx in set(indices):
                    before=struct.unpack_from('<4f',old,idx*48)
                    after=struct.unpack_from('<4f',new,idx*48)
                    self.assertEqual(after[3],1.)
                    self.assertEqual(after,tuple(struct.unpack('<f',struct.pack('<f',v/before[3]))[0] for v in before))
                    self.assertEqual(old[idx*48+16:idx*48+48],new[idx*48+16:idx*48+48])
                identity=list(struct.iter_unpack('<4e',(target/'identity.rgba16').read_bytes()))
                values=list(struct.iter_unpack('<4e',(target/'native.rgba16').read_bytes()))
                mask=[v[0]>0 for v in identity]
                self.assertEqual(mask,[v!=(0,0,0,1) for v in values])
                self.assertGreater(sum(mask),0)

    def test_uniform_homogeneous_scaling_is_byte_invariant(self):
        root=Path(ROOT);base=root/'quad-clipped-uniform-w'
        commands=json.loads((base/'commands.json').read_text())
        self.assertEqual(len(commands),8);self.assertTrue(all(r['exit']==0 for r in commands))
        for plane in ['clip-near','clip-far']:
            source=root/'quad-clipped-float-y'/plane
            original_ids=list(struct.iter_unpack('<4e',(root/'quad-clipped-identity'/plane/'native.rgba16').read_bytes()))
            for suffix,factor in [('half',.5),('double',2.)]:
                target=base/(plane+'-'+suffix)
                self.assertEqual((target/'native.rgba16').read_bytes(),(source/'native.rgba16').read_bytes())
                ids=list(struct.iter_unpack('<4e',(target/'identity.rgba16').read_bytes()))
                for original,biased in zip(original_ids,ids):
                    covered=original!=(0,0,0,1)
                    self.assertEqual(biased[0]>0,covered)
                    if covered:self.assertEqual(tuple(v-1 for v in biased),original)
                indices=struct.unpack('<54H',(source/'assets/draw-0038-index-0.bin').read_bytes()[:108])
                old=(source/'assets/draw-0038-vertex-1.bin').read_bytes()
                expected=bytearray(old)
                for idx in set(indices):
                    values=struct.unpack_from('<4f',old,idx*48)
                    struct.pack_into('<4f',expected,idx*48,*[v*factor for v in values])
                for sub in ['assets','capture']:
                    self.assertEqual((target/sub/'draw-0038-vertex-1.bin').read_bytes(),bytes(expected))
                    self.assertEqual((target/sub/'draw-0038-vertex-2.bin').read_bytes(),(source/sub/'draw-0038-vertex-2.bin').read_bytes())

    def test_constant_w_half_and_two_match_unit_w(self):
        root=Path(ROOT);base=root/'quad-clipped-constant-w'
        commands=json.loads((base/'commands.json').read_text())
        self.assertEqual(len(commands),8);self.assertTrue(all(r['exit']==0 for r in commands))
        for plane in ['clip-near','clip-far']:
            source=root/'quad-clipped-unit-w'/(plane+'-original')
            for suffix,factor in [('half',.5),('double',2.)]:
                target=base/(plane+'-'+suffix)
                for name in ['native.rgba16','identity.rgba16']:
                    self.assertEqual((target/name).read_bytes(),(source/name).read_bytes())
                indices=struct.unpack('<54H',(source/'assets/draw-0038-index-0.bin').read_bytes()[:108])
                expected=bytearray((source/'assets/draw-0038-vertex-1.bin').read_bytes())
                for idx in set(indices):
                    values=struct.unpack_from('<4f',expected,idx*48)
                    self.assertEqual(values[3],1.)
                    struct.pack_into('<4f',expected,idx*48,*[v*factor for v in values])
                for sub in ['assets','capture']:
                    self.assertEqual((target/sub/'draw-0038-vertex-1.bin').read_bytes(),bytes(expected))
                    self.assertEqual((target/sub/'draw-0038-vertex-2.bin').read_bytes(),(source/sub/'draw-0038-vertex-2.bin').read_bytes())

    def test_relative_w_controls_preserve_inputs_and_coverage(self):
        root=Path(ROOT);base=root/'quad-clipped-relative-w'
        commands=json.loads((base/'commands.json').read_text())
        self.assertEqual(len(commands),12)
        self.assertTrue(all(r['exit']==0 for r in commands))
        for plane in ('clip-near','clip-far'):
            source=root/'quad-clipped-float-y'/plane
            original_ids=list(struct.iter_unpack('<4e',(root/'quad-clipped-identity'/plane/'native.rgba16').read_bytes()))
            old=(source/'assets/draw-0038-vertex-1.bin').read_bytes()
            indices=struct.unpack('<54H',(source/'assets/draw-0038-index-0.bin').read_bytes()[:108])
            for alpha in (.25,.5,.75):
                target=base/(plane+'-alpha-'+str(alpha));expected=bytearray(old)
                for idx in set(indices):
                    before=struct.unpack_from('<4f',old,idx*48)
                    struct.pack_into('<4f',expected,idx*48,*[v*before[3]**(-alpha) for v in before])
                    after=struct.unpack_from('<4f',expected,idx*48)
                    # Each stored coordinate rounds once to binary32; bound the ratio error.
                    for k in range(3):
                        ratio=before[k]/before[3]
                        self.assertLessEqual(abs(ratio-after[k]/after[3]),abs(ratio)*2**-23/(1-2**-24))
                for sub in ('assets','capture'):
                    self.assertEqual((target/sub/'draw-0038-vertex-1.bin').read_bytes(),bytes(expected))
                    self.assertEqual((target/sub/'draw-0038-vertex-2.bin').read_bytes(),(source/sub/'draw-0038-vertex-2.bin').read_bytes())
                ids=list(struct.iter_unpack('<4e',(target/'identity.rgba16').read_bytes()))
                self.assertEqual(len(ids),len(original_ids))
                for original,biased in zip(original_ids,ids):
                    covered=original!=(0,0,0,1)
                    self.assertEqual(biased[0]>0,covered)
                    if covered:self.assertEqual(tuple(v-1 for v in biased),original)

if __name__=='__main__':unittest.main()
