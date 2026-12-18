"""Compare native half-texture filtering with exact weighted-sum rounding models."""
import argparse
import hashlib
import json
import math
from pathlib import Path
import struct


def f32(value):
    return struct.unpack('<f', struct.pack('<f', value))[0]


def half_up(value):
    """Nearest half, choosing the larger value at positive finite midpoints."""
    if not 0 <= value <= 65504:
        raise ValueError('diagnostic requires finite nonnegative half range')
    nearest = struct.unpack('<e', struct.pack('<e', value))[0]
    if nearest < value:
        bits = struct.unpack('<H', struct.pack('<e', nearest))[0]
        upper = struct.unpack('<e', struct.pack('<H', bits + 1))[0]
        if value == (nearest + upper) / 2:
            return upper
    return nearest


def analyze(root):
    cases = json.loads((root / 'cases.json').read_text())['cases']
    rows, artifacts = [], {}

    def read(name):
        data = (root / name).read_bytes()
        artifacts[name] = hashlib.sha256(data).hexdigest()
        return data

    read('cases.json')
    for case in cases:
        texture = case['textures'][0]
        if texture['format'] != 'rgba16float':
            continue
        w, h = texture['width'], texture['height']
        texels = list(struct.iter_unpack('<4e', read(texture['input'])))
        coordinates = list(struct.iter_unpack('<2f', read(case['buffers'][0]['input'])))
        output = list(struct.iter_unpack('<4e', read('outputs/' + case['id'] + '.bin')))
        if len(texels) != w*h or len(output) != len(coordinates):
            raise ValueError('probe extent')
        errors = {'nearest_even': 0, 'nearest_up': 0}
        non_midpoint = 0
        for (u, v), encoded in zip(coordinates, output):
            if any(not math.isfinite(x) or x != int(x) or not 0 <= x <= 255 for x in encoded):
                raise ValueError('lossless float-byte encoding')
            actual = struct.unpack('<f', bytes(map(int, encoded)))[0]
            px, py = f32(f32(u*w)-.5), f32(f32(v*h)-.5)
            x, y = math.floor(px), math.floor(py)
            a, b = math.floor((px-x)*256+.5), math.floor((py-y)*256+.5)
            def sample(dx, dy):
                return texels[max(0, min(h-1, y+dy))*w + max(0, min(w-1, x+dx))][0]
            exact = (sample(0, 0)*(256-a)*(256-b) + sample(1, 0)*a*(256-b) +
                     sample(0, 1)*(256-a)*b + sample(1, 1)*a*b) / 65536
            even = struct.unpack('<e', struct.pack('<e', exact))[0]
            errors['nearest_even'] += actual != even
            errors['nearest_up'] += actual != half_up(exact)
            non_midpoint += actual != even and exact != (even+actual)/2
        rows.append(dict(case=case['id'], size=[w, h], samples=len(output),
                         errors=errors, non_midpoint_disagreements=non_midpoint))
    return dict(scope='native positive finite base-level linear-clamp half texture probes',
                cases=rows, artifacts=artifacts)


if __name__ == '__main__':
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--probe', type=Path, required=True)
    parser.add_argument('--output', type=Path, required=True)
    args = parser.parse_args()
    args.output.write_text(json.dumps(analyze(args.probe), indent=2)+'\n')
