"""Captured interpolation diagnostics with float-bit and half-coordinate evidence."""
import argparse
import hashlib
import json
import math
from pathlib import Path
import struct


def plane_models(r):
    root=r/'transform-float-varyings';asset=r/'transform-half-probe/assets';c=json.load(open(r/'transform-half-probe/cases.json'))[-1];data=(asset/'draw-0017-vertex-1.bin').read_bytes();indices=struct.unpack('<54H',(asset/'draw-0017-index-0.bin').read_bytes()[:108]);verts=[struct.unpack_from('<6f',data,i*48) for i in range(16)]
    coords={}
    for backend in ['native','cpu','intel']:
     arrays=[]
     for axis in ['x','y']:
      p=root/axis/('native-0.rgba16' if backend=='native' else backend+'/ca-transformed-17.rgba16');arrays.append([None if v==(0.,0.,0.,1.) else struct.unpack('<f',bytes(map(int,v)))[0] for v in struct.iter_unpack('<4e',p.read_bytes())])
     coords[backend]=arrays
    out=[]
    for bits in [None,4,5,6,7,8,9,10,11,12,16]:
     for mode in (['none'] if bits is None else ['nearest','floor','ceil']):
      v=[]
      for a in verts:
       xy=[a[0],a[1]]
       if bits is not None:
        f={'nearest':round,'floor':math.floor,'ceil':math.ceil}[mode];xy=[f(x*2**bits)/2**bits for x in xy]
       v.append((*xy,a[4],a[5]))
      stats={b:dict(samples=0,half_errors=0,sum_error=0.,maximum_error=0.) for b in coords}
      triangles=[tuple(v[i] for i in indices[n:n+3]) for n in range(0,54,3)]
      for i,native in enumerate(coords['native'][0]):
       if native is None:continue
       x,y=i%256+.5,i//256+.5;best=None
       for a,b,c in triangles:
        det=(b[1]-c[1])*(a[0]-c[0])+(c[0]-b[0])*(a[1]-c[1])
        if not det:continue
        u=((b[1]-c[1])*(x-c[0])+(c[0]-b[0])*(y-c[1]))/det;w=((c[1]-a[1])*(x-c[0])+(a[0]-c[0])*(y-c[1]))/det;t=1-u-w
        if best is None or min(u,w,t)>best[0]:best=(min(u,w,t),[u*a[j]+w*b[j]+t*c[j] for j in [2,3]])
       if best[0]<.001:continue
       for backend,arrays in coords.items():
        for axis in [0,1]:
         expected=best[1][axis];actual=arrays[axis][i]
         if actual is None:continue
         s=stats[backend];s['samples']+=1;s['half_errors']+=struct.pack('<e',expected)!=struct.pack('<e',actual);error=abs(expected-actual);s['sum_error']+=error;s['maximum_error']=max(s['maximum_error'],error)
      out.append(dict(bits=bits,mode=mode,backends=stats))
    return out


def analyze(r):
    hashes = {}
    def read(path):
        data = (r/path).read_bytes()
        hashes[str(path)] = hashlib.sha256(data).hexdigest()
        return data
    def halves(path):
        return list(struct.iter_unpack('<4e', read(path)))
    root = Path('transform-float-varyings')
    results = {}
    for mode in ['fast', 'strict']:
        source = root if mode == 'fast' else Path('transform-strict-varyings')
        halfpath = Path('transform-varying-probe/uv/native-0.rgba16') if mode == 'fast' else source/'half/native-0.rgba16'
        uv = halves(halfpath)
        rows = []
        for axis, component in [('x', 0), ('y', 1)]:
            raw = read(source/axis/'native-0.rgba16')
            if raw != read(source/axis/'native-1.rgba16'):
                raise ValueError('native initial pattern disagreement')
            encoded = list(struct.iter_unpack('<4e', raw))
            if len(encoded) != 256*128 or len(uv) != len(encoded):
                raise ValueError('interpolation probe extent')
            count = even_errors = zero_errors = 0
            for values, bits in zip(uv, encoded):
                if values[2] <= 0 or values[2] != values[3]:
                    continue
                if any(not math.isfinite(v) or v != int(v) or not 0 <= v <= 255 for v in bits):
                    raise ValueError('lossless float byte encoding')
                value = struct.unpack('<f', bytes(map(int, bits)))[0]
                even = struct.unpack('<e', struct.pack('<e', value))[0]
                word = struct.unpack('<H', struct.pack('<e', even))[0]
                toward_zero = struct.unpack('<e', struct.pack('<H', word-(abs(even)>abs(value))))[0]
                count += 1
                even_errors += values[component] != even
                zero_errors += values[component] != toward_zero
            rows.append(dict(axis=axis, samples=count, nearest_even_errors=even_errors,
                             toward_zero_errors=zero_errors))
        commands = json.loads(read(source/'commands.json'))
        if not commands or any(c['exit'] for c in commands):
            raise ValueError('probe execution incomplete')
        flag = '-ffast-math' if mode == 'fast' else '-fno-fast-math'
        if flag not in commands[0]['argv']:
            raise ValueError('probe compilation mode')
        results[mode] = rows
    planes = plane_models(r)
    # Hash geometry, case contracts, probe binaries, native outputs and portable
    # execution records used by the plane comparison.
    for name in ['transform-float-varyings', 'transform-strict-varyings']:
        for p in (r/name).rglob('*'):
            if p.is_file() and (p.suffix in ['.rgba16', '.air', '.metallib', '.metal'] or p.name in ['cases.json', 'runs.json', 'source-hashes.json']):
                read(p.relative_to(r))
    for name in ['draw-0017-vertex-1.bin', 'draw-0017-index-0.bin']:
        read(Path('transform-half-probe/assets')/name)
    read(Path('transform-half-probe/cases.json'))
    return dict(native_rounding=results, plane_models=planes, artifacts=hashes,
                plane_scope='interior samples with minimum barycentric weight 0.001; ideal planes, not exact raster emulation')


if __name__ == '__main__':
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--evaluation', type=Path, required=True)
    parser.add_argument('--output', type=Path, required=True)
    args = parser.parse_args()
    args.output.write_text(json.dumps(analyze(args.evaluation), indent=2)+'\n')
