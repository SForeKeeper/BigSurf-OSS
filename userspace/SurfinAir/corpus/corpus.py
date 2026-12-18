#!/usr/bin/env python3
"""Build a private AIR corpus and execute its declared native Metal reference cases."""
import argparse
import hashlib
import json
import math
import os
import plistlib
from pathlib import Path
import shutil
import struct
import subprocess
import runpy
compare = runpy.run_path(str(Path(__file__).resolve().parent/'compare.py'))['compare']
import sys

HERE = Path(__file__).resolve().parent
ROOT = HERE.parents[2]
SYSTEM_LIBS = {
    'SkyLight': Path('/System/Library/PrivateFrameworks/SkyLight.framework/Versions/A/Resources/SkyLightShaders.air64.metallib'),
    'CoreDisplay': Path('/System/Library/Frameworks/CoreDisplay.framework/Versions/A/Resources/default.metallib'),
    'QuartzCore': Path('/System/Library/Frameworks/QuartzCore.framework/Versions/A/Resources/default.metallib'),
}


def sha(data):
    return hashlib.sha256(data).hexdigest()


def save_json(path, obj):
    path.write_text(json.dumps(obj, indent=2, sort_keys=True) + '\n')


def span(data, offset, size):
    if offset < 0 or size < 0 or offset + size > len(data):
        raise ValueError('metallib span outside container')
    return data[offset:offset + size]


def air_slices(data):
    """Recognize thin MTLB and 32-bit Mach universal AIR slices; skip native GPU slices."""
    if data[:4] == b'MTLB':
        return [('thin', data)]
    if data[:4] != b'\xca\xfe\xba\xbe':
        raise ValueError('unsupported library container')
    count, = struct.unpack('>I', span(data, 4, 4))
    span(data, 8, count * 20)
    result = []
    for i in range(count):
        cpu, subtype, offset, size, _ = struct.unpack('>5I', span(data, 8 + i * 20, 20))
        if cpu == 0x01000017:  # AIR64; the remaining slices contain device binaries.
            result.append((f'air64-{subtype}', span(data, offset, size)))
    if not result:
        raise ValueError('no AIR64 slice')
    return result


def parse_metallib(data):
    """Read MTLB function records without executing or importing reference-repository code."""
    if span(data, 0, 4) != b'MTLB':
        raise ValueError('not MTLB')
    size, flo, fls, pmo, pms, pro, prs, bco, bcs = struct.unpack('<9Q', span(data, 16, 72))
    if size != len(data):
        raise ValueError('MTLB size mismatch')
    for offset, length in ((flo, fls), (pmo, pms), (pro, prs), (bco, bcs)):
        span(data, offset, length)
    count, = struct.unpack('<I', span(data, flo, 4))
    offset = flo + 4
    functions = []
    for _ in range(count):
        length, = struct.unpack('<I', span(data, offset, 4))
        entry = span(data, offset, length)
        if length < 8:
            raise ValueError('short function record')
        cursor, tags = 4, {}
        while True:
            tag = span(entry, cursor, 4); cursor += 4
            if tag == b'ENDT':
                break
            n, = struct.unpack('<H', span(entry, cursor, 2)); cursor += 2
            tags[tag] = span(entry, cursor, n); cursor += n
        name = tags[b'NAME'].rstrip(b'\0').decode('utf-8')
        _, _, bc_offset = struct.unpack('<3Q', tags[b'OFFT'])
        bc_size, = struct.unpack('<Q', tags[b'MDSZ'])
        blob = span(span(data, bco, bcs), bc_offset, bc_size)
        digest = sha(blob)
        if tags[b'HASH'].hex() != digest:
            raise ValueError(f'AIR HASH mismatch: {name}')
        versions = struct.unpack('<4H', tags[b'VERS'])
        functions.append({'name': name, 'stage': {0: 'vertex', 1: 'fragment', 2: 'kernel'}.get(tags[b'TYPE'][0], 'other'),
                          'air_version': list(versions[:2]), 'language_version': list(versions[2:]),
                          'sha256': digest, 'bytes': len(blob), 'blob': blob})
        offset += length
    return functions


def build_cases(out, semantics=False):
    cases = []

    def blob(name, data):
        path = 'inputs/' + name + '.bin'
        (out / path).write_bytes(data)
        return path

    def pack(fmt, values):
        return struct.pack('<' + fmt * len(values), *values)

    def compute(name, entry, inputs, output_slot, expected, threads, group, constants=None, library='fixtures', features=None, **extra):
        buffers = [{'slot': slot, 'input': blob(f'{name}-{slot}', data), 'offset': 0}
                   for slot, data in inputs.items()]
        expected_path = blob(name + '-expected', expected)
        cases.append(dict(id=name, kind='compute', library=f'libraries/{library}.metallib', entry=entry,
                          buffers=buffers, output_slot=output_slot, threads=threads, group=group,
                          constants=constants or {}, expected=expected_path, comparison='exact_bytes',
                          features=features or [], oracle='independent host calculation', **extra))

    uints = [0, 1, 2, 3, 7, 8, 31, 32, 255, 256, 65535, 0x7fffffff, 0x80000000, 0xfffffffe, 0xffffffff, 19]
    initial = pack('I', [0xdeadbeef] * 20)
    expected = [(((x << 3) ^ 0x55) if x & 1 else x + 7) & 0xffffffff for x in uints] + [0xdeadbeef] * 4
    compute('integer-branch-guard', 'integer_branch', {0: pack('I', uints), 1: initial, 2: pack('I', [16])},
            1, pack('I', expected), 20, 20, features=['u32-wrap', 'branch', 'device-buffer', 'constant-buffer', 'bounds-guard'])
    # GPU D4a: nullptr device pointers (phi and select with null, pointer comparisons), as Setup Assistant's textFragment.
    w, h = 4, 3
    cells = [(k * 37 + 5) % 11 for k in range(w * h)]          # some cells are 0
    table = [w, h] + [2 + w * h + k for k in range(w * h)] + cells
    coords = [(0, 0), (1, 0), (3, 2), (2, 1), (-1, 0), (0, -1), (4, 0), (0, 3), (1, 2), (2, 2), (3, 0), (-2, 1),
              (5, 5), (2, 0), (1, 1), (3, 1)]
    nullcheck = []
    for x, y in coords:
        inside = 0 <= x < w and 0 <= y < h
        r = -1 if not inside else (-2 if cells[x + y * w] == 0 else cells[x + y * w])
        nullcheck += [r, 1 if (x & 1) or not inside else 0]
    compute('null-device-pointer', 'null_device_pointer', {0: pack('i', table), 1: bytes(8 * len(coords)),
            2: pack('i', [v for xy in coords for v in xy])}, 1, pack('i', nullcheck), len(coords), len(coords),
            features=['null-pointer', 'pointer-phi', 'pointer-select', 'pointer-compare', 'device-buffer'])
    for scale in (0, 7):
        compute(f'function-constant-{scale}', 'specialize', {0: pack('I', uints), 1: bytes(64)}, 1,
                pack('I', [(x * scale + 1) & 0xffffffff for x in uints]), 16, 16, {'0': scale}, features=['function-constant', 'u32-wrap'])
    values = [-8.0, -1.5, -0.25, 0.0, 0.25, 1.0, 8.0, 32.0]
    compute('float-exact', 'float_exact', {0: pack('f', values), 1: bytes(32)}, 1,
            pack('f', [x * 2 + 0.5 for x in values]), 8, 8, features=['fp32-exact'])
    values = [-2.0, -0.0, 0.0, 1.0, 1.00048828125, 1.00146484375, 0.333251953125, 65504.0]
    rounded = [struct.unpack('<e', struct.pack('<e', x))[0] for x in values]
    compute('half-round', 'half_round', {0: pack('f', values), 1: bytes(32)}, 1,
            pack('f', rounded), 8, 8, features=['fp16-conversion', 'round-to-nearest-even', 'signed-zero'])
    values = list(range(32))
    compute('shared-reverse', 'shared_reverse', {0: pack('I', values), 1: bytes(128)}, 1,
            pack('I', values[::-1]), 32, 32, features=['threadgroup-memory', 'barrier'])
    compute('atomic-total', 'atomic_total', {0: bytes(4)}, 0, pack('I', [2016]), 64, 32,
            features=['device-atomic-add', 'relaxed-order'])
    compute('bigsurf-fill', 'bs_fill', {0: bytes(65536 * 4)}, 0,
            pack('I', [3 * i + 7 for i in range(65536)]), 65536, 64, library='probe', features=['existing-bigsurf-probe'])

    def render(name, library, vertex, fragment, expected, buffers=None, **extra):
        specs = [{'slot': slot, 'input': blob(f'{name}-{slot}', data), 'offset': 0} for slot, data in (buffers or {}).items()]
        cases.append(dict(id=name, kind='render', library=f'libraries/{library}.metallib', vertex=vertex, fragment=fragment,
                          width=extra.pop('width',64), height=extra.pop('height',8), format=extra.pop('format', 'rgba8unorm'), samples=1, blend=extra.pop('blend', False), cull='none',
                          topology='triangle', vertex_count=extra.pop('vertex_count', 3), buffers=specs, expected=blob(name+'-expected', expected),
                          comparison=extra.pop('comparison', 'exact_bytes'), oracle='analytic full coverage / nearest pixel mapping', **extra))

    for bits, fmt in [(8,'B'),(16,'H'),(32,'I')]:
        mask=(1<<bits)-1
        boundaries=[0,1,2,0x7f,0x80,0xff,0x100,0x7fff,0x8000,0xffff,0x10000,0x7fffffff,0x80000000,0xfffffffe,0xffffffff]
        values=[(boundaries[i] if i<len(boundaries) else i*2654435761+0x1020304)&mask for i in range(17*11*4)]
        expected=bytes((values[(y*17+x//4)*4+c]>>(8*(x%4)))&255 for y in range(11) for x in range(68) for c in range(4))
        name=f'texture-read-uint-{bits}'
        render(name,'fixtures','fullscreen','texture_read_uint_bytes',expected,width=68,height=11,
               textures=[dict(slot=3,width=17,height=11,format=f'rgba{bits}uint',input=blob(name+'-texels',pack(fmt,values)))],
               features=['unsigned-texture-read','all-channel-bits','integer-boundaries','odd-texture-extent','all-texels'])

    for kind,draws,mask in [('write',1,1),('fetch',1,1),('fetch',3,1),('fetch',3,0)]:
        name=f'scalar-target-{kind}-{draws}-mask{mask}'
        initial=[x%16+1 for y in range(8) for x in range(64)]
        prior=[v+(draws-1)*mask for v in initial]
        primary=bytes([255,0,0,255])*512 if kind=='write' else bytes(c for v in prior for c in [v,0,0,255])
        auxiliary=pack('e',[c for v in prior for c in ([.5,1,2,4] if kind=='write' else [v/8,1,2,4])])
        scalar=pack('f',[x%17-8 for y in range(8) for x in range(64)] if kind=='write' else [v+draws*mask for v in initial])
        render(name,'fixtures','fullscreen','scalar_target_'+kind,primary+auxiliary+scalar,draw_count=draws,
               auxiliary_target=dict(index=1,format='rgba16float'),
               scalar_target=dict(index=2,format='r32float',write_mask=mask,input=blob(name+'-initial',pack('f',initial))),
               features=['third-color-attachment','r32float','scalar-framebuffer-fetch','scalar-write-mask',kind])

    red = bytes([255, 0, 0, 255]) * (64 * 8)
    render('solid-red', 'fixtures', 'fullscreen', 'solid_red', red, features=['vertex-id', 'fragment-output'])
    derivatives=bytes(c for y in range(8) for x in range(64) for c in (y,x,x+y,255))
    for precision in ('float','half'):
        render('derivative-'+precision,'fixtures','fullscreen','derivative_'+precision,derivatives,features=['fine-derivatives','nonlinear-varying',precision])
    render('sparse-textures','fixtures','fullscreen','sparse_textures',bytes([255,128,0,255])*(64*8),
           textures=[dict(slot=3,width=1,height=1,format='bgra8unorm',input=blob('sparse-bgra',bytes([0,0,255,255]))),
                     dict(slot=9,width=2,height=1,format='rgba16float',input=blob('sparse-half',pack('e',[0,0,0,1,0,1,0,1])))],
           samplers=[dict(slot=0,filter='nearest',address='clamp-to-edge',normalized_coordinates=True),
                     dict(slot=1,filter='linear',address='clamp-to-edge',normalized_coordinates=True)],
           features=['sparse-textures','independent-samplers','bgra8','rgba16float','linear-filter'])
    # #938: texture and sampler arrays (Apple's Metal HUD samples tex[in.texture]); per-column, uniform and constant
    # indices. Three 1x1 textures at texture(2..4); a 2x1 half texture through nearest and linear samplers at sampler(0..1).
    elements = [(10, 20, 30, 255), (40, 50, 60, 255), (70, 80, 90, 255)]
    element_textures = [dict(slot=2 + k, width=1, height=1, format='rgba8unorm', input=blob(f'texture-array-{k}', bytes(c)))
                        for k, c in enumerate(elements)]
    nearest0 = [dict(slot=0, filter='nearest', address='clamp-to-edge', normalized_coordinates=True)]
    render('texture-array-varying', 'fixtures', 'fullscreen', 'texture_array_varying',
           bytes(v for y in range(8) for x in range(64) for v in elements[x % 3]), textures=element_textures, samplers=nearest0,
           features=['texture-array', 'dynamic-texture-index', 'per-pixel-index'])
    render('texture-array-uniform', 'fixtures', 'fullscreen', 'texture_array_uniform', bytes(elements[2]) * (64 * 8),
           buffers={0: pack('I', [2])}, textures=element_textures, samplers=nearest0,
           features=['texture-array', 'dynamic-texture-index', 'uniform-index', 'constant-buffer'])
    render('texture-array-constant', 'fixtures', 'fullscreen', 'texture_array_constant',
           bytes([elements[1][0], elements[2][1], elements[0][2], 255]) * (64 * 8), textures=element_textures, samplers=nearest0,
           features=['texture-array', 'constant-texture-index'])
    nearest_texel, linear_texel = [1.0, 0.5, 0.25, 1.0], [0.75, 0.375, 0.1875, 1.0]   # u = 0.625 on texels 0 and B
    render('sampler-array-varying', 'fixtures', 'fullscreen', 'sampler_array_varying',
           pack('e', [v for y in range(8) for x in range(64) for v in (linear_texel if x & 1 else nearest_texel)]), format='rgba16float',
           textures=[dict(slot=3, width=2, height=1, format='rgba16float', input=blob('sampler-array-texels', pack('e', [0, 0, 0, 1] + nearest_texel)))],
           samplers=[dict(slot=0, filter='nearest', address='clamp-to-edge', normalized_coordinates=True),
                     dict(slot=1, filter='linear', address='clamp-to-edge', normalized_coordinates=True)],
           features=['sampler-array', 'dynamic-sampler-index', 'per-pixel-index', 'linear-filter', 'rgba16float'])
    render('volume-texture','fixtures','fullscreen','volume_texture',bytes([255,0,0,255])*(64*8),
           textures=[dict(slot=3,width=1,height=1,type='3d',format='bgra8unorm',input=blob('volume-bgra',bytes([0,0,255,255])))],
           samplers=[dict(slot=1,filter='nearest',address='clamp-to-edge',normalized_coordinates=True)],features=['depth-one-3d-texture'])
    for draws, color in ((1, [0, 0, 255, 255]), (2, [0, 255, 0, 255])):
        render(f'framebuffer-read-{draws}', 'fixtures', 'fullscreen', 'framebuffer_rotate',
               bytes(color)*(64*8), clear_color=[1, 0, 0, 1], draw_count=draws,
               features=['framebuffer-fetch', 'coherent-attachment-read', 'multi-draw'] if draws == 2 else ['framebuffer-fetch', 'clear-read'])
    for fmt in ('rgba8unorm','bgra8unorm'):
        for draws in (1,2):
            initial=bytearray();expected=bytearray()
            for y in range(8):
                for x in range(64):
                    color=[x*3,y*29,255-x*2,(x+y)*3]
                    rotated=color[:3][draws:]+color[:3][:draws]+color[3:] if 8<=x<56 and 1<=y<7 else color[:]
                    if fmt=='bgra8unorm':color[0],color[2]=color[2],color[0];rotated[0],rotated[2]=rotated[2],rotated[0]
                    initial.extend(color);expected.extend(rotated)
            name=f'framebuffer-saved-{fmt}-{draws}'
            render(name,'fixtures','fullscreen','framebuffer_rotate',bytes(expected),format=fmt,
                   initial_target=blob(name+'-initial',bytes(initial)),draw_count=draws,scissor=[8,1,48,6],
                   features=['framebuffer-fetch','saved-target','scissor-preservation',fmt])
    # Integer oracle: 4x4 texels, half-weight ties and clamp edges on both axes.
    profile_texels=[[(x*53+y*97+c*31)%256 for c in range(4)] for y in range(4) for x in range(4)]
    profile_coordinates=[];profile_half=[];profile_float=[]
    for i in range(512):
        xn=(i*73)%3072-512;yn=(i*127)%3072-512
        profile_coordinates.extend([xn/2048,yn/2048])
        bx,rx=divmod(xn-256,512);by,ry=divmod(yn-256,512)
        wx=(rx+1)//2;wy=(ry+1)//2
        colors=[]
        for c in range(4):
            total=sum(profile_texels[max(0,min(3,by+y))*4+max(0,min(3,bx+x))][c]*(wx if x else 256-wx)*(wy if y else 256-wy) for y in (0,1) for x in (0,1))
            colors.append(((total+2048)//4096)/4080)
        profile_half.extend(colors)
        profile_float.extend(struct.pack('<f',colors[0]))
    for kind,expected in [('half',profile_half),('float',profile_float)]:
        name='unorm-profile-'+kind
        render(name,'fixtures','fullscreen','unorm_profile_'+kind,pack('e',expected),format='rgba16float',
               buffers={0:pack('f',profile_coordinates)},
               textures=[dict(slot=3,width=4,height=4,format='rgba8unorm',input=blob(name+'-texels',bytes(v for color in profile_texels for v in color)))],
               samplers=[dict(slot=0,filter='linear',address='clamp-to-edge',normalized_coordinates=True)],
               sampling_profile='apple-g13-2d-unorm4',features=['apple-g13-unorm-filter','integer-bilinear-oracle','clamp-edges','weight-ties','half-and-float-results'])
    # Saved-target source-over with separate half operations and final UNORM8 RNE.
    hround=lambda x:struct.unpack('<e',struct.pack('<e',x))[0]
    blend_values=[-65504,-2,-.5,hround(-.1),-0.,0,2**-24,struct.unpack('<e',struct.pack('<H',6149))[0],hround(.1),.5,hround(.8),1,1.5,2,65504]
    blend_colors=[[blend_values[(i+c*7+c*c)%len(blend_values)] for c in range(4)] for i in range(512)]
    blend_initial=bytes((i*37+c*53)%256 for i in range(512) for c in range(4))
    for fast in (False,True):
        for draws in (1,2,5):
            expected=bytearray(blend_initial)
            for i,color in enumerate(blend_colors):
                y,x=divmod(i,64)
                if not (1<=x<62 and 1<=y<7):continue
                color=[max(0,min(1,v)) for v in color]
                factor=hround(1-color[3])
                for _ in range(draws):
                    for c in range(4):
                        product=hround(expected[i*4+c]/255)*factor
                        expected[i*4+c]=max(0,min(255,round(hround(color[c]+(product if fast else hround(product)))*255)))
            name=('fast-half-blend-profile-' if fast else 'half-blend-profile-')+str(draws)
            render(name,'math_families' if fast else 'fixtures','fullscreen','blend_fast_half_grid' if fast else 'blend_half_grid',bytes(expected),buffers={0:pack('e',[v for color in blend_colors for v in color])},
                   vertex_library='libraries/fixtures.metallib',
                   blend=True,blend_state=dict(src_rgb='one',dst_rgb='one_minus_src_alpha',src_alpha='one',dst_alpha='one_minus_src_alpha',rgb_op='add',alpha_op='add'),
                   initial_target=blob(name+'-initial',blend_initial),draw_count=draws,scissor=[1,1,61,6],
                   blend_profile='apple-g13-half-source-over',features=['half-source-over','saved-target','coherent-repeated-draws','scissor-preservation','half-byte-boundary','source-clamp-range','fast-contraction' if fast else 'separate-half-operations'])
    half_saved=[0.0,-0.0,2**-24,-2**-24,1,-2,8,65504]
    for draws in (1,2,5):
        initial=[];expected=[]
        for y in range(8):
            for x in range(64):
                color=[half_saved[(x+y+c*3)%len(half_saved)] for c in range(4)];after=list(color)
                if 1<=x<62 and 1<=y<7:
                    for _ in range(draws):after=after[1:3]+after[:1]+after[3:]
                initial.extend(color);expected.extend(after)
        name=f'framebuffer-half-saved-{draws}'
        render(name,'fixtures','fullscreen','framebuffer_rotate',pack('e',expected),format='rgba16float',
               initial_target=blob(name+'-initial',pack('e',initial)),draw_count=draws,scissor=[1,1,61,6],
               features=['primary-half-framebuffer-fetch','saved-target','coherent-repeated-draws','scissor-preservation','signed-zero','subnormal','unclamped'])
    render('framebuffer-half-clear','fixtures','fullscreen','framebuffer_rotate',pack('e',[4,-2,.5,1])*512,
           format='rgba16float',clear_color=[.5,4,-2,1],features=['primary-half-framebuffer-fetch','clear-value','unclamped'])
    render('framebuffer-bgra-clear','fixtures','fullscreen','framebuffer_rotate',bytes([255,0,0,255])*512,
           format='bgra8unorm',clear_color=[1,0,0,1],features=['framebuffer-fetch','bgra8-clear-read'])
    render('framebuffer-primitive-order', 'fixtures', 'overlapping_triangles', 'framebuffer_ordered',
           bytes([0, 255, 0, 255])*(64*8), vertex_count=6, clear_color=[1, 0, 0, 1],
           features=['coherent-framebuffer-fetch', 'ordered-overlapping-primitives', 'flat-integer-varying'])
    for kind in ('plain','array'):
        layers=3 if kind=='array' else 1
        colors=[[(x)/16,layer/4,(x+layer)/32,(7-x+layer)/16] for layer in range(layers) for x in range(8)]
        source=blob('line-source-'+kind,pack('e',[v for color in colors for v in color]))
        for precision in ('float','half'):
            for filtering in ('nearest','linear'):
                coords=[];expected=[];points=[-.25,0,.0625,.125,.1875,.25,.375,.5,.625,.75,.875,.9375,1,1.25,-1,2]
                for y in range(8):
                    for x in range(64):
                        coordinate=(x%16-4+.5)/8 if filtering=='nearest' else points[x%16];layer=y%layers;coords.extend([coordinate,layer,0,0])
                        if filtering=='nearest':expected.extend(colors[layer*8+min(7,max(0,math.floor(coordinate*8)))])
                        else:
                            texel=coordinate*8-.5;lo=math.floor(texel);fraction=texel-lo
                            a=colors[layer*8+min(7,max(0,lo))];b=colors[layer*8+min(7,max(0,lo+1))]
                            expected.extend((1-fraction)*a[c]+fraction*b[c] for c in range(4))
                name=f'line-sample-{precision}-{kind}-{filtering}'
                render(name,'fixtures','fullscreen',f'line_sample_{precision}_{kind}',pack('e',expected),buffers={0:pack('f',coords)},format='rgba16float',
                       textures=[dict(slot=3,type='1d-array' if kind=='array' else '1d',width=8,height=1,layers=layers,format='rgba16float',input=source)],
                       samplers=[dict(slot=1,filter=filtering,address='clamp-to-edge',normalized_coordinates=True)],
                       features=['1d-texture','layer-selection','edge-clamp','spatial-filter',precision,kind,filtering])
    volume_inputs=[];volume_data=[]
    for level in range(4):
        width,height,depth=max(1,4>>level),max(1,4>>level),max(1,8>>level)
        colors=[[(x+1)/8,(y+1)/8,(z+1)/16,(x+2*y+3*z+level*8)/64] for z in range(depth) for y in range(height) for x in range(width)]
        volume_data.append((width,height,depth,colors));volume_inputs.append(blob(f'volume-source-{level}',pack('e',[v for color in colors for v in color])))
    for precision in ('float','half'):
        for filtering in ('nearest','linear'):
            for level in range(4):
                width,height,depth,colors=volume_data[level];coords=[];expected=[]
                points=[-.25,0,.125,.25,.5,.75,1,1.25]
                for y in range(8):
                    for x in range(64):
                        uvw=[((x%width)+.5)/width,((y%height)+.5)/height,(((x//4+y)%depth)+.5)/depth] if filtering=='nearest' else [points[x%8],points[y],points[x//8]]
                        coords.extend(uvw+[level])
                        if filtering=='nearest':
                            ix,iy,iz=[min(size-1,max(0,int(coord*size))) for coord,size in zip(uvw,[width,height,depth])]
                            expected.extend(colors[(iz*height+iy)*width+ix])
                        else:
                            texel=[coord*size-.5 for coord,size in zip(uvw,[width,height,depth])];lower=[math.floor(v) for v in texel];fraction=[v-i for v,i in zip(texel,lower)];value=[0]*4
                            for dz in range(2):
                                for dy in range(2):
                                    for dx in range(2):
                                        ix,iy,iz=[min(size-1,max(0,lo+offset)) for size,lo,offset in zip([width,height,depth],lower,[dx,dy,dz])]
                                        weight=math.prod(f if offset else 1-f for f,offset in zip(fraction,[dx,dy,dz]))
                                        for channel in range(4):value[channel]+=colors[(iz*height+iy)*width+ix][channel]*weight
                            expected.extend(value)
                name=f'volume-sample-{precision}-{filtering}-{level}'
                render(name,'fixtures','fullscreen',f'volume_sample_{precision}',pack('e',expected),buffers={0:pack('f',coords)},format='rgba16float',
                       textures=[dict(slot=3,type='3d',width=4,height=4,depth=8,format='rgba16float',input=volume_inputs[0],mip_inputs=volume_inputs[1:])],
                       samplers=[dict(slot=1,filter=filtering,mip_filter='nearest',min_lod=0,max_lod=3,address='clamp-to-edge',normalized_coordinates=True)],
                       features=['3d-texture','depth-slices','volume-mip-chain','edge-clamp','spatial-filter',precision,filtering])
    mip_colors=[[level/4,(3-level)/4,(level%2)/2,1] for level in range(4)]
    mip_inputs=[blob(f'mip-filter-source-{level}',pack('e',color)*(max(1,8>>level)*max(1,4>>level))) for level,color in enumerate(mip_colors)]
    lods=[-2,0,.25,.75,1,1.25,1.75,2,2.25,2.75,3,4,.125,1.125,2.125,2.875]
    for precision in ('float','half'):
        for mip in ('nearest','linear'):
            for mode in ('full','clamped','constexpr'):
                lo,hi=(1,2) if mode=='clamped' else (0,3)
                expected=[]
                for y in range(8):
                    for x in range(64):
                        lod=max(lo,min(hi,lods[x%16]));lower=int(lod);upper=min(3,lower+1);fraction=lod-lower
                        expected.extend(mip_colors[int(lod+.5)] if mip=='nearest' else [a*(1-fraction)+b*fraction for a,b in zip(mip_colors[lower],mip_colors[upper])])
                name=f'mip-filter-{precision}-{mip}-{mode}'
                sampler=[] if mode=='constexpr' else [dict(slot=1,filter='linear',mip_filter=mip,min_lod=lo,max_lod=hi,address='clamp-to-edge',normalized_coordinates=True)]
                fragment=f'mip_const_{precision}_{mip}' if mode=='constexpr' else f'mip_sample_{precision}'
                render(name,'fixtures','fullscreen',fragment,pack('e',expected),buffers={0:pack('f',lods)},format='rgba16float',
                       textures=[dict(slot=3,width=8,height=4,format='rgba16float',input=mip_inputs[0],mip_inputs=mip_inputs[1:])],samplers=sampler,
                       features=['mip-filter','explicit-lod','fractional-lod','lod-clamp','level-distinct-colors',precision,mip,mode])
    for fmt in ('rgba8unorm','rgba16float'):
        mip_inputs=[];mip_expected=[]
        for level in range(7):
            width,height=max(1,67>>level),max(1,17>>level)
            colors=[[(i*37+c*61+level*19)%256/255 if fmt=='rgba8unorm' else ((i*3+c)%65-32)/8+level*8 for c in range(4)] for i in range(width*height)]
            source=bytes(round(v*255) for color in colors for v in color) if fmt=='rgba8unorm' else pack('e',[v for color in colors for v in color])
            mip_inputs.append(blob(f'desktop-mips-{fmt}-{level}',source))
            mip_expected.append(pack('e',[v for color in colors for v in color]))
        for level in (0,1,2,6):
            name=f'desktop-read-mip-{fmt}-{level}'
            render(name,'QuartzCore-air64-13','fullscreen','read_surf_frag',mip_expected[level],buffers={0:pack('I',[level])},
                   vertex_library='libraries/fixtures.metallib',format='rgba16float',width=max(1,67>>level),height=max(1,17>>level),
                   textures=[dict(input=mip_inputs[0],mip_inputs=mip_inputs[1:],width=67,height=17,format=fmt,slot=0)],
                   features=['installed-desktop-function','explicit-mip-level','odd-base-extent','complete-mip-chain','level-distinct-data',fmt])
    for fmt in ('rgba8unorm','rgba16float'):
        colors=[[(i*37+c*61)%256/255 if fmt=='rgba8unorm' else ((i*3+c)%65-32)/8 for c in range(4)] for i in range(512)]
        source=bytes(round(v*255) for color in colors for v in color) if fmt=='rgba8unorm' else pack('e',[v for color in colors for v in color])
        expected=pack('e',[v for color in colors for v in color])
        name='desktop-read-surf-'+fmt
        render(name,'QuartzCore-air64-13','fullscreen','read_surf_frag',expected,buffers={0:pack('I',[0])},
               vertex_library='libraries/fixtures.metallib',format='rgba16float',
               textures=[dict(input=blob(name+'-source',source),width=64,height=8,format=fmt,slot=0)],
               features=['installed-desktop-function','six-operand-texture-read','read-sampler','cross-library-stage-linkage','base-mip',fmt])
    for fmt in ('rgba8unorm','rgba16float'):
        width,height=7,5
        half_values=[-0.0,0.0,2**-24,-2**-24,2**-14,1/3,1.0009765625,-2,8,65504,0.5]
        colors=[[((i*37+c*61)%256)/255 if fmt=='rgba8unorm' else half_values[(i*3+c)%len(half_values)] for c in range(4)] for i in range(width*height)]
        source=bytes(round(v*255) for color in colors for v in color) if fmt=='rgba8unorm' else pack('e',[v for color in colors for v in color])
        expected=pack('e',[v for y in range(8) for x in range(64) for v in colors[((y*5+x+2)%height)*width+(x*3+5)%width]])
        for precision in ('float','half'):
            for coord in ('uint','ushort'):
                name=f'texture-read-{precision}-{coord}-{fmt}'
                render(name,'fixtures','fullscreen',f'texture_read_{precision}_{coord}',expected,format='rgba16float',
                       textures=[dict(input=blob(name+'-source',source),width=width,height=height,format=fmt,slot=3)],
                       features=['texture-read','texture-dimensions','odd-texture-extent','all-texels','half-boundaries',coord,fmt])
    for precision in ('float','half'):
        def derivative_value(x,y):
            x=float(x);y=float(y);value=(x*x-y*y,x*(y-32))
            return tuple(struct.unpack('<e',struct.pack('<e',v))[0] for v in value) if precision=='half' else value
        for operation in ('derivatives','width'):
            expected=[]
            for y in range(8):
                for x in range(64):
                    left=derivative_value(x&~1,y);right=derivative_value((x&~1)+1,y)
                    top=derivative_value(x,y&~1);bottom=derivative_value(x,(y&~1)+1)
                    dx=[b-a for a,b in zip(left,right)];dy=[b-a for a,b in zip(top,bottom)]
                    expected.extend(dx+dy if operation=='derivatives' else [abs(dx[c])+abs(dy[c]) for c in range(2)]+[0,1])
            name='vector-'+operation+'-'+precision
            render(name,'fixtures','fullscreen',name.replace('-','_'),pack('e',expected),format='rgba16float',
                   features=['fine-quad-derivatives','vector-lane-independence','negative-derivatives','half-input-rounding-boundary',precision])
    for precision in ('float','half'):
        for mask,clipped in [(1,False),(2,False),(3,False),(3,True)]:
            expected=[]
            for y in range(8):
                for x in range(64):
                    sx=x^(mask&1);sy=y^((mask>>1)&1)
                    values=[3*sx+5*sy,sx*sx-sy*sy,0,1] if precision=='float' else [sx,sy,sx*sx-sy*sy,float(sx)*(sy-32)]
                    expected.extend([-2,3,4,5] if clipped and not (1<=x<62 and 1<=y<6) else values)
            name=f'quad-vector-{precision}-{mask}'+('-clipped' if clipped else '')
            extra={}
            if clipped:extra=dict(initial_target=blob(name+'-initial',pack('e',[-2,3,4,5])*512),scissor=[1,1,61,5])
            render(name,'fixtures','fullscreen','quad_vector_'+precision,pack('e',expected),format='rgba16float',
                   buffers={0:pack('H',[mask])},features=['quad-shuffle-xor','vector-lane-independence','helper-neighbors' if clipped else 'full-quad',precision],**extra)
    premult = dict(src_rgb='one', dst_rgb='one_minus_src_alpha', src_alpha='one', dst_alpha='one_minus_src_alpha', rgb_op='add', alpha_op='add')
    discarded=bytes(c for y in range(8) for x in range(64) for c in ([255,0,0,255] if x%4==3 else [0,255,0,255]))
    render('framebuffer-discard-order','fixtures','overlapping_triangles','framebuffer_discard',discarded,
           vertex_count=9,clear_color=[1,0,0,1],features=['framebuffer-fetch','discard','ordered-overlapping-primitives'])
    render('framebuffer-discard-all','fixtures','fullscreen','framebuffer_discard_all',bytes([23,71,193,127])*512,
           initial_target=blob('discard-all-initial',bytes([23,71,193,127])*512),draw_count=3,
           features=['framebuffer-fetch','discard-all','saved-target','multi-draw'])
    render('high-fragment-buffer','fixtures','fullscreen','high_buffer',bytes([255,0,0,255])*512,
           buffers={9:pack('f',[1,0,0,1])},features=['fragment-buffer-slot-9'])
    for mask in (0,5,15):
        original=[0.5,0.25,2,1];written=[-2,0.5,4,1]
        kept=[written[c] if mask&(1<<c) else original[c] for c in range(4)]
        primary=bytes(c for y in range(8) for x in range(64) for c in ([192,128,64,255] if x%2==0 else [159,128 if mask&2 else 64,0 if mask&1 else 159,255]))
        auxiliary=pack('e',[v for y in range(8) for x in range(64) for v in (original if x%2==0 else kept)])
        name=f'dual-fetch-mask-{mask}'
        render(name,'fixtures','fullscreen','dual_fetch',primary+auxiliary,format='bgra8unorm',draw_count=2,
               initial_target=blob(name+'-primary',bytes([192,128,64,255])*512),
               auxiliary_target=dict(index=1,format='rgba16float',write_mask=mask,input=blob(name+'-aux',pack('e',original)*512)),
               features=['multiple-framebuffer-fetch','bgra8','half-float-attachment','saved-target','write-mask','discard'])
    render('dual-output','fixtures','fullscreen','dual_output',
           bytes([255,0,0,255])*(64*8)+pack('e',[-2,0.5,4,1])*(64*8),
           auxiliary_target=dict(index=1,format='rgba16float'),features=['multiple-render-targets','half-float-attachment','out-of-unorm-range'])
    render('dual-output-blend','fixtures','fullscreen','dual_output',
           bytes([255,0,0,255])*(64*8)+pack('e',[-2,0.5,4,1])*(64*8),
           auxiliary_target=dict(index=1,format='rgba16float'),blend=True,draw_count=2,
           blend_state=dict(src_rgb='one',dst_rgb='one',src_alpha='one',dst_alpha='one',rgb_op='add',alpha_op='add'),
           features=['multiple-render-targets','independent-attachment-blend'])
    for mask in (0, 5, 15):
        before=[8, -4, 2, 0.25];written=[-2, 0.5, 4, 1]
        after=[written[i] if mask & (1<<i) else before[i] for i in range(4)]
        render(f'dual-output-preserve-{mask}','fixtures','fullscreen','dual_output',
               bytes([255,0,0,255])*512+pack('e',after)*512,
               auxiliary_target=dict(index=1,format='rgba16float',write_mask=mask,input=blob(f'aux-initial-{mask}',pack('e',before)*512)),
               features=['multiple-render-targets','auxiliary-load','attachment-write-mask'])
    for draws, color in ((1, [128, 0, 128, 255]), (2, [191, 0, 64, 255])):
        render(f'blend-premult-{draws}', 'fixtures', 'fullscreen', 'blend_half_red', bytes(color)*(64*8),
               blend=True, blend_state=premult, clear_color=[0, 0, 1, 1], draw_count=draws,
               comparison='rgba8_blend_rounding',
               features=['premultiplied-alpha-blend', 'overlapping-draws'])
    grid=[((x%16)/2048,1/16,3/8,(1632+(y*64+x)//16)/4096) for y in range(8) for x in range(64)]
    source=pack('e',[v for color in grid for v in color])
    # All inputs are exactly representable half values. The independent oracle
    # applies source-over in double precision, then rounds once to UNORM8.
    render('blend-half-grid-source','fixtures','fullscreen','blend_half_grid',
           bytes(round(v*255) for color in grid for v in color),buffers={0:source},
           features=['half-output','unorm-conversion','blend-source-control'])
    render('primary-half-grid','fixtures','fullscreen','blend_half_grid',source,
           buffers={0:source},format='rgba16float',features=['primary-half','exact-half-readback'])
    extended=pack('e',[-2,4,2**-24,-0.0])*512
    render('primary-half-range','fixtures','fullscreen','blend_half_grid',extended,
           buffers={0:extended},format='rgba16float',features=['primary-half','unclamped-range','subnormal','signed-zero'])
    saved=pack('e',[2,-1,0.25,0.5])*512
    expected=b''.join(source[i*8:(i+1)*8] if 8<=i%64<56 and 1<=i//64<7 else saved[i*8:(i+1)*8] for i in range(512))
    render('primary-half-saved','fixtures','fullscreen','blend_half_grid',expected,
           buffers={0:source},format='rgba16float',initial_target=blob('primary-half-initial',saved),scissor=[8,1,48,6],
           features=['primary-half','initial-target','scissor-preservation'])
    render('blend-half-grid','fixtures','fullscreen','blend_half_grid',
           bytes(v for r,g,b,a in grid for v in (round(r*255+179*(1-a)),round(g*255),round(b*255),255)),
           buffers={0:source},blend=True,blend_state=premult,
           initial_target=blob('blend-grid-initial',bytes([179,0,0,255])*512),comparison='rgba8_blend_rounding',
           features=['half-output','source-over-rounding','saved-target','independent-rational-oracle'])
    render('blend-straight', 'fixtures', 'fullscreen', 'blend_straight_red', bytes([128, 0, 128, 255])*(64*8),
           blend=True, blend_state=dict(premult, src_rgb='src_alpha'), clear_color=[0, 0, 1, 1],
           comparison='rgba8_blend_rounding',
           features=['source-alpha-blend', 'separate-alpha-factors'])
    render('blend-additive', 'fixtures', 'fullscreen', 'blend_half_red', bytes([255, 0, 255, 255])*(64*8),
           blend=True, blend_state=dict(premult, dst_rgb='one', dst_alpha='one'), clear_color=[0, 0, 1, 1], draw_count=2,
           features=['additive-blend', 'unorm-clamp'])
    pixels = bytes(v for y in range(4) for x in range(4) for v in (x*85, y*85, (x^y)*85, 255))
    expected = bytes(v for y in range(8) for x in range(64) for v in pixels[((y//2)*4+x//16)*4:((y//2)*4+x//16)*4+4])
    render('nearest-texture', 'fixtures', 'fullscreen', 'nearest_copy', expected,
           texture=dict(input=blob('texture-4x4', pixels), width=4, height=4, format='rgba8unorm', slot=0,
                        sampler_slot=0, filter='nearest', address='clamp-to-edge', normalized_coordinates=True),
           features=['varying-interpolation', 'sample-texture', 'sampler'])
    for mode,tw,th in [('nearest',64,8),('linear',128,16)]:
        pixels=bytes((((x+y*tw)*13 if mode=='nearest' else x*13+y*37)+c*71)&255
                     for y in range(th) for x in range(tw) for c in range(4))
        expected=[]
        for y in range(8):
            for x in range(64):
                for c in range(4):
                    value=pixels[(y*tw+x)*4+c]/255 if mode=='nearest' else sum(
                        pixels[((2*y+dy)*tw+2*x+dx)*4+c] for dy in range(2) for dx in range(2))/(4*255)
                    expected.append(value)
        name='half-sample-'+mode+'-precision'
        render(name,'fixtures','fullscreen','half_alpha_copy',pack('e',expected),format='rgba16float',
               textures=[dict(input=blob(name+'-texture',pixels),width=tw,height=th,format='rgba8unorm',slot=3)],
               samplers=[dict(slot=0,filter=mode,address='clamp-to-edge',normalized_coordinates=True)],
               features=['sample-half-rounding','primary-half-readback','all-byte-values','exact-texel-centers' if mode=='nearest' else 'exact-quarter-weights'])
    byte_values=bytearray(52)
    for offset,value in zip((12,13,33,34),(17,34,51,68)):byte_values[offset]=value
    render('byte-uniform-offsets','fixtures','fullscreen','byte_uniform',bytes([17,34,51,68])*512,
           buffers={0:bytes(byte_values)},features=['constant-byte-load','unaligned-byte-offset'])
    alpha_pixels=bytes(v for y in range(4) for x in range(4) for v in (0,0,0,x*85))
    alpha_expected=bytes(v for y in range(8) for x in range(64) for v in (0,0,0,(x//16)*85))
    render('half-alpha-texture','fixtures','fullscreen','half_alpha_copy',alpha_expected,
           textures=[dict(input=blob('half-alpha-texture',alpha_pixels),width=4,height=4,format='bgra8unorm',slot=3)],
           samplers=[dict(slot=0,filter='nearest',address='clamp-to-edge',normalized_coordinates=True)],
           features=['half-sampled-alpha','varying-texture-coordinates'])
    flags=bytearray(52);flags[14]=255
    render('signed-byte-texture-branch','fixtures','fullscreen','signed_byte_sample',alpha_expected,
           buffers={0:bytes(flags)},textures=[dict(input=blob('signed-byte-texture',alpha_pixels),width=4,height=4,format='bgra8unorm',slot=3)],
           samplers=[dict(slot=0,filter='nearest',address='clamp-to-edge',normalized_coordinates=True)],
           features=['signed-byte-comparison','uniform-texture-branch'])
    render('half-sample-fetch','fixtures','fullscreen','half_sample_fetch',
           bytes(v for y in range(8) for x in range(64) for v in (0,255,0,(x//16)*85)),clear_color=[0,1,0,0],
           textures=[dict(input=blob('half-sample-fetch',alpha_pixels),width=4,height=4,format='bgra8unorm',slot=3)],
           samplers=[dict(slot=0,filter='nearest',address='clamp-to-edge',normalized_coordinates=True)],
           features=['half-sampling-with-framebuffer-fetch'])
    modes=bytes(list(range(62))+[128,255])
    mode_colors={1:[128,64,0,255],2:[128,0,64,128],37:[255,255,255,255]}
    for i in range(3,49):
        if i==37:continue
        color=[128,64,0,128];color[i%3]=round(i*255/64);mode_colors[i]=color
    render('byte-switch-default','fixtures','fullscreen','mode_switch',bytes(v for y in range(8) for mode in modes for v in mode_colors.get(mode,[128,64,0,128])),
           buffers={0:modes},textures=[dict(input=blob('switch-source',pack('e',[0.5,0.25,0,0.5])),width=1,height=1,format='rgba16float',slot=3)],
           samplers=[dict(slot=0,filter='nearest',address='clamp-to-edge',normalized_coordinates=True)],features=['byte-switch','default-edge','multiple-phi-predecessors'])
    render('byte-switch-uniform-default','fixtures','fullscreen','mode_switch',bytes([128,64,0,128])*512,
           buffers={0:bytes(64)},textures=[dict(input=blob('switch-uniform-source',pack('e',[0.5,0.25,0,0.5])),width=1,height=1,format='rgba16float',slot=3)],
           samplers=[dict(slot=0,filter='nearest',address='clamp-to-edge',normalized_coordinates=True)],features=['large-byte-switch','uniform-default-edge'])
    vertices = [0, 256, 1, 0, 0, 1, 512, 256, 1, 0, 0, 1, 0, -256, 1, 0, 0, 1]
    render('bigsurf-solid', 'probe', 'bs_vertex', 'bs_fragment', red, {0: pack('f', vertices)}, features=['existing-bigsurf-probe', 'vertex-buffer', 'flat-varying'])
    positions = [-1, -1, 3, -1, -1, 3]
    vertices = [v for i in range(3) for v in (1, 0, 0, 1, *positions[i*2:i*2+2])]
    identity = [1.0 if i % 5 == 0 else 0.0 for i in range(16)]
    render('skylight-simple-color', 'SkyLight', 'SimpleColorVertex', 'SimpleColorFragment', red,
           {0: pack('f', vertices), 1: pack('f', identity)}, vertex_layout='skylight_color',
           features=['real-desktop-shader', 'vertex-attributes', 'matrix-constant', 'interpolation'])
    if semantics:
        def half_max_bits(row):
            values=[struct.unpack('<e',struct.pack('<H',b))[0] for b in row]
            numeric=[v for v in values if not math.isnan(v)]
            if not numeric:return 0x7e00
            maximum=max(numeric)
            return 0 if maximum==0 else struct.unpack('<H',struct.pack('<e',maximum))[0]
        max_half_rows=[]
        for bits in range(65536):
            max_half_rows.extend([(bits,0xbc00,0x3c00),(0xbc00,bits,0x3c00),(0xbc00,0x3c00,bits)])
        max_half_pool=[0xfc00,0xfbff,0xbc00,0x8001,0x8000,0,1,0x3c00,0x7bff,0x7c00,0x7e01,0xfe02]
        max_half_rows.extend((a,b,c) for a in max_half_pool for b in max_half_pool for c in max_half_pool)
        compute('half-max3-grid','half_max3_grid',
                {0:pack('H',[v for row in max_half_rows for v in row]),1:pack('H',[0xa55a]*len(max_half_rows))},1,
                pack('H',[half_max_bits(row) for row in max_half_rows]),len(max_half_rows),64,
                library='semantics',features=['three-input-maximum','every-half-encoding-in-each-operand','special-value-cartesian','nan-payload-and-zero-sign-normalized'])
        max_float_rows=[];state=0x12345678
        for i in range(65536):
            row=[]
            for c in range(3):
                state=(1664525*state+1013904223)&0xffffffff
                row.append((state&0x807fffff)|((((state>>23)%254)+1)<<23))
            max_float_rows.append(row)
        max_float_pool=[0xff7fffff,0xbf800000,0x80800000,0x80000000,0,0x00800000,0x3f800000,0x7f7fffff]
        max_float_rows.extend((a,b,c) for a in max_float_pool for b in max_float_pool for c in max_float_pool)
        max_float_expected=[]
        for row in max_float_rows:
            values=[struct.unpack('<f',struct.pack('<I',b))[0] for b in row];maximum=max(values)
            max_float_expected.append(0 if maximum==0 else row[values.index(maximum)])
        compute('float-fast-max3-grid','float_fast_max3_grid',
                {0:pack('I',[v for row in max_float_rows for v in row]),1:pack('I',[0xdeadbeef]*len(max_float_rows))},1,
                pack('I',max_float_expected),len(max_float_rows),64,
                library='math_families',features=['fast-three-input-maximum','normal-finite-range','finite-boundary-cartesian','zero-sign-normalized'])
        short_values=[];short_expected=[];min_values=[];min_expected=[]
        ranges=[(-32768,32767),(-1234,2345),(0,0),(-32768,-32768),(32767,32767),(-1,1),(-32768,0),(0,32767)]
        for value in range(65536):
            pair=[value,(value*257+113)&65535]
            signed=[v if v<32768 else v-65536 for v in pair]
            for row in range(len(ranges)):
                bounds=[ranges[(row+c*3)%len(ranges)] for c in range(2)]
                short_values.extend(signed+[b[0] for b in bounds]+[b[1] for b in bounds])
                short_expected.extend(max(lo,min(hi,v)) for v,(lo,hi) in zip(signed,bounds))
            other=pair if value in (0,1,32767,32768,65534,65535) else [65535-value,(value*73+32768)&65535]
            min_values.extend(pair+other);min_expected.extend(min(a,b) for a,b in zip(pair,other))
        compute('short2-clamp-sweep','short2_clamp_sweep',
                {0:pack('h',short_values),1:pack('H',[0xa55a]*len(short_expected))},1,pack('h',short_expected),65536*len(ranges),64,
                library='semantics',features=['signed-short2-clamp','all-input-encodings','ordered-variable-bounds','equal-bounds','lane-independence'])
        compute('ushort2-min-sweep','ushort2_min_sweep',
                {0:pack('H',min_values),1:pack('H',[0xa55a]*131072)},1,pack('H',min_expected),65536,64,
                library='semantics',features=['unsigned-short2-min','all-input-encodings','opposed-and-permuted-pairs','lane-independence'])
        compute('half-bits-bool-sweep','half_bits_bool_sweep',
                {0:pack('H',range(65536)),1:pack('I',[0xdeadbeef]*65536)},1,
                pack('I',[int((bits&32767)!=0) for bits in range(65536)]),65536,64,
                library='semantics',features=['half-bool','all-half-encodings','signed-zero','subnormal','infinity','nan'])
        compute('half-bits-bool-intrinsic','half_bits_bool_intrinsic',
                {0:pack('H',range(65536)),1:pack('I',[0xdeadbeef]*65536)},1,
                pack('I',[int((bits&32767)!=0) for bits in range(65536)]),65536,64,
                library='half_bool_intrinsic',features=['derived-legacy-air','half-bool-intrinsic','all-half-encodings','signed-zero','subnormal','infinity','nan'])
        aggregate_tags=[tag for tag in range(-128,128) for lane in range(4)]
        aggregate_values=[(i%31-15)*0.25+j*64.0 for i in range(1024) for j in range(4)]
        for nested in (False,True):
            expected=bytearray()
            for i,tag in enumerate(aggregate_tags):
                values=aggregate_values[i*4:i*4+4];lane=i&3
                variants=[(values,tag,lane)]
                if nested:variants.append((values[::-1],-tag,(lane+2)&3))
                for original,signed,index in variants:
                    changed=original.copy();changed[index]=original[(index+1)&3]+signed
                    expected.extend(pack('f',changed));expected.extend(pack('i',[signed*7]))
                if nested:expected.extend(pack('I',[(tag&0xffffffff)^0xa5a55a5a]))
            compute('aggregate-nested' if nested else 'aggregate-flat',
                    'nested_aggregate_roundtrip' if nested else 'aggregate_roundtrip',
                    {0:pack('f',aggregate_values),1:pack('b',aggregate_tags),2:bytes([0xa5])*len(expected)},
                    2,bytes(expected),1024,64,library='aggregates',
                    features=['aggregate-return','dynamic-vector-index','all-signed-byte-encodings',
                              'all-four-lanes-per-tag','exact-float-add','nested-fields' if nested else 'flat-fields'])
        image_colors=[((i*13+c*7)%127-63)*0.25 for i in range(17*9) for c in range(4)]
        image_initial=[(-7.0,13.0,0.125,1.0)[c] for i in range(17*9) for c in range(4)]
        image_expected=[image_colors[i*4+c] if (i%17+2*(i//17))%3 else image_initial[i*4+c]
                        for i in range(17*9) for c in range(4)]
        for precision in ['float','half']:
            for coord in ['u32','u16']:
                name=f'image-write-{precision}-{coord}'
                compute(name,f'write_{precision}_{coord}',{0:pack('f',image_colors),1:bytes(17*9*8)},1,
                        pack('e',image_expected),17*9,3,library='image_writes',
                        features=['storage-texture-write','rgba16float','sparse-write-canaries','negative-unclamped-colors',precision,coord])
                cases[-1]['storage_image']=dict(slot=3,width=17,height=9,format='rgba16float',
                                               input=blob(name+'-initial',pack('e',image_initial)))
        mip_shapes=[(max(1,17>>level),max(1,9>>level)) for level in range(5)]
        mip_texels=[(x,y,level) for level,(w,h) in enumerate(mip_shapes) for y in range(h) for x in range(w)]
        mip_order=[mip_texels[(i*37)%len(mip_texels)] for i in range(len(mip_texels))]
        for precision,coord,fixed in [('float','u32',False),('float','u16',False),('half','u32',False),('half','u16',False),('float','u32',True)]:
            name='image-mips-constant-two' if fixed else f'image-mips-{precision}-{coord}'
            initial=[[(-16+level*3+c)*0.25 for y in range(h) for x in range(w) for c in range(4)] for level,(w,h) in enumerate(mip_shapes)]
            expected=[values.copy() for values in initial];colors=[];controls=[]
            for x,y,level in mip_order:
                color=[(level*29+x*11+y*7+c*17-63)*0.25 for c in range(4)]
                enabled=int((x+2*y+level)%3!=0 and (not fixed or level==2))
                colors.extend(color);controls.extend([x,y,level,enabled])
                if enabled:
                    offset=(y*mip_shapes[level][0]+x)*4;expected[level][offset:offset+4]=color
            raw=b''.join(pack('e',values) for values in expected)
            entry='write_mips_constant_two' if fixed else f'write_mips_{precision}_{coord}'
            compute(name,entry,{0:pack('f',colors),1:bytes(len(raw)),2:pack('I',controls)},1,raw,
                    len(mip_order),4,library='image_writes',features=['five-mip-chain','per-invocation-lod','interleaved-levels','per-level-canaries',precision,coord,'constant-two' if fixed else 'dynamic-lod'])
            inputs=[blob(name+f'-mip{level}',pack('e',values)) for level,values in enumerate(initial)]
            cases[-1]['storage_image']=dict(slot=3,width=17,height=9,format='rgba16float',input=inputs[0],mip_inputs=inputs[1:])
        storage=runpy.run_path(str(HERE/'storage_formats.py'))
        for fmt,rounding in [(fmt,rounding) for fmt in ['rgba8unorm','rgba16float','rgba32float'] for rounding in ['native','rte','rtz']]:
            colors=storage['colors'](fmt)
            initial=storage['texel'](fmt,'float',[0.25,0.5,0.75,1.0])*1024
            for precision in ['float','half']:
                for coord in ['u32','u16']:
                    name=f'image-format-{fmt}-{precision}-{coord}-{rounding}';expected=bytearray(initial);controls=[];bpp=len(initial)//1024
                    for i in range(1024):
                        enabled=int(i<768);controls.extend([i%32,i//32,0,enabled])
                        if enabled:expected[i*bpp:(i+1)*bpp]=storage['texel'](fmt,precision,colors[i*4:i*4+4],rounding)
                    compute(name,f'write_mips_{precision}_{coord}',{0:pack('f',colors),1:bytes(len(expected)),2:pack('I',controls)},1,
                            bytes(expected),1024,64,library='image_writes'+('' if rounding=='native' else '_'+rounding),
                            features=['storage-format-conversion','signed-zero','half-rounding-boundaries','normal-exponents','canaries',fmt,precision,coord])
                    cases[-1]['storage_rounding_profile']='native-rtz' if rounding=='native' else rounding
                    cases[-1]['storage_image']=dict(slot=3,width=32,height=32,format=fmt,input=blob(name+'-initial',initial))
        # Every low 16-bit value with varying high bits, plus unsigned-order boundaries.
        integer_pairs=[(((i*0x9e37)&0xffff)<<16|i, ((i*0x7f4a+0x8000)&0xffff)<<16|(65535-i)) for i in range(65536)]
        boundaries=[0,1,127,128,255,256,32767,32768,65535,65536,0x7fffffff,0x80000000,0xfffffffe,0xffffffff]
        integer_pairs += [(x,y) for x in boundaries for y in boundaries]
        for bits,fmt,entry in [(8,'B','narrow_u8'),(16,'H','narrow_u16'),(32,'I','maximum_u32')]:
            mask=(1<<bits)-1
            values=[v&mask for x,y in integer_pairs for v in (x,y,max(x,y),min(x,y))]
            compute('integer-narrow-max-u'+str(bits),entry,
                    {0:pack('I',[v for pair in integer_pairs for v in pair]),1:bytes([0xa5])*len(pack(fmt,values))},1,
                    pack(fmt,values),len(integer_pairs),math.gcd(len(integer_pairs),64),library='integer_narrowing',
                    features=['unsigned-order','high-bit-set','all-low-16-bit-values','integer-narrowing'])
        for width,height in [(8,8),(16,4),(4,16)]:
            expected=[v for group in range(2) for local in range(64)
                      for v in [group*100+(local^63),-(local^63),0.25,1]]
            compute(f'imageblock-roundtrip-{width}x{height}','explicit_imageblock_roundtrip',
                    {1:bytes([0xa5])*len(expected)*4},1,pack('f',expected),128,64,library='imageblocks',
                    features=['explicit-imageblock','half4-layout','cross-thread-neighbor','workgroup-barrier','two-group-isolation'])
            cases[-1].update(constants={'0':width},imageblock=dict(width=width,height=height))
        for precision in ['half','float']:
            for width,height in [(8,8),(16,4),(4,16)]:
                name=f'imageblock-export-{precision}-{width}x{height}'
                tw,th=width*2+4,8
                initial=[v for _ in range(tw*th) for v in [-7,13,0.125,1]]
                expected=initial.copy()
                for group in range(2):
                    for y in range(2):
                        for x in range(width-2):
                            local=y*width+x;offset=((y+3)*tw+2+group*width+x)*4
                            expected[offset:offset+4]=[group*100+local,-local,0.25,1]
                raw=pack('f',expected)
                compute(name,'imageblock_export_'+precision,{1:bytes(len(raw))},1,raw,128,64,
                        library='imageblocks',features=['imageblock-export','second-field','partial-rectangle',
                        'nonzero-reference-pixel','destination-origin','destination-canaries','two-group-isolation',precision])
                cases[-1].update(constants={'0':width},imageblock=dict(width=width,height=height),
                                storage_image=dict(slot=3,width=tw,height=th,format='rgba32float',
                                                   input=blob(name+'-initial',pack('f',initial))))
        for passes in [1,2]:
            name=f'implicit-tile-{passes}'
            initial=[(x+2*y+3*c)/32 for y in range(32) for x in range(32) for c in range(4)]
            expected=[]
            for y in range(32):
                for x in range(32):
                    value=initial[(y*32+x)*4:(y*32+x+1)*4]
                    for _ in range(passes):value=[value[1]+(x%16)/32,value[2]+(y%16)/32,value[3]+0.125,value[0]+0.25]
                    expected.extend(value)
            raw=pack('e',expected)
            compute(name,'implicit_tile_transform',{1:bytes(len(raw))},1,raw,1024,256,
                    library='implicit_imageblocks',features=['implicit-imageblock','rgba16float-attachment0',
                    'four-tiles','2d-dispatch','attachment-load-store',f'{passes}-dispatches'])
            cases[-1].update(implicit_tile=dict(width=16,height=16,passes=passes),
                            storage_image=dict(slot=3,width=32,height=32,format='rgba16float',
                                               input=blob(name+'-initial',pack('e',initial))))
        for passes in [1,2]:
            name=f'implicit-tile-exchange-{passes}'
            initial=[(x+2*y+3*c)/32 for y in range(32) for x in range(32) for c in range(4)]
            pixels=[initial[i:i+4] for i in range(0,len(initial),4)]
            for _ in range(passes):
                changed=[]
                for y in range(32):
                    for x in range(32):
                        v=pixels[y*32+x]
                        changed.append([v[1]+(x%16)/32,v[2]+(y%16)/32,v[3]+0.125,v[0]+0.25])
                pixels=[changed[((y//16)*16+15-y%16)*32+(x//16)*16+15-x%16]
                        for y in range(32) for x in range(32)]
            raw=pack('e',[v for pixel in pixels for v in pixel])
            compute(name,'implicit_tile_exchange',{1:bytes(len(raw))},1,raw,1024,256,
                    library='implicit_imageblocks',features=['implicit-imageblock','rgba16float-attachment0',
                    'four-tiles','cross-simd-neighbor','publish-and-read-complete-barriers',f'{passes}-dispatches'])
            cases[-1].update(implicit_tile=dict(width=16,height=16,passes=passes),
                            storage_image=dict(slot=3,width=32,height=32,format='rgba16float',
                                               input=blob(name+'-initial',pack('e',initial))))
        for dimension in [2,3]:
            compute(f'null-texture-{dimension}d',f'null_texture_{dimension}d',{1:bytes([0xa5])*256},1,
                    pack('I',[dimension*0x1000+i for i in range(64)]),64,16,library='null_textures',
                    features=['explicit-null-texture','null-predicate','no-descriptor-allocation',f'{dimension}d'])
        binary=runpy.run_path(str(HERE/'fast_binary.py'))
        for operation,width in [('atan2',1),('pow',1),('pow',3),('powr',1),('powr',4)]:
            pairs=binary['pairs'](operation);order=binary['indices'](operation,width);rows=binary['oracle'](operation)
            name=f'fast-{operation}-normal-v{width}'
            entry=f'fast_{operation}_scalar' if width==1 else f'fast_{operation}_vector{width}'
            compute(name,entry,{0:pack('f',[v for i in order for v in pairs[i]]),1:bytes(len(order)*4)},1,
                    pack('f',[rows[i][3] for i in order]),len(pairs),math.gcd(len(pairs),64),library='fast_binary',
                    features=['fast-math','finite-normal-domain','permuted-lanes','decimal80-interval-oracle',operation])
            cases[-1].update(comparison='fast_binary_accuracy',fast_binary_operation=operation,fast_binary_width=width,
                             oracle='MSL table8.2 composed operation interval; Decimal80')
        powers=runpy.run_path(str(HERE/'power_semantics.py'))
        for precision in ['half','float']:
            pairs=powers['pairs'](precision);expected=[powers['expected'](x,y) for x,y in pairs]
            compute('strict-power-'+precision,'power_strict_'+precision,
                    {0:pack('f',[v for pair in pairs for v in pair]),1:bytes(len(pairs)*4)},1,
                    pack('f',expected),len(pairs),math.gcd(len(pairs),64),library='power_semantics',
                    features=['negative-base','integer-parity','signed-zero','infinity','nan','zero-exponent','exact-power-of-two'])
            cases[-1].update(comparison='strict_power_semantics',power_precision=precision)
        pairs=powers['restricted_pairs']()
        for width in [1,4]:
            ordered=[pairs[(i+c*37)%len(pairs)] for i in range(len(pairs)) for c in range(width)]
            compute('half-powr-powers-v'+str(width),'powr_half'+('4' if width==4 else ''),
                    {0:pack('f',[v for pair in ordered for v in pair]),1:bytes(len(ordered)*4)},1,
                    pack('f',[powers['expected'](x,y) for x,y in ordered]),len(pairs),math.gcd(len(pairs),64),
                    library='power_semantics',features=['positive-base','integer-and-half-exponents','exact-power-of-two','permuted-vector-lanes'])
        memory_rows=16
        memory_values=[((i*0x9e3779b9) ^ (j*0xdeadbeef) ^ (0xffffffff if j%3==0 else 0))&0xffffffff
                       for i in range(memory_rows) for j in range(37)]
        expected=[]
        for i in range(memory_rows):
            for j in range(37):
                k=(j*7+i)%37;value=memory_values[i*37+k]
                expected.extend([value,value^((0x9e3779b9*(k+i+1))&0xffffffff)])
        compute('local-copy-148','local_copy',{0:pack('I',memory_values),1:bytes(len(expected)*4)},1,
                pack('I',expected),memory_rows,8,library='local_memory',
                features=['private-lifetime','memcpy-148-bytes','independent-source-destination','permuted-reads'])
        tail_values=[(i*73+j*29+255)&0xffffffff for i in range(memory_rows) for j in range(32)]
        for dynamic in (False,True):
            counts=([0,1,2,3,4,7,8,15,16,17,0,17,5,9,13,17] if dynamic else [17]*memory_rows)
            expected=[]
            for i,count in enumerate(counts):
                for j in range(32):
                    copied=tail_values[i*32+j-2]&255 if 3<=j<3+count else 0xa5
                    mutated=(tail_values[i*32+j]^(17*j+i+1))&255
                    expected.extend([copied,mutated])
            buffers={0:pack('I',tail_values),1:bytes(len(expected)*4)}
            if dynamic:buffers[2]=pack('I',counts)
            name='local-copy-tail'+('-dynamic' if dynamic else '')
            compute(name,'local_copy_tail'+('_dynamic' if dynamic else ''),buffers,1,
                    pack('I',expected),memory_rows,8,library='local_memory',
                    features=['private-lifetime','offset-memcpy','unaligned-17-byte-copy','canaries','source-mutation',
                              'runtime-zero-through-17-native-zero-guard' if dynamic else 'constant-length'])
        for kind,index,high,maximum,absent,disabled in [('word',5,0x80000000,0xffffffff,0x100,0x200),
                                                      ('byte',6,128,255,0x300,0x400)]:
            for label,value in [('unset',None),('zero',0),('one',1),('high',high),('max',maximum)]:
                supplied={} if value is None else {str(index):value}
                bound={1:bytes(len(uints)*4)}
                if value:bound[0]=pack('I',uints)
                expected=[(x+value)&0xffffffff if value else (absent if value is None else disabled)+i
                          for i,x in enumerate(uints)]
                compute('optional-constant-'+kind+'-'+label,'optional_'+kind,bound,1,
                        pack('I',expected),len(uints),16,supplied,library='optional_constants',
                        features=['optional-function-constant','unset-versus-defined-zero','predicate-normalization',
                                  'conditional-buffer-presence',kind,label])
        interpolation_values=pack('f',[1+2**-11,1+3*2**-11,-1-3*2**-11,2**-25])
        interpolation_bits={'linear':[0x3c00,0x3c01,0xbc01,0],
                            'arithmetic':[0x3e01,0x3e02,0xbe02,1],
                            'uniform':[0x3c00,0x3c02,0xbc02,0],
                            'flat':[0x3c00,0x3c02,0xbc02,0],
                            'perspective':[0x3c00,0x3c01,0xbc01,0],
                            'perspective_arithmetic':[0x3e01,0x3e02,0xbe02,1],
                            'perspective_select_varying':[0x3c00,0x3c01,0xbc01,0],
                            'perspective_select_uniform':[0x3c00,0x3c02,0xbc02,0],
                            'perspective_loop_0':[0x3c00,0x3c02,0xbc02,0],
                            'perspective_loop_1':[0x3e01,0x3e02,0xbe02,1],
                            'perspective_select_math_varying':[0x3c00,0x3c01,0xbc01,0],
                            'perspective_select_math_uniform':[0x3e01,0x3e02,0xbe02,1],
                            'perspective_mixed':[0x3c02,0x3e00,0x3c02,0xbc01],
                            'perspective_select_mixed':[0x3c02,0x3e00,0x3c02,0xbc01]}
        for mode,bits in interpolation_bits.items():
            vertex='perspective_vertex' if mode.startswith('perspective') else 'flat_vertex' if mode=='flat' else 'linear_vertex'
            fragment=mode if mode.endswith('_mixed') else mode+'_half'
            for family in ('perspective_select_math','perspective_select','perspective_loop'):
                if mode.startswith(family) and not mode.endswith('_mixed'):
                    fragment=family+'_half'
                    break
            render('interpolation-profile-'+mode,'interpolation_precision',vertex,fragment,
                   pack('H',bits)*(16*16),width=16,height=16,format='rgba16float',
                   buffers={0:interpolation_values,1:pack('f',[1.5]*4),2:pack('I',[int(mode in ('perspective_select_varying','perspective_loop_1','perspective_select_math_varying','perspective_select_mixed'))])},
                   interpolation_profile='apple-g13',
                   features=['interpolation-rounding-boundary','half-midpoints','negative-values','subnormal',mode])
        pairs=[(0,1),(1,3),(0x7fffffff,17),(0x80000000,0x7fffffff),
               (0xffffffff,5),(0x80000001,31),(0x12345678,0xfffffff9),(0x00ff00ff,0xfffffffd)]
        def signed(x,bits):
            x &= (1<<bits)-1
            return x-(1<<bits) if x&(1<<(bits-1)) else x
        integers=[]
        for a,b in pairs:
            x,y=signed(a|1,32),signed(b,32);shift=b&31
            q=(abs(x)//abs(y))*(-1 if (x<0)!=(y<0) else 1)
            integers.extend(v&0xffffffff for v in [a-b,a|b,a^b,a&b,a>>shift,a<<shift,a//b,a%b,
                q,x-q*y,min(x,y),max(x,y),abs(x),min(a,b),max(a,b),signed(a,16),a&65535,signed(a,8),a&255,
                x>>shift,int(a<b),int(x<y),min(max(a,17),0x7fffffff),min(max(x,-100),100)])
        compute('integer-boundaries','integer_boundaries',{0:pack('I',[v for pair in pairs for v in pair]),1:bytes(len(integers)*4)},
                1,pack('I',integers),8,8,library='semantics',features=['integer-boundaries','signed-division','shift','narrow-extend','min-max-clamp'])
        for precision in ('float','half'):
            for width in (2,3,4):
                inputs=[];expected=[]
                pool=[-3.75,-1.5,-0.25,0.25,0.5,1.25,2.5,4.0]
                for row in range(8):
                    x=[pool[(row+c)%8] for c in range(width)]
                    y=[pool[(row+c+3)%8] for c in range(width)]
                    inputs.extend(x+y)
                    operations=[list(map(abs,x)),[float(math.floor(v)) for v in x],[math.copysign(0.0,v) if -1<v<0 else float(math.ceil(v)) for v in x],
                        [min(a,b) for a,b in zip(x,y)],[max(a,b) for a,b in zip(x,y)],
                        [min(max(v,0.0),1.0) for v in x],[a-b for a,b in zip(x,y)],[v/2 for v in x],[-v for v in x]]
                    expected.extend(v for operation in operations for v in operation)
                name=f'{precision}{width}-math'
                compute(name,name.replace('-','_'),{0:pack('f',inputs),1:bytes(len(expected)*4)},1,pack('f',expected),8,8,
                        library='math_families',features=['finite-vector-math',precision,str(width),'floor-ceil','min-max','saturate'])
        for precision,widths in (('float',(1,2,3)),('half',(1,3))):
            pool=[-3.75,-1.5,-1.0,-2**-14,0.25,0.5,1.75,-2**(-30 if precision=='float' else 14)]
            boundary=2**(-25 if precision=='float' else -12)
            pool.extend([-boundary,-boundary*(1+2**(-23 if precision=='float' else -10)),-boundary*(1-2**(-24 if precision=='float' else -11)),-boundary/2])
            below_one=1-2**(-24 if precision=='float' else -11)
            for width in widths:
                values=[pool[(row+c)%len(pool)] for row in range(len(pool)) for c in range(width)];expected=[]
                for v in values:
                    fraction=struct.unpack('<f',pack('f',[v-math.floor(v)]))[0] if precision=='float' else min(v-math.floor(v),below_one)
                    if width==1:expected.extend([abs(v),float(math.floor(v)),math.copysign(0.0,v) if -1<v<0 else float(math.ceil(v)),fraction])
                    else:expected.append(fraction)
                name=f'{precision}-scalar-round' if width==1 else f'{precision}{width}-fract'
                compute(name,name.replace('-','_'),{0:pack('f',values),1:bytes(len(expected)*4)},1,pack('f',expected),len(pool),4,
                        library='math_families',features=['finite-rounding-boundaries','fast-float-or-strict-half-fract',precision,str(width)])
        strict_values=[-3.75,-1.5,-1.0,-2**-14,0.25,0.5,1.75,-2**-30]
        compute('float-strict-fract','float_strict_fract',{0:pack('f',strict_values),1:bytes(32)},1,
                pack('f',[min(v-math.floor(v),1-2**-24) for v in strict_values]),8,8,library='semantics',features=['strict-fract','negative-small-input'])
        for precision in ('float','half'):
            for width in (1,2,3,4):
                pool=[-8,-3,-1,-0.25,0.25,1,3,8];weights=[0,1,0.25,0.5,0.75,0.125,0.875,0.625]
                values=[];expected=[]
                for row in range(8):
                    x=[pool[(row+c)%8] for c in range(width)];y=[pool[(row+c+3)%8] for c in range(width)]
                    t=[weights[(row+c)%8] for c in range(width)];values.extend(x+y+t)
                    expected.extend((1-c)*a+c*b for a,b,c in zip(x,y,t));expected.extend(-1.0 if a<0 else 1.0 for a in x)
                name=f'{precision}{width if width>1 else ""}-mix-sign'
                compute(name,name.replace('-','_'),{0:pack('f',values),1:bytes(len(expected)*4)},1,pack('f',expected),8,8,
                        library='math_families',features=['finite-mix','interpolation-endpoints','interior-weights','nonzero-sign',precision,str(width)])
        for precision in ('float','half'):
            for width in (1,2,3,4):
                # At/below/above each endpoint, equal bounds, and asymmetric intervals.
                rows=[(-4,-2,2),(-2,-2,2),(-0.5,-2,2),(2,-2,2),(4,-2,2),
                      (0.5,0.5,0.5),(-1,0.5,0.5),(2,0.5,0.5),(0.25,-0.5,0.75),(1.5,0.25,1.25)]
                values=[];expected=[]
                for row in range(len(rows)):
                    lanes=[rows[(row+c)%len(rows)] for c in range(width)]
                    values.extend(v for j in range(3) for v in [t[j] for t in lanes])
                    expected.extend(min(max(x,lo),hi) for x,lo,hi in lanes)
                    if width==1:
                        x,lo,hi=lanes[0];expected.extend([min(x,lo),max(x,hi),min(max(x,0),1)])
                name=f'{precision}{width if width>1 else ""}-clamp'
                compute(name,name.replace('-','_'),{0:pack('f',values),1:bytes(len(expected)*4)},1,pack('f',expected),len(rows),2,
                        library='math_families',features=['finite-clamp','endpoints','equal-bounds',precision,str(width)])
            for width in (2,3,4):
                pool=[-2,-1,-0.5,0.25,0.5,1,2,4];values=[];expected=[]
                for row in range(8):
                    x=[pool[(row+c)%8] for c in range(width)];y=[pool[(row+3*c+1)%8] for c in range(width)]
                    values.extend(x+y);expected.append(sum(a*b for a,b in zip(x,y)))
                name=f'{precision}{width}-dot'
                compute(name,name.replace('-','_'),{0:pack('f',values),1:bytes(32)},1,pack('f',expected),8,8,
                        library='math_families',features=['exact-dot','mixed-signs','lane-reduction',precision,str(width)])
        for width in (2,3,4):
            values=[];expected=[]
            for mask in range(1<<width):
                lanes=[(1,0x80000000,0xffffffff)[c%3] if mask&(1<<c) else 0 for c in range(width)]
                values.extend(lanes);expected.extend([int(any(lanes)),int(all(lanes))])
            name=f'bool{width}-reduce'
            compute(name,name.replace('-','_'),{0:pack('I',values),1:bytes(len(expected)*4)},1,pack('I',expected),1<<width,1<<width,
                    library='semantics',features=['all-boolean-masks','noncanonical-true-inputs',str(width)])
        def half_value(v):
            try:return struct.unpack('<e',struct.pack('<e',float(v)))[0]
            except OverflowError:return math.copysign(math.inf,v)
        for width in (2,3,4):
            pool=[-0.0,0.0,1+2**-11,1+3*2**-11,-1-2**-11,-1-3*2**-11,
                  2**-24,-2**-24,2**-25,-2**-25,3*2**-25,-3*2**-25,
                  2**-14-2**-25,2**-14,65504,-65504,65520,-65520]
            values=[pool[(row+c)%len(pool)] for row in range(len(pool)) for c in range(width)]
            name=f'half-round{width}'
            compute(name,name.replace('-','_'),{0:pack('f',values),1:bytes(len(values)*4)},1,
                    pack('f',[half_value(v) for v in values]),len(pool),2,library='semantics',
                    features=['rne-half','signed-zero','subnormal','overflow','vector-conversion',str(width)])
        conversions=[('int','float',1),('int','float',2),('uint','float',1),('uint','float',2),
                     ('ushort','float',1),('ushort','float',2),('uchar','float',1),('int','half',1),
                     ('uint','half',1),('uint','half',2),('uchar','half',1)]
        for source,target,width in conversions:
            fmt={'int':'i','uint':'I','ushort':'H','uchar':'B'}[source]
            if source=='uchar':pool=[0,1,2,127,128,129,254,255]
            elif source=='ushort':pool=[0,1,32767,32768,32769,65503,65504,65535]
            elif target=='half':pool=[0,1,2049,2051,32767,32769,65504,65520]
            elif source=='uint':pool=[0,1,2**24-1,2**24+1,2**24+3,2**31-1,2**31,2**32-1]
            else:pool=[-2**31,-2**24-3,-2**24-1,-1,0,2**24+1,2**24+3,2**31-1]
            if source=='int' and target=='half':pool=[-65520,-65504,-32769,-2051,-2049,0,2049,65520]
            values=[pool[(row+c)%len(pool)] for row in range(len(pool)) for c in range(width)]
            expected=[half_value(v) if target=='half' else float(v) for v in values]
            name=f'{source}-to-{target}{width}'
            compute(name,name.replace('-','_'),{0:pack(fmt,values),1:bytes(len(values)*4)},1,
                    pack('f',expected),len(pool),2,library='semantics',features=['integer-to-float','rounding-boundaries',source,target,str(width)])
        casts=[('float','int',1),('float','int',2),('half','int',1),('float','uint',1),
               ('float','uint',2),('half','uint',1),('float','ushort',1),('float','ushort',2),
               ('float','bool',1),('half','bool',1),('bool','float',1),('bool','float',3),('bool','half',3)]
        for source,target,width in casts:
            if source=='bool':pool=[0,1,0x80000000,0xffffffff,0,17,0,255]
            elif target=='bool':pool=[-0.0,0.0,-0.5,0.5,-math.inf,math.inf,math.nan,-math.nan,2**-14,-2**-14,2**-25,-2**-25,2**-24,-2**-24]
            elif source=='half':pool=([-65504,-127.75,-1.75,-0.75,-0.0,0,0.75,1.75,127.75,65504] if target=='int' else [0,0.75,1.75,127.75,255.5,1023.5,32768,65504])
            elif target=='int':pool=[-2147483648,-2147483520,-65535.75,-128.75,-1.75,-0.75,-0.0,0,0.75,1.75,127.75,65535.75,2147483520]
            elif target=='ushort':pool=[0,0.75,1.75,255.75,256.5,32767.75,32768,65535]
            else:pool=[0,0.75,1.75,65535.75,65536.5,16777215,2147483648,4294967040]
            values=[pool[(row+c)%len(pool)] for row in range(len(pool)) for c in range(width)]
            expected=[float(v!=0) if source=='bool' else int((half_value(v) if source=='half' else v)!=0) if target=='bool' else math.trunc(v)&0xffffffff for v in values]
            name=f'{source}-cast-{target}{width}'
            compute(name,name.replace('-','_'),{0:pack('I' if source=='bool' else 'f',values),1:bytes(len(values)*4)},1,
                    pack('f' if source=='bool' else 'I',expected),len(pool),1,library='semantics',
                    features=['boolean-conversion' if 'bool' in (source,target) else 'in-range-truncation',source,target,str(width)])
        for precision,width in [('half',1),('half',3),('half',4),('float',3),('float',4)]:
            epsilon=2**(-10 if precision=='half' else -23)
            large=65504 if precision=='half' else 2**127
            tiny=2**(-14 if precision=='half' else -126)
            rows=[(1+epsilon,1-epsilon,-1),(-1-epsilon,1-epsilon,1),
                  (large,2,-large),(-large,2,large),(tiny,0.5,tiny),
                  (-0.0,2,-0.0),(1.5,2,-3),(-1.5,2,3)]
            # Literal fused results distinguish intermediate rounding/overflow.
            answers=[-epsilon*epsilon,epsilon*epsilon,large,-large,tiny*1.5,-0.0,0.0,0.0]
            values=[];expected=[]
            for row in range(len(rows)):
                lanes=[rows[(row+c)%len(rows)] for c in range(width)]
                values.extend(t[j] for j in range(3) for t in lanes)
                expected.extend(answers[(row+c)%len(rows)] for c in range(width))
            name=f'{precision}{width}-fused-boundary'
            compute(name,name.replace('-','_'),{0:pack('f',values),1:bytes(len(expected)*4)},1,
                    pack('f',expected),len(rows),2,library='semantics',
                    features=['required-fusion','cancellation','intermediate-overflow','signed-zero',precision,str(width)])
        pairs=[(-0.271484375,0.6025390625),(-0.359375,0.60205078125),(0.8095703125,0.62451171875),
               (-0.1484375,0.625),(-0.4482421875,0.6025390625),(0.58837890625,0.6025390625),
               (0.70361328125,0.6025390625),(0.95556640625,0.625),(65504,2**-24),(2**-24,65504),
               (2**-24,2),(3*2**-24,2),(-0.0,3),(-2**-14,3),(1,3),(2,3),
               (1557*2**-24,1038),(-1557*2**-24,1038),
               (1668*2**-24,1112),(-1668*2**-24,1112)]
        compute('half-division-boundary','half_division_boundary',
                {0:pack('f',[v for pair in pairs for v in pair]),1:bytes(len(pairs)*4)},1,
                pack('f',[half_value(a/b) for a,b in pairs]),len(pairs),4,library='semantics',
                features=['strict-half-division','captured-coverage-ratios','subnormal-ties','overflow','signed-zero'])
        packed_colors=[sum(((value if lane==active else (17,83,149,251)[lane]) << (lane*8))
                           for lane in range(4)) for active in range(4) for value in range(256)]
        packed_colors += [i | ((255-i)<<8) | ((i^0x55)<<16) | (((i*73)&255)<<24) for i in range(256)]
        for precision in ('float','half'):
            expected=[half_value(((word>>(8*lane))&255)/255) if precision=='half' else
                      ((word>>(8*lane))&255)/255 for word in packed_colors for lane in range(4)]
            compute('unpack-unorm-'+precision,'unpack_unorm_'+precision,
                    {0:pack('I',packed_colors),1:bytes(len(expected)*4)},1,pack('f',expected),
                    len(packed_colors),64,library='semantics',
                    features=['all-byte-values-per-channel','channel-isolation','mixed-channels','unorm4x8',precision])
            if precision=='float':cases[-1]['comparison']='unorm8_float_accuracy'
        roots=runpy.run_path(str(HERE/'fast_roots.py'))
        for operation,width in [('rsqrt',1),('sqrt',1),('sqrt',2),('sqrt',3)]:
            values=roots['inputs'](width);rows=roots['oracle'](operation)
            expected=[rows[i][3] for i in roots['indices'](width)]
            name=f'fast-{operation}-normal-v{width}'
            entry=f'fast_{operation}_scalar' if width==1 else f'fast_{operation}_vector{width}'
            compute(name,entry,{0:pack('f',values),1:bytes(len(values)*4)},1,pack('f',expected),
                    len(values)//width,2,library='fast_roots',
                    features=['fast-root','all-normal-exponents','mantissa-boundaries','lane-permutation','decimal80-oracle'])
            cases[-1].update(comparison='fast_roots_accuracy',fast_root_operation=operation,fast_root_width=width)
        # #105 N4: texture kinds beyond 1D/2D/3D colour textures (texture_kinds.metal), 64x8 targets, per-pixel inputs
        # in buffer 0. Every expected value is exactly representable in half: colours are multiples of 1/8 and filter
        # weights multiples of 1/16. Gather order (i0,j1) (i1,j1) (i1,j0) (i0,j0); cube faces +X -X +Y -Y +Z -Z.
        pixels=[(x,y) for y in range(8) for x in range(64)]
        def coords_blob(rows):return {0:pack('f',[v for row in rows for v in row])}
        def array_colors(level):
            size=4>>level
            return [[(x+1)/8,(y+1)/8,(layer+1)/8,(x+y+layer)/8] if level==0 else [(x+1)/4,(y+1)/4,(layer+1)/8,1.0]
                    for layer in range(3) for y in range(size) for x in range(size)]
        array_levels=[array_colors(0),array_colors(1)]
        array_inputs=[blob(f'array-source-{level}',pack('e',[v for c in colors for v in c])) for level,colors in enumerate(array_levels)]
        def array_texel(level,layer,x,y):
            size=4>>level;layer=min(layer,2);x=min(max(x,0),size-1);y=min(max(y,0),size-1)
            return array_levels[level][(layer*size+y)*size+x]
        slices=[0,1,2,3,7]
        points=[-.25,0,.0625,.125,.1875,.25,.375,.5,.625,.75,.875,.9375,1,1.25,-1,2]
        for precision in ('float','half'):
            for filtering in ('nearest','linear'):
                rows=[];expected=[]
                for x,y in pixels:
                    layer=slices[(x+y)%5]
                    if filtering=='nearest':
                        u=(x%8-2+.5)/4;v=((x//8+y)%8-2+.5)/4
                        expected.extend(array_texel(0,layer,math.floor(u*4),math.floor(v*4)))
                    else:
                        u=points[x%16];v=points[(x//16+4*y)%16]
                        tx=u*4-.5;ty=v*4-.5;i=math.floor(tx);j=math.floor(ty);a=tx-i;bb=ty-j
                        c00,c10,c01,c11=(array_texel(0,layer,i+di,j+dj) for dj in (0,1) for di in (0,1))
                        expected.extend((1-a)*(1-bb)*c00[k]+a*(1-bb)*c10[k]+(1-a)*bb*c01[k]+a*bb*c11[k] for k in range(4))
                    rows.append([u,v,layer,0])
                name=f'array-sample-{precision}-{filtering}'
                render(name,'texture_kinds','fullscreen',f'array_sample_{precision}',pack('e',expected),buffers=coords_blob(rows),format='rgba16float',
                       textures=[dict(slot=3,type='2d-array',width=4,height=4,layers=3,format='rgba16float',input=array_inputs[0])],
                       samplers=[dict(slot=1,filter=filtering,address='clamp-to-edge',normalized_coordinates=True)],
                       features=['2d-array-texture','slice-selection','slice-clamp','edge-clamp','spatial-filter',precision,filtering])
        rows=[];expected=[]
        for x,y in pixels:
            level=(x//4)%2;layer=slices[(x+y)%5];size=4>>level;u=(x%4+.5)/4;v=((x//8+y)%4+.5)/4
            rows.append([u,v,layer,level]);expected.extend(array_texel(level,layer,math.floor(u*size),math.floor(v*size)))
        render('array-sample-level','texture_kinds','fullscreen','array_sample_level',pack('e',expected),buffers=coords_blob(rows),format='rgba16float',
               textures=[dict(slot=3,type='2d-array',width=4,height=4,layers=3,format='rgba16float',input=array_inputs[0],mip_inputs=array_inputs[1:])],
               samplers=[dict(slot=1,filter='nearest',mip_filter='nearest',address='clamp-to-edge',normalized_coordinates=True)],
               features=['2d-array-texture','explicit-level','mip-levels','slice-clamp'])
        rows=[];expected=[]
        for x,y in pixels:
            level=(x//4)%2;layer=(x+y)%3;size=4>>level;tx=x%size;ty=(x//8+y)%size
            rows.append([tx,ty,layer,level]);expected.extend(array_texel(level,layer,tx,ty))
        render('array-read','texture_kinds','fullscreen','array_read',pack('e',expected),buffers=coords_blob(rows),format='rgba16float',
               textures=[dict(slot=3,type='2d-array',width=4,height=4,layers=3,format='rgba16float',input=array_inputs[0],mip_inputs=array_inputs[1:])],
               features=['2d-array-texture','texel-read','mip-levels','all-slices'])
        rows=[];expected=[]
        for x,y in pixels:
            layer=slices[(x+y)%5];i=x%4;j=(x//4+y)%4;rows.append([(i+.75)/4,(j+.75)/4,layer,0])
            expected.extend(array_texel(0,layer,di,dj)[1] for di,dj in ((i,j+1),(i+1,j+1),(i+1,j),(i,j)))
        render('array-gather','texture_kinds','fullscreen','array_gather',pack('e',expected),buffers=coords_blob(rows),format='rgba16float',
               textures=[dict(slot=3,type='2d-array',width=4,height=4,layers=3,format='rgba16float',input=array_inputs[0])],
               samplers=[dict(slot=1,filter='nearest',address='clamp-to-edge',normalized_coordinates=True)],
               features=['2d-array-texture','gather','component-y','edge-clamp','slice-clamp'])
        render('array-size','texture_kinds','fullscreen','array_size',pack('e',[v for x,y in pixels for v in (4>>(x%2),4>>(x%2),3,2)]),format='rgba16float',
               textures=[dict(slot=3,type='2d-array',width=4,height=4,layers=3,format='rgba16float',input=array_inputs[0],mip_inputs=array_inputs[1:])],
               features=['2d-array-texture','size-query','array-size-query','mip-count-query'])
        depth_levels=[[(x+8*y+1)/128 for y in range(8) for x in range(8)],[.5+(x+4*y+1)/64 for y in range(4) for x in range(4)]]
        depth_inputs=[blob(f'depth-source-{level}',pack('f',values)) for level,values in enumerate(depth_levels)]
        rows=[];expected=[]
        for x,y in pixels:
            level=(x//8)%2;size=8>>level;tx=x%size;ty=y%size
            rows.append([tx,ty,0,level]);expected.extend([depth_levels[level][ty*size+tx],tx,ty,1])
        render('depth-read','texture_kinds','fullscreen','depth_read',pack('e',expected),buffers=coords_blob(rows),format='rgba16float',
               textures=[dict(slot=3,width=8,height=8,format='depth32float',input=depth_inputs[0],mip_inputs=depth_inputs[1:])],
               features=['depth-texture','depth-read','mip-levels','depth-in-x'])
        for compare,test in (('less',lambda r,d:r<d),('lessequal',lambda r,d:r<=d)):
            rows=[];expected=[]
            for x,y in pixels:
                i=x%8;j=(x//8+y)%8;d=depth_levels[0][j*8+i];ref=d+(((x+y)%3)-1)/256
                result=1.0 if test(ref,d) else 0.0
                rows.append([(i+.5)/8,(j+.5)/8,ref,0]);expected.extend([result,result,ref,1])
            render(f'depth-compare-{compare}','texture_kinds','fullscreen','depth_compare',pack('e',expected),buffers=coords_blob(rows),format='rgba16float',
                   textures=[dict(slot=3,width=8,height=8,format='depth32float',input=depth_inputs[0])],
                   samplers=[dict(slot=1,filter='nearest',address='clamp-to-edge',normalized_coordinates=True,compare=compare)],
                   features=['depth-texture','sample-compare','explicit-level-compare','reference-ties',compare])
        rows=[];expected=[]
        for x,y in pixels:
            i=x%8;j=(x//8+y)%8;rows.append([(i+.75)/8,(j+.75)/8,0,0]);expected.extend([depth_levels[0][j*8+i]]*2+[0,1])
        render('depth-sample','texture_kinds','fullscreen','depth_sample',pack('e',expected),buffers=coords_blob(rows),format='rgba16float',
               textures=[dict(slot=3,width=8,height=8,format='depth32float',input=depth_inputs[0])],
               samplers=[dict(slot=1,filter='nearest',address='clamp-to-edge',normalized_coordinates=True)],
               features=['depth-texture','depth-sample','depth-gather'])
        cube_levels=[[[(f+1)/8,(i+1)/4,(j+1)/4,1.0] for f in range(6) for j in range(2) for i in range(2)],
                     [[(f+1)/8,.125,.875,.5] for f in range(6)]]
        cube_inputs=[blob(f'cube-source-{level}',pack('e',[v for c in colors for v in c])) for level,colors in enumerate(cube_levels)]
        def cube_direction(face,sc,tc):
            return [(1,-tc,-sc),(-1,-tc,sc),(sc,1,tc),(sc,-1,-tc),(sc,-tc,1),(-sc,-tc,-1)][face]
        for mode in ('implicit','level'):
            rows=[];expected=[]
            for x,y in pixels:
                face=(x+y)%6;i=(x//6)%2;j=(x//12+y)%2;level=0 if mode=='implicit' else (x//3)%2;scale=[1,2,.5][x%3]
                size=2>>level;ti=min(i*size//2,size-1);tj=min(j*size//2,size-1)
                rows.append([scale*c for c in cube_direction(face,i-.5,j-.5)]+[-1 if mode=='implicit' else level])
                expected.extend(cube_levels[level][(face*size+tj)*size+ti])
            render(f'cube-sample-{mode}','texture_kinds','fullscreen','cube_sample',pack('e',expected),buffers=coords_blob(rows),format='rgba16float',
                   textures=[dict(slot=3,type='cube',width=2,height=2,layers=6,format='rgba16float',input=cube_inputs[0],mip_inputs=cube_inputs[1:])],
                   samplers=[dict(slot=1,filter='nearest',mip_filter='none' if mode=='implicit' else 'nearest',address='clamp-to-edge',normalized_coordinates=True)],
                   features=['cube-texture','face-selection','direction-scale',mode+'-lod'])
        # #105 N4: pixel-coordinate samplers (pixel_samplers.metal) on an 8x4 rgba16float texture. Texel (x, y) is
        # ((x+1)/8, (y+1)/8, (x+y)/16, 1-x/16); coordinates are multiples of 1/4 texel, so every filter weight is a
        # multiple of 1/16 and every expected value is exact in half. Clamp-to-zero reads (0,0,0,0) outside the texture.
        pw,ph=8,4
        pcolors=[[(x+1)/8,(y+1)/8,(x+y)/16,1-x/16] for y in range(ph) for x in range(pw)]
        ptexture=dict(slot=3,width=pw,height=ph,format='rgba16float',input=blob('pixel-source',pack('e',[v for c in pcolors for v in c])))
        upoints=[-1.75,-.5,0,.25,.5,.75,1,1.5,2.25,3.5,4,5.75,7,7.5,7.75,8,8.5,9.25]
        vpoints=[-1,-.25,0,.5,1.25,2,2.75,3.5,4,4.75,6]
        def ptexel(x,y,address):
            if address=='clamp-to-zero' and not (0<=x<pw and 0<=y<ph):return [0.0]*4
            return pcolors[min(max(y,0),ph-1)*pw+min(max(x,0),pw-1)]
        def psample(u,v,filtering,address,ox=0,oy=0):
            if filtering=='nearest':return ptexel(math.floor(u)+ox,math.floor(v)+oy,address)
            tx=u-.5;ty=v-.5;i=math.floor(tx)+ox;j=math.floor(ty)+oy;a=tx-math.floor(tx);bb=ty-math.floor(ty)
            c00,c10,c01,c11=(ptexel(i+di,j+dj,address) for dj in (0,1) for di in (0,1))
            return [(1-a)*(1-bb)*c00[k]+a*(1-bb)*c10[k]+(1-a)*bb*c01[k]+a*bb*c11[k] for k in range(4)]
        ppoints=[(upoints[i%len(upoints)],vpoints[(i//len(upoints))%len(vpoints)]) for i in range(len(upoints)*len(vpoints))]
        prows=[[*ppoints[(y*64+x)%len(ppoints)],0,0] for y in range(8) for x in range(64)]
        for fragment,filtering,address,offset,lower in [('pixel_sample','nearest','clamp-to-edge',(0,0),False),
                                                        ('pixel_sample','nearest','clamp-to-zero',(0,0),False),
                                                        ('pixel_sample','linear','clamp-to-edge',(0,0),False),
                                                        ('pixel_sample','linear','clamp-to-zero',(0,0),False),
                                                        ('pixel_sample_offset','linear','clamp-to-zero',(-1,2),False),
                                                        ('pixel_sample_offset','nearest','clamp-to-edge',(-1,2),False),
                                                        ('pixel_constexpr','linear','clamp-to-edge',(0,0),True)]:
            expected=[v for row in prows for v in psample(row[0],row[1],filtering,address,*offset)]
            name=fragment.replace('_','-')+f'-{filtering}-{address.split("-")[-1]}'
            extra=dict(lower_constexpr_pixel_samplers=True) if lower else dict(samplers=[dict(slot=1,filter=filtering,address=address,normalized_coordinates=False)])
            render(name,'pixel_samplers','fullscreen',fragment,pack('e',expected),buffers=coords_blob(prows),format='rgba16float',
                   textures=[ptexture],**extra,
                   features=['pixel-coordinate-sampler','constexpr-sampler' if lower else 'bound-sampler',filtering,address]+(['texel-offset'] if offset!=(0,0) else []))
        for filtering,address in (('nearest','clamp-to-zero'),('linear','clamp-to-edge')):
            expected=[c for u,w in ppoints for oy in (0,1) for c in psample(u,w,filtering,address,0,oy)]
            compute(f'pixel-kernel-{filtering}-{address.split("-")[-1]}','pixel_kernel',
                    {0:pack('f',[c for u,v in ppoints for c in (u,v,0,0)]),1:bytes(len(ppoints)*32)},1,pack('f',expected),len(ppoints),66,
                    library='pixel_samplers',textures=[dict(ptexture,slot=0)],
                    samplers=[dict(slot=0,filter=filtering,address=address,normalized_coordinates=False)],
                    features=['pixel-coordinate-sampler','bound-sampler','kernel-sampling','texel-offset',filtering,address])
        # #218: filter::bicubic (WallpaperSequoiaExtension's drawFragment), as the SPIR-V route's
        # lower_pixel_bicubic_sample filters it: Catmull-Rom weights of the fraction of c - 0.5 over 4^2 texels from
        # floor(c - 0.5) - 1, through the address mode. Both sample at half-texel steps (weights multiples of 1/16), the
        # half case texels that are multiples of 1/4, the float kernel the texture above, so every expected value is
        # exact in its format. Apple's GPU filters with less precision at quarter-texel steps (39 of 198 float samples
        # of the texture above differ by up to 3e-4) and under clamp-to-zero beside the edge (3 of 140, 2.4e-4).
        def cubic(t):return [-.5*t+t*t-.5*t**3,1-2.5*t*t+1.5*t**3,.5*t+2*t*t-1.5*t**3,-.5*t*t+.5*t**3]
        def bsample(u,v,texel):
            i=math.floor(u-.5);j=math.floor(v-.5);wx=cubic(u-.5-i);wy=cubic(v-.5-j);out=[0.0]*4
            for dj in range(4):
                for di in range(4):
                    c=texel(i+di-1,j+dj-1)
                    for k in range(4):out[k]+=wx[di]*wy[dj]*c[k]
            return out
        qcolors=[[(x%4)/4,(y%4)/4,((x+y)%4)/4,1-(x%2)/2] for y in range(ph) for x in range(pw)]
        qtexture=dict(ptexture,input=blob('bicubic-source',pack('e',[v for c in qcolors for v in c])))
        def qtexel(x,y):return qcolors[min(max(y,0),ph-1)*pw+min(max(x,0),pw-1)]
        hu=[-1.5,-.5,0,.5,1,1.5,2,3.5,4,6,7,7.5,8,9];hv=[-1,-.5,0,.5,1,2,2.5,3.5,4,5]
        hpoints=[(hu[i%len(hu)],hv[(i//len(hu))%len(hv)]) for i in range(len(hu)*len(hv))]
        hrows=[[*hpoints[(y*64+x)%len(hpoints)],0,0] for y in range(8) for x in range(64)]
        render('bicubic-constexpr-edge','pixel_samplers','fullscreen','bicubic_constexpr',
               pack('e',[v for row in hrows for v in bsample(row[0],row[1],qtexel)]),buffers=coords_blob(hrows),
               format='rgba16float',textures=[qtexture],lower_constexpr_pixel_samplers=True,
               features=['bicubic-filter','constexpr-sampler','normalized-coordinates','half-texture','clamp-to-edge'])
        compute('bicubic-pixel-kernel-edge','bicubic_pixel_kernel',{0:pack('f',[c for u,v in hpoints for c in (u,v,0,0)]),1:bytes(len(hpoints)*16)},1,
                pack('f',[c for u,v in hpoints for c in bsample(u,v,lambda x,y:ptexel(x,y,'clamp-to-edge'))]),len(hpoints),70,
                library='pixel_samplers',textures=[dict(ptexture,slot=0)],lower_constexpr_pixel_samplers=True,
                features=['bicubic-filter','constexpr-sampler','pixel-coordinate-sampler','kernel-sampling','clamp-to-edge'])
        inverse=runpy.run_path(str(HERE/'inverse_trig.py'))
        for mode in ('fast','precise'):
            for operation in inverse['OPERATIONS']:
                values=inverse['inputs'](mode,operation);expected=[row[2] for row in inverse['oracle'](mode,operation)]
                name=f'{mode}-{operation}-domain'
                compute(name,name.replace('-','_'),{0:pack('f',values),1:bytes(len(values)*4)},1,pack('f',expected),
                        len(values),math.gcd(len(values),64),library='inverse_trig',
                        features=['inverse-trigonometry',mode+'-math','unit-domain-boundaries','decimal80-oracle',operation])
                cases[-1].update(comparison='inverse_trig_accuracy',inverse_trig_mode=mode,inverse_trig_operation=operation,
                                 oracle='Decimal80; MSL tables 8.1/8.2 acos/asin/atan ULP contract')
        for precision,fmt in (('half','e'),('float','f')):
            grid=[i/64 for i in range(-8,73)]+[.5,15.5/31,16.5/31,31.5/63,32.5/63]
            vectors=[[grid[k%len(grid)],grid[(k*7+3)%len(grid)],grid[(k*13+5)%len(grid)],0] for k in range(256)]
            # Measured on Apple's GPU: the saturated value times 2^n-1 is rounded to float32, then to nearest even.
            def unorm(v,bits):return round(struct.unpack('<f',struct.pack('<f',min(max(v,0.0),1.0)*((1<<bits)-1)))[0])
            def stored(v):return struct.unpack('<'+fmt,struct.pack('<'+fmt,v))[0]
            packed=[unorm(stored(v[0]),5)|unorm(stored(v[1]),6)<<5|unorm(stored(v[2]),5)<<11 for v in vectors]
            compute(f'pack-unorm565-{precision}',f'pack_unorm565_{precision}',{0:pack(fmt,[c for v in vectors for c in v]),1:bytes(512)},1,
                    pack('H',packed),256,64,library='inverse_trig',
                    features=['unorm565-pack','saturation','round-to-nearest-even','component-bit-layout',precision])
        # #631: pack/unpack of unorm/snorm 4x8 and 2x16 (MSL 6.15.1; the SPIR-V route's GLSL.std.450 Pack*/Unpack*, which
        # Mesa turns into the same NIR opcodes): the clamped value times 2^n-1 (snorm 2^(n-1)-1) rounded to float32, then
        # to nearest even; unpack is the quotient rounded to float32 (snorm clamped at -1), for half then to half.
        def f32(v):return struct.unpack('<f',struct.pack('<f',v))[0]
        def qnorm(v,bits,signed):
            m=(1<<(bits-1))-1 if signed else (1<<bits)-1
            return round(f32(min(max(v,-1.0 if signed else 0.0),1.0)*m))&((1<<bits)-1)
        ngrid=([i/64 for i in range(-80,81)]+[(j+.5)/255 for j in range(0,255,17)]+[(j+.5)/127 for j in range(-127,127,13)]
              +[(j+.5)/65535 for j in (0,1,32767,65533)]+[(j+.5)/32767 for j in (-32767,-1,0,32766)]+[-0.0,1e-30,-1e-30])
        for precision,fmt in (('half','e'),('float','f')):
            def stored(v):return struct.unpack('<'+fmt,struct.pack('<'+fmt,v))[0]
            nvec=[[stored(ngrid[(k*m+o)%len(ngrid)]) for m,o in ((1,0),(7,3),(13,5),(29,11))] for k in range(256)]
            words=[]
            for v in nvec:
                words+=[sum(qnorm(c,8,False)<<(8*l) for l,c in enumerate(v)),sum(qnorm(c,8,True)<<(8*l) for l,c in enumerate(v)),
                        qnorm(v[0],16,False)|qnorm(v[1],16,False)<<16,qnorm(v[2],16,False)|qnorm(v[3],16,False)<<16,
                        qnorm(v[0],16,True)|qnorm(v[1],16,True)<<16,qnorm(v[2],16,True)|qnorm(v[3],16,True)<<16]
            compute(f'pack-norm-{precision}',f'pack_norm_{precision}',{0:pack(fmt,[c for v in nvec for c in v]),1:bytes(len(words)*4)},1,
                    pack('I',words),len(nvec),64,library='inverse_trig',
                    features=['unorm4x8-pack','snorm4x8-pack','unorm2x16-pack','snorm2x16-pack','saturation',
                              'round-to-nearest-even','component-bit-layout',precision])
            nsrc=([b*0x01010101 for b in range(256)]+[i|((255-i)<<8)|((i^0x55)<<16)|(((i*73)&255)<<24) for i in range(256)]
                 +[0x7fff8000,0x80017fff,0xffff0000,0x0000ffff,0x80008000,0x7fff7fff,0x00010001,0xfffefffe])
            def sgn(x,bits):return x-(1<<bits) if x>>(bits-1) else x
            def nout(q):return half_value(f32(q)) if precision=='half' else f32(q)
            nexp=[]
            for w in nsrc:
                nexp+=[nout(max(sgn((w>>(8*l))&255,8)/127,-1.0)) for l in range(4)]
                nexp+=[nout((w&0xffff)/65535),nout((w>>16)/65535)]
                nexp+=[nout(max(sgn(w&0xffff,16)/32767,-1.0)),nout(max(sgn(w>>16,16)/32767,-1.0))]
            compute(f'unpack-norm-{precision}',f'unpack_norm_{precision}',{0:pack('I',nsrc),1:bytes(len(nexp)*4)},1,
                    pack('f',nexp),len(nsrc),8,library='inverse_trig',
                    features=['snorm4x8-unpack','unorm2x16-unpack','snorm2x16-unpack','snorm-clamp','channel-isolation',precision])
        fast_math=runpy.run_path(str(HERE/'fast_transcendentals.py'))
        for operation in ('exp','log','log2','sin','cos','tanh'):
            values=fast_math['inputs'](operation);expected=[row[2] for row in fast_math['oracle'](operation)]
            name='fast-'+operation+'-normal-domain'
            compute(name,name.replace('-','_'),{0:pack('f',values),1:bytes(len(values)*4)},1,pack('f',expected),
                    len(values),math.gcd(len(values),64),library='fast_transcendentals',
                    features=['fast-math','normal-domain','exponent-and-mantissa-boundaries','near-zero-exp','decimal80-oracle',operation])
            cases[-1].update(comparison='fast_transcendental_accuracy',fast_transcendental_operation=operation,
                             oracle='Decimal80; MSL table8.2 per-operation ULP/absolute error contract')
        # fast::sincos (air.fast_sincos.f32, WallpaperSequoiaExtension's drawVertex): the returned sine and the cosine
        # written through the pointer, each against fast::sin's and fast::cos's contract on their inputs.
        for operation in ('sin','cos'):
            values=fast_math['inputs'](operation);expected=[row[2] for row in fast_math['oracle'](operation)]
            name='fast-sincos-'+operation+'-normal-domain'
            compute(name,name.replace('-','_'),{0:pack('f',values),1:bytes(len(values)*4),2:bytes(len(values)*4)},1,
                    pack('f',expected),len(values),math.gcd(len(values),64),library='fast_transcendentals',
                    features=['fast-math','normal-domain','pointer-result','decimal80-oracle','sincos',operation])
            cases[-1].update(comparison='fast_transcendental_accuracy',fast_transcendental_operation=operation,
                             oracle='Decimal80; MSL table8.2 per-operation ULP/absolute error contract')
        # #869: fast::tan and precise::tan (air.fast_tan.f32, air.tan.f32; Stats 3.1.0's GPUStressTest kernel) on
        # [-pi, pi], against MSL table 8.2's sin/cos bound carried through the quotient.
        tangent=runpy.run_path(str(HERE/'tangent.py'))
        for mode in tangent['MODES']:
            values=tangent['inputs'](mode);expected=[row[2] for row in tangent['oracle'](mode)]
            name=mode+'-tan-domain'
            compute(name,name.replace('-','_'),{0:pack('f',values),1:bytes(len(values)*4)},1,pack('f',expected),
                    len(values),math.gcd(len(values),64),library='tangent',
                    features=['tangent',mode+'-math','pole-neighbourhood','decimal80-oracle'])
            cases[-1].update(comparison='tangent_accuracy',tangent_mode=mode,
                             oracle='Decimal80; MSL table8.2 sin/cos absolute bound through the quotient' if mode=='fast'
                             else 'Decimal80 with exact reduction; MSL table8.1 6 ulp (Intel)')
        # #890: precise::sin and precise::cos (air.sin.f32, air.cos.f32) over the float range, 4 ulp (MSL table 8.1).
        precise_trig=runpy.run_path(str(HERE/'precise_trig.py'))
        for operation in precise_trig['OPERATIONS']:
            values=precise_trig['inputs']();expected=[row[2] for row in precise_trig['oracle'](operation)]
            name='precise-'+operation+'-domain'
            compute(name,name.replace('-','_'),{0:pack('f',values),1:bytes(len(values)*4)},1,pack('f',expected),
                    len(values),math.gcd(len(values),64),library='precise_trig',
                    features=['precise-math','large-argument-reduction','pi-over-2-neighbourhood','decimal80-oracle',operation])
            cases[-1].update(comparison='precise_trig_accuracy',precise_trig_operation=operation,
                             oracle='Decimal80 with exact reduction; MSL table8.1 4 ulp (Intel)')
        # #889: precise::fmod (air.fmod.f32, air.fmod.f16), exact for every quotient up to FLT_MAX / 2^-149.
        precise_fmod=runpy.run_path(str(HERE/'precise_fmod.py'))
        for precision in precise_fmod['PRECISIONS']:
            pairs=precise_fmod['inputs'](precision);fmt='f' if precision=='float' else 'e'
            name='precise-fmod-'+precision+'-domain'
            compute(name,name.replace('-','_').replace('_domain',''),
                    {0:pack(fmt,[x for x,_ in pairs]),1:pack(fmt,[y for _,y in pairs]),2:bytes(len(pairs)*struct.calcsize(fmt))},
                    2,pack(fmt,precise_fmod['oracle'](precision)),len(pairs),math.gcd(len(pairs),64),library='precise_fmod',
                    features=['precise-math','large-quotient','signed-zero','exact-rational-oracle',precision]+(['subnormal'] if precision=='half' else []))
            cases[-1].update(oracle='exact rational x - y trunc(x / y); MSL table8.1 0 ulp')
        half_math=runpy.run_path(str(HERE/'half_transcendental.py'))
        for operation in ('exp','log','log2'):
            values=half_math['inputs'](operation)
            expected=[row[2] for row in half_math['oracle'](operation)]
            name='half-'+operation+'-normal-domain'
            compute(name,name.replace('-','_'),{0:pack('f',values),1:bytes(len(values)*4)},1,
                    pack('f',expected),len(values),math.gcd(len(values),64),library='semantics',
                    features=['half-transcendental','exhaustive-declared-domain','normal-finite-results','independent-decimal-80',operation])
            cases[-1].update(comparison='half_transcendental_accuracy',half_math_operation=operation,
                             oracle='Decimal80; MSL table8.3 one binary16 ULP; exact zero/one anchors')
        root_pool=[struct.unpack('<e',struct.pack('<H',bits))[0] for bits in range(0x7c00)]+[-0.0,math.inf,1.0,4.0]
        for operation,width in [('sqrt',1),('sqrt',3),('rsqrt',1)]:
            values=[root_pool[(row+c)%len(root_pool)] for row in range(len(root_pool)) for c in range(width)]
            expected=[half_value(math.sqrt(v) if operation=='sqrt' else
                       math.copysign(math.inf,v) if v==0 else 1/math.sqrt(v)) for v in values]
            name=f'half{width}-{operation}-exhaustive'
            compute(name,name.replace('-','_'),{0:pack('f',values),1:bytes(len(values)*4)},1,
                    pack('f',expected),len(root_pool),4,library='semantics',
                    features=['all-positive-finite-half-inputs','signed-zero','infinity','correct-rounding',operation,str(width)])
        for precision in ('float','half'):
            name=precision+'-strict-sign'
            compute(name,name.replace('-','_'),{0:pack('I',[0x80000000,0,0xff800000,0x7f800000,0xc0500000,0x40500000,0x7fc00000,0xffc00000]),1:bytes(32)},1,
                    pack('f',[-0.0,0.0,-1,1,-1,1,0.0,0.0]),8,8,library='semantics',features=['strict-sign','signed-zero','infinity','nan'])
        # Nearest indexing uses exact pixel centers and integer floor division;
        # linear channel ramps yield integral bytes at these output dimensions.
        sampler_pixels = bytes(v for y in range(4) for x in range(4) for v in (x*64, y*64, 0, 255))
        for mode in ('edge', 'repeat', 'mirror', 'zero', 'linear'):
            expected = bytearray()
            for y in range(8):
                for x in range(64):
                    if mode == 'linear':
                        expected += bytes((min(192, max(0, 4*x-30)), min(192, max(0, 32*y-16)), 0, 255))
                        continue
                    ix, iy = ((2*x+1)*3-128)//32, ((2*y+1)*3-16)//4
                    if mode == 'zero' and (not 0 <= ix < 4 or not 0 <= iy < 4):
                        expected += bytes(4)
                        continue
                    if mode == 'repeat': ix, iy = ix % 4, iy % 4
                    elif mode == 'mirror': ix, iy = min(ix % 8, 7-ix % 8), min(iy % 8, 7-iy % 8)
                    else: ix, iy = min(3, max(0, ix)), min(3, max(0, iy))
                    expected += bytes((ix*64, iy*64, 0, 255))
            fragment = 'linear_edge' if mode == 'linear' else 'nearest_'+mode
            render('constexpr-'+mode, 'samplers', 'fullscreen', fragment, expected,
                   texture=dict(input=blob('sampler-ramp-'+mode, sampler_pixels), width=4, height=4, format='rgba8unorm', slot=0,
                                sampler='constexpr'), features=['constexpr-sampler', mode])
        floats = [-8.0, -1.5, -0.25, 0.0, 0.25, 1.0, 8.0, 32.0] * 2
        vector_expected = bytearray()
        for i in range(0, 16, 4):
            vector_expected += pack('f', [x * 2 + 0.5 for x in floats[i:i+4]])
            vector_expected += pack('f', [x * 2 for x in floats[i:i+4]])  # Exact in half.
            vector_expected += pack('I', [((x * 7) & 0xffffffff) ^ 0x5a for x in uints[i:i+4]])
        compute('vector-splats', 'vector_splats', {0: pack('f', floats), 1: pack('I', uints), 2: bytes(192)},
                2, vector_expected, 4, 4, library='semantics', features=['vector-splats', 'fp32', 'fp16', 'u32-wrap'])
        for width in (2,3):
            compute('subgroup-sum'+str(width),'subgroup_sum'+str(width),
                    {0:pack('f',[1.,-1.]*32),1:pack('I',[0xdeadbeef]*(64*width))},1,
                    pack('f',([0.,1.] if width==2 else [0.,1.,1.])*64),64,64,
                    library='semantics',features=['subgroup-vector-sum','complete-even-subgroups','width-normalization',str(width)])
        shuffle_values=[(i*7+c*11)%127-63 for i in range(128) for c in range(4)]
        compute('subgroup-fill-half4','subgroup_fill_half4',
                {0:pack('e',shuffle_values),1:pack('I',[0xdeadbeef]*(64*4*4))},1,bytes(64*4*4*4),64,64,
                library='semantics',features=['subgroup-fill-down','half4','distinct-lanes','independent-memory-lookup','delta-zero-one-last-width'])
        compute('subgroup-fill-half4-windows','subgroup_fill_half4_windows',
                {0:pack('e',shuffle_values),1:pack('I',[0xdeadbeef]*(64*4*4))},1,bytes(64*4*4*4),64,64,
                library='semantics',features=['subgroup-fill-down','half4','four-lane-windows','independent-memory-lookup','delta-zero-one-last-width'])
        # Alternating +/-1 sums to zero in every complete even-width subgroup.
        # XOR 1 exchanges neighbors; lane zero is +1, independently of width.
        compute('subgroup-ops', 'subgroup_ops', {0: pack('f', [1.0, -1.0] * 32), 1: bytes(256)}, 1,
                pack('I', [7] * 64), 64, 64, library='semantics',
                features=['subgroup-reduction', 'subgroup-shuffle', 'subgroup-shuffle-xor'])
        # The exact products differ from a separately rounded multiply plus add.
        values = [1 + 2**-13, 1 - 2**-13, -1, 4097, 4097, -16785408]
        compute('fused-rounding', 'fused', {0: pack('f', values), 1: bytes(8)}, 1,
                pack('f', [-2**-26, 1]), 2, 2, library='semantics', features=['required-fma-rounding'])
        values = [float('nan'), 0, 0, float('nan'), float('nan'), float('nan'), -0.0, 0.0,
                  1, 2, 2, 1, float('inf'), float('inf'), -float('inf'), float('inf')]
        compute('nan-comparisons', 'compare_nan', {0: pack('f', values), 1: bytes(32)}, 1,
                pack('I', [42, 42, 42, 25, 22, 42, 25, 22]), 8, 8, library='semantics',
                features=['ordered-unordered-comparisons', 'NaN', 'infinity', 'signed-zero'])
        # #105 N4: a visible-function reference resolved from the pipeline's linked functions (linked_functions.metal,
        # visible_functions.metal): edge_fn of another library as custom_fn. Every value is a multiple of 1/64 below 8, so
        # each product and sum is exact in float.
        lk=[0.5,1,1.5,2, 0.25,0,0,0]
        lsrc=[((i*5)%17-8)/8 for i in range(64)]
        ltable=[(1,0,0,1),(0,1,0,1),(0,0,1,1),(0.5,0.25,0.125,1)]
        def ledge(i):
            px,py=(i%4)*0.375-0.5,(i//4)*0.375-0.5
            qx,qy=min(max(px,0),1),min(max(py,0),1)
            t=int(qx*3+0.5);c=lsrc[4*i:4*i+4];s=lsrc[4*t:4*t+4][::-1]
            return [c[j]*lk[j]+ltable[t][j]*qy+s[j]*lk[4] for j in range(4)]
        for lmode in (0,1):
            compute(f'linked-visible-fn-{lmode}','linked_kernel',{0:pack('f',lk),1:pack('f',lsrc),2:bytes(256)},2,
                    pack('f',[v*(2 if lmode else 1) for i in range(16) for v in ledge(i)]),16,16,{'0':lmode},library='linked_functions',
                    linked=[dict(library='libraries/visible_functions.metallib',function='edge_fn',symbol='custom_fn')],
                    features=['visible-function-reference','linked-function','specialized-name','linked-module-constant-table','function-constant'])
        # #105 N4: constant buffers 16 and 30 (high_constant_buffers.metal), as cnnNeuron's buffer(30): x*scale+bias, ReLU
        # when mode.x is 1, plus a table entry. Multiples of 1/8 below 16, so every value is exact in float.
        hin=[((i*7)%23-11)/8 for i in range(64)]
        hparams=[0.5,1.5,-2,1, 0.25,-0.75,1,0]
        hlut=[1,0.5,-0.25,2, 0,1,0,-1, 0.125,0,0,0, -3,0.25,0.5,1]
        for hmode in (0,1):
            hv=[]
            for i in range(16):
                for j in range(4):
                    v=hin[4*i+j]*hparams[j]+hparams[4+j]
                    if hmode==1:v=max(v,0.0)
                    hv.append(v+hlut[4*(i%4)+j])
            compute(f'high-constant-buffers-{hmode}','high_constant_buffers',
                    {0:pack('f',hin),1:bytes(256),16:pack('f',hlut),30:pack('f',hparams)+pack('I',[hmode,0,0,0])},1,pack('f',hv),16,16,
                    library='high_constant_buffers',features=['constant-buffer-30','constant-buffer-16','address-table','struct-constant-buffer'])
        # #105 N4 (#238): uniform<T> values (uniform_values.metal): out[i] = (flip ? ~r : r) + 3n + m, r = sum_{j<n} i*j + k.
        for uflip in (0,1):
            un,um,uk=11,40000,0x9e3779b9
            uv=[]
            for i in range(64):
                r=(i*un*(un-1)//2+un*uk)&0xffffffff
                uv.append(((~r if uflip else r)+3*un+um)&0xffffffff)
            compute(f'uniform-values-{uflip}','uniform_values',{0:struct.pack('<HHIB3x',un,um,uk,uflip),1:bytes(256)},1,pack('I',uv),64,64,
                    library='uniform_values',features=['uniform-type','make-uniform','is-uniform-i1-i16-i32-v2i16','llvm-assume'])
        # #105 N4 (#244): 195 function constants at indices 0..242 (many_constants.metal), more than a recipe holds (128),
        # as VideoToolbox's VTMTSComputeFunction1x1. Type by declaration position k: k%13 <6 float, <10 int, <12 bool, else uint.
        mindex=[i for i in range(243) if i%5!=3]
        mtype=lambda k:'float' if k%13<6 else 'int' if k%13<10 else 'bool' if k%13<12 else 'uint'
        for mset in (0,1):
            mvals={};mbits=[]
            for k,i in enumerate(mindex):
                t=mtype(k)
                if t=='float':v=(-1)**(k+mset)*(k+1+mset*3)/8;b=struct.unpack('<I',struct.pack('<f',v))[0]
                elif t=='int':v=(k*37+mset*1001)*(-1 if (k+mset)%2 else 1);b=v&0xffffffff
                elif t=='bool':v=(k+mset)%2;b=v
                else:v=0x80000000+k*65537+mset;b=v
                mvals[str(i)]=v;mbits.append(b)
            compute(f'many-constants-{mset}','many_constants',{0:bytes(4*len(mindex))},0,pack('I',mbits),4,4,mvals,
                    library='many_constants',features=['function-constant','more-than-128-function-constants','function-constant-index-242',
                                                       'float-int-bool-uint-constants'])
    return {'schema': 1, 'byte_order': 'little', 'cases': cases,
            'deferred_features': ['NaN/Inf arithmetic', 'subgroup operations beyond full-group sum/shuffle', 'argument buffers', 'framebuffer fetch',
                                  'derivatives', 'blend modes', 'XR formats', 'atomics beyond relaxed integer add',
                                  'other desktop pipeline bindings', 'Surface 25G241 runtime-generated AIR']}


def verify(out):
    manifest = json.loads((out / 'cases.json').read_text())
    native = json.loads((out / 'native.json').read_text())
    expected_ids = [case['id'] for case in manifest['cases']]
    if len(set(expected_ids)) != len(expected_ids) or [r['id'] for r in native['cases']] != expected_ids:
        raise ValueError('native case inventory mismatch')
    results = []
    for case, execution in zip(manifest['cases'], native['cases']):
        actual = (out / 'outputs' / (case['id'] + '.bin')).read_bytes()
        expected = (out / case['expected']).read_bytes()
        passed = execution['completed'] is True and execution['bytes'] == len(actual) and compare(case, actual, expected)
        results.append({'id': case['id'], 'pass': passed, 'bytes': len(actual),
                        'actual_sha256': sha(actual), 'expected_sha256': sha(expected)})
    return {'pass': bool(results) and all(r['pass'] for r in results), 'cases': results}


def collect_libraries(out, sources, preserve_originals=False):
    inventory = []
    for label, path in sources:
        data = path.read_bytes()
        library = {'name': label, 'source': str(path), 'source_sha256': sha(data), 'source_bytes': len(data), 'slices': []}
        if preserve_originals:
            original = out/'originals'/f'{label}.metallib'
            original.write_bytes(data)
            library['original_file'] = str(original.relative_to(out))
        for slice_name, sliced in air_slices(data):
            target = out / 'libraries' / (label + ('' if slice_name == 'thin' else '-' + slice_name) + '.metallib')
            target.write_bytes(sliced)
            functions = parse_metallib(sliced)
            records = []
            for i, record in enumerate(functions):
                blob = record.pop('blob')
                relative = f'air/{label}-{slice_name}-{i:04d}.air'
                (out / relative).write_bytes(blob)
                records.append(dict(record, file=relative))
            library['slices'].append({'name': slice_name, 'file': str(target.relative_to(out)),
                                      'sha256': sha(sliced), 'functions': records})
        inventory.append(library)
    return inventory


def inventory_only(args):
    """Extract installed AIR with provenance; no toolchain or Metal device needed."""
    source_root = args.system_root.resolve()
    version_path = source_root/'System/Library/CoreServices/SystemVersion.plist'
    version_bytes = version_path.read_bytes()
    version = plistlib.loads(version_bytes)
    sources = [(name, source_root/path.relative_to('/')) for name, path in SYSTEM_LIBS.items()]
    out = args.output.resolve()
    out.mkdir(parents=True, exist_ok=False)
    for folder in ('libraries', 'air', 'originals', 'sources'):
        (out/folder).mkdir()
    inventory = collect_libraries(out, sources, preserve_originals=True)
    save_json(out/'inventory.json', inventory)
    (out/'sources/SystemVersion.plist').write_bytes(version_bytes)
    for name in ('corpus.py', 'compare.py', 'pins.json'):
        shutil.copyfile(HERE/name, out/'sources'/name)
    save_json(out/'provenance.json', {
        'schema': 1, 'mode': 'inventory-only', 'system_root': str(source_root),
        'os': version, 'python': sys.version,
        'pins': json.loads((HERE/'pins.json').read_text()),
        'native_execution': False,
    })
    save_json(out/'files.json', {str(p.relative_to(out)): sha(p.read_bytes())
                               for p in sorted(out.rglob('*')) if p.is_file()})
    print(json.dumps({'libraries': len(inventory), 'air_functions': sum(
        len(s['functions']) for lib in inventory for s in lib['slices']),
        'output': str(out), 'native_execution': False}))


def build(args):
    out = args.output.resolve()
    out.mkdir(parents=True, exist_ok=False)
    for folder in ('inputs', 'outputs', 'libraries', 'air', 'logs', 'sources'):
        (out / folder).mkdir()
    commands = []
    env = dict(os.environ, DEVELOPER_DIR=str(args.developer_dir))

    def run(argv):
        argv = [str(x) for x in argv]
        result = subprocess.run(argv, env=env, capture_output=True, timeout=240)
        number = len(commands)
        (out / 'logs' / f'{number}.stdout').write_bytes(result.stdout)
        (out / 'logs' / f'{number}.stderr').write_bytes(result.stderr)
        commands.append({'argv': argv, 'exit': result.returncode, 'stdout': f'logs/{number}.stdout', 'stderr': f'logs/{number}.stderr'})
        save_json(out / 'commands.json', commands)
        if result.returncode:
            raise RuntimeError(f'{argv[0]} failed: {result.stderr.decode(errors="replace")[-1500:]}')
        return result.stdout.decode()

    metal = args.metal_bin.resolve()
    llvm_dis = args.llvm_dis.resolve()
    provenance = {'schema': 1, 'os': run(['sw_vers']), 'arch': run(['uname', '-m']).strip(),
                  'xcode': run(['xcodebuild', '-version']), 'metal': run([metal/'metal', '--version']),
                  'llvm': run([llvm_dis, '--version']), 'compiler_flags': ['-std=metal3.0', '-mmacosx-version-min=14.4', '-fno-fast-math'],
                  'git_head': run(['git', '-C', ROOT, 'rev-parse', 'HEAD']).strip(), 'python': sys.version,
                  'pins': json.loads((HERE / 'pins.json').read_text()), 'tools': {}}
    for label, path in [('metal', metal/'metal'), ('metallib', metal/'metallib'), ('llvm-dis', llvm_dis)]:
        provenance['tools'][label] = {'path': str(path), 'sha256': sha(path.read_bytes())}
    frontend = metal.parent / 'metal/current/bin/metal'
    if frontend.exists():
        provenance['tools']['metal-frontend'] = {'path': str(frontend.resolve()), 'sha256': sha(frontend.read_bytes())}
    for source in sorted(HERE.iterdir()):
        if source.is_file():
            shutil.copyfile(source, out / 'sources' / source.name)
    shutil.copyfile(ROOT / 'refs.lock', out / 'sources' / 'refs.lock')
    own_sources = [('fixtures', HERE/'fixtures.metal'), ('probe', ROOT/'userspace/BigSurfMetal/probe/probe.metal')]
    if args.semantics:
        own_sources.append(('interpolation_precision', HERE/'interpolation_precision.metal'))
        own_sources.append(('optional_constants', HERE/'optional_constants.metal'))
        own_sources.append(('local_memory', HERE/'local_memory.metal'))
        own_sources.append(('aggregates', HERE/'aggregates.metal'))
        own_sources.append(('fast_roots', HERE/'fast_roots.metal'))
        own_sources.append(('fast_transcendentals', HERE/'fast_transcendentals.metal'))
        own_sources.append(('imageblocks', HERE/'imageblocks.metal'))
        own_sources.append(('implicit_imageblocks', ROOT/'tools/tests/fixtures/implicit_imageblock_tile.metal'))
        own_sources.append(('null_textures', HERE/'null_textures.metal'))
        own_sources.append(('fast_binary', HERE/'fast_binary.metal'))
        own_sources.append(('power_semantics', HERE/'power_semantics.metal'))
        own_sources.append(('integer_narrowing', HERE/'integer_narrowing.metal'))
        own_sources.append(('image_writes', HERE/'image_writes.metal'))
        own_sources.extend((f'image_writes_{mode}',HERE/'image_writes.metal') for mode in ['rte','rtz'])
        own_sources.append(('half_bool_intrinsic', HERE/'half_bool_intrinsic.metal'))
        own_sources.append(('semantics', HERE/'semantics.metal'))
        own_sources.append(('samplers', HERE/'samplers.metal'))
        own_sources.append(('math_families', HERE/'math_families.metal'))
        own_sources.append(('texture_kinds', HERE/'texture_kinds.metal'))
        own_sources.append(('inverse_trig', HERE/'inverse_trig.metal'))
        own_sources.append(('tangent', HERE/'tangent.metal'))
        own_sources.append(('precise_trig', HERE/'precise_trig.metal'))
        own_sources.append(('precise_fmod', HERE/'precise_fmod.metal'))
        own_sources.append(('pixel_samplers', HERE/'pixel_samplers.metal'))
        own_sources.append(('linked_functions', HERE/'linked_functions.metal'))
        own_sources.append(('visible_functions', HERE/'visible_functions.metal'))
        own_sources.append(('high_constant_buffers', HERE/'high_constant_buffers.metal'))
        own_sources.append(('many_constants', HERE/'many_constants.metal'))
        own_sources.append(('uniform_values', HERE/'uniform_values.metal'))
    for name, source in own_sources:
        shutil.copyfile(source, out / 'sources' / (name + '.metal'))
        flags=provenance['compiler_flags']
        if name=='math_families': flags=[f for f in flags if f!='-fno-fast-math']+['-ffast-math']
        if name in ['image_writes_rte','image_writes_rtz']: flags=flags+['-ftexture-write-rounding-mode='+name.rsplit('_',1)[1]]
        provenance.setdefault('library_compiler_flags', {})[name]=flags
        if name=='half_bool_intrinsic':
            typed=out/'air'/f'{name}-input.ll';derived=out/'air'/f'{name}-derived.ll'
            run([metal/'metal', *flags, '-S', '-emit-llvm', source, '-o', typed])
            transform=runpy.run_path(str(HERE/'derive_half_bool.py'))['derive_half_bool']
            derived.write_text(transform(typed.read_text()))
            provenance.setdefault('derived_air', {})[name]=dict(
                input_sha256=sha(typed.read_bytes()),derived_sha256=sha(derived.read_bytes()),
                transform_sha256=sha((HERE/'derive_half_bool.py').read_bytes()),
                change='replace sole widened-f32 bool conversion with observed legacy f16 intrinsic')
            run([metal/'metal', *flags, '-x', 'ir', '-c', derived, '-o', out/'air'/f'{name}.air'])
        else:
            run([metal/'metal', *flags, '-c', source, '-o', out/'air'/f'{name}.air'])
        run([metal/'metallib', out/'air'/f'{name}.air', '-o', out/'libraries'/f'{name}.metallib'])
        run([llvm_dis, out/'air'/f'{name}.air', '-o', out/'air'/f'{name}.ll'])
    sources = [(name, out/'libraries'/f'{name}.metallib') for name, _ in own_sources] + list(SYSTEM_LIBS.items())
    inventory = collect_libraries(out, sources)
    save_json(out/'inventory.json', inventory)
    # Decode one real shader from each system library with the selected N2 LLVM reader.
    for library in inventory[len(own_sources):]:
        item = library['slices'][0]['functions'][0]
        run([llvm_dis, out/item['file'], '-o', out/'air'/(library['name']+'-reader-smoke.ll')])
    save_json(out/'cases.json', build_cases(out, args.semantics))
    run(['xcrun', 'clang', '-fobjc-arc', '-O2', '-Wall', '-Wextra', '-Werror', HERE/'native.m',
         '-framework', 'Foundation', '-framework', 'Metal', '-o', out/'native'])
    run([out/'native', out])
    result = verify(out)
    save_json(out/'validation.json', result)
    save_json(out/'provenance.json', provenance)
    files = {str(p.relative_to(out)): sha(p.read_bytes()) for p in sorted(out.rglob('*')) if p.is_file()}
    save_json(out/'files.json', files)
    print(json.dumps({'pass': result['pass'], 'cases': len(result['cases']),
                      'air_functions': sum(len(s['functions']) for lib in inventory for s in lib['slices']), 'output': str(out)}))
    if not result['pass']:
        raise RuntimeError('native reference mismatch; see validation.json')


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    sub = parser.add_subparsers(dest='command', required=True)
    create = sub.add_parser('build')
    create.add_argument('--output', type=Path, required=True)
    create.add_argument('--metal-bin', type=Path, required=True)
    create.add_argument('--llvm-dis', type=Path, default=Path('/opt/homebrew/opt/llvm/bin/llvm-dis'))
    create.add_argument('--developer-dir', type=Path, default=Path('/Applications/Xcode.app/Contents/Developer'))
    create.add_argument('--semantics', action='store_true', help='include the N2 FMA/NaN regression cases')
    inventory = sub.add_parser('inventory', help='extract installed AIR without a Metal device or toolchain')
    inventory.add_argument('--output', type=Path, required=True)
    inventory.add_argument('--system-root', type=Path, default=Path('/'))
    check = sub.add_parser('verify')
    check.add_argument('output', type=Path)
    args = parser.parse_args()
    if args.command == 'build':
        build(args)
    elif args.command == 'inventory':
        inventory_only(args)
    else:
        result = verify(args.output)
        print(json.dumps(result))
        if not result['pass']:
            sys.exit(1)


if __name__ == '__main__':
    main()
