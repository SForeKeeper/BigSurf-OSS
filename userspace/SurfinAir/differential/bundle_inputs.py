#!/usr/bin/env python3
"""Differential inputs from captured scene bundles (#105 N6.1): every distinct (function, constants) pair of the named
entries, with the constants encoded as recipes store them (index, MTLDataType, little-endian bytes). The types come
from the function's !air.function_constants metadata (disassembled with the build's llvm-dis).

usage: bundle_inputs.py --bundles DIR --llvm-dis PATH --output JSON ENTRY...
"""
import argparse
import hashlib
import json
import re
import struct
import subprocess
from pathlib import Path

BASE = {'float': 3, 'half': 16, 'int': 29, 'uint': 33, 'short': 37, 'ushort': 41, 'char': 45, 'uchar': 49, 'bool': 53}
PACK = {3: 'f', 16: 'e', 29: 'i', 33: 'I', 37: 'h', 41: 'H', 45: 'b', 49: 'B', 53: 'B'}


def constant_types(air, llvm_dis):
    text = subprocess.run([str(llvm_dis), str(air), '-o', '-'], capture_output=True, text=True, check=True).stdout
    types = {}
    for m in re.finditer(r'!\{ptr addrspace\(2\) @[^,]+, !"(\w+)", !"\w+", i32 (\d+), i1 \w+\}', text):
        name, index = m.group(1), int(m.group(2))
        base = re.match(r'([a-z]+)(\d?)$', name)
        if not base or base.group(1) not in BASE:
            raise ValueError(f'{air}: constant {index} has type {name}')
        types[index] = BASE[base.group(1)] + (int(base.group(2)) - 1 if base.group(2) else 0)
    return types


def encode(mtl, value):
    base = max(b for b in BASE.values() if b <= mtl)
    values = value if isinstance(value, list) else [value]
    if len(values) != mtl - base + 1:
        raise ValueError(f'constant of type {mtl} has {len(values)} components')
    return b''.join(struct.pack('<'+PACK[base], (int(v) if PACK[base] not in 'fe' else float(v))) for v in values).hex()


def main():
    p = argparse.ArgumentParser(description=__doc__)
    p.add_argument('--bundles', type=Path, required=True)
    p.add_argument('--llvm-dis', type=Path, required=True)
    p.add_argument('--output', type=Path, required=True)
    p.add_argument('entries', nargs='+')
    a = p.parse_args()
    seen, out = set(), []
    for manifest in sorted(a.bundles.rglob('manifest.json')):
        for case in json.loads(manifest.read_text()).get('cases', []):
            for stage in ('vertex', 'fragment'):
                entry = case.get(stage)
                if entry not in a.entries:
                    continue
                air = manifest.parent/case[stage+'_air']
                constants = case.get(stage+'_constants') or {}
                digest = hashlib.sha256(air.read_bytes()).hexdigest()
                key = (entry, digest, json.dumps(constants, sort_keys=True))
                if key in seen:
                    continue
                seen.add(key)
                types = constant_types(air, a.llvm_dis)
                cs = [[int(k), types[int(k)], encode(types[int(k)], v)] for k, v in sorted(constants.items(), key=lambda kv: int(kv[0]))]
                out.append({'id': f'bundle-{entry}-{len(out)}', 'entry': entry, 'stage': stage, 'air': str(air.resolve()),
                            'bitcode_sha256': digest, 'constants': cs, 'source': str(manifest.relative_to(a.bundles))})
    a.output.write_text(json.dumps(out, indent=1)+'\n')
    print(len(out), 'inputs')


if __name__ == '__main__':
    main()
