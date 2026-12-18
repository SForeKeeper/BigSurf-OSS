#!/usr/bin/env python3
"""Verify the original captured KC against the reviewed BigSurfPower profile."""
import argparse, hashlib, json, runpy
from pathlib import Path
ROOT=Path(__file__).resolve().parent.parent
shared=runpy.run_path(str(ROOT/'tools/preflight-package-diag.py'))

def verify(data, profile):
    if hashlib.sha256(data).hexdigest()!=profile['kc_sha256']:
        raise ValueError('unreviewed kernel collection')
    image=shared['MachO'](data)
    if image.uuid!=profile['uuid']: raise ValueError('UUID mismatch')
    for spec in profile['symbols']:
        addr=image.symbols.get(spec['name'])
        if addr is None or not image.contains(addr,spec.get('width',1)):
            raise ValueError('missing symbol '+spec['name'])
        for check in spec.get('checks',[]):
            expected=bytes.fromhex(check['bytes'])
            if image.read_virtual(addr+check['offset'],len(expected))!=expected:
                raise ValueError('instruction mismatch '+spec['name'])
    return image

def header(profile):
    # The shared C++ Check holds at most 64 bytes; keep full checks for verify().
    emitted=dict(profile, package_offset=0, idle_offset=0, symbols=[])
    for spec in profile['symbols']:
        checks=[]
        for check in spec.get('checks',[]):
            values=bytes.fromhex(check['bytes'])
            if not values: raise ValueError('empty instruction check '+spec['name'])
            for start in range(0,len(values),64):
                checks.append(dict(check, offset=check['offset']+start,
                                   bytes=values[start:start+64].hex()))
        emitted['symbols'].append(dict(spec, checks=checks))
    text='\n'.join(line for line in shared['header'](emitted).splitlines() if 'PackageOffset' not in line and 'IdleOffset' not in line)
    return text+'\nnamespace contract {\n'+'\n'.join(f'constexpr unsigned Pin{name} = {offset};' for name,offset in profile['pin_layout'].items())+'\n}\n'

def main():
    p=argparse.ArgumentParser(description=__doc__)
    p.add_argument('kernel',type=Path); p.add_argument('--header',type=Path)
    a=p.parse_args()
    profile=json.loads((ROOT/'kexts/BigSurfPower/kernel-profile.json').read_text())
    try:
        image=verify(a.kernel.read_bytes(),profile)
        if a.header:
            with a.header.open('x') as f:
                f.write(header(profile))
        print('Verified BigSurfPower kernel '+image.uuid)
    except (OSError,ValueError,KeyError) as e: p.exit(1,str(e)+'\n')
if __name__=='__main__': main()
