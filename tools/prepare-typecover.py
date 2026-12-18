#!/usr/bin/env python3
"""Stage four reviewed Type Cover bundles into a fresh EFI clone, never deploy."""
import argparse
import hashlib
import json
from pathlib import Path
import plistlib
import shutil
import struct
import subprocess
import runpy
ROOT=Path(__file__).resolve().parent.parent
BUNDLES={'VoodooInput':'as.acidanthera.voodoo.driver.VoodooInput','VoodooSerial':'com.xavier.VoodooSerial','TypeCoverSAM':'org.bigsurf.TypeCoverSAM','TypeCoverHID':'org.bigsurf.TypeCoverHID'}
def sha(path): return hashlib.sha256(path.read_bytes()).hexdigest()
def files(root): return {str(p.relative_to(root)):sha(p) for p in sorted(root.rglob('*')) if p.is_file()}
def main():
    parser=argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--baseline-efi',type=Path,default=ROOT/'private/efi-016/EFI')
    parser.add_argument('--build',type=Path,required=True)
    parser.add_argument('--output',type=Path,default=ROOT/'private/efi-typecover-001')
    parser.add_argument('--ocvalidate',type=Path,default=ROOT/'build/oc/Utilities/ocvalidate/ocvalidate')
    args=parser.parse_args()
    baseline,built,output=args.baseline_efi.resolve(),args.build.resolve(),args.output.resolve()
    if output.exists(): parser.error('output must not exist')
    if baseline in output.parents or built in output.parents: parser.error('output cannot be inside inputs')
    for root in (baseline,built):
        if any(p.is_symlink() for p in root.rglob('*')): parser.error('input symlink rejected')
    manifest=json.loads((built/'manifest.json').read_text())
    # Freeze provenance: refusing a stale source snapshot is essential before hardware staging.
    for path,expected in manifest['inputs'].items():
        if sha(ROOT/path)!=expected: parser.error('build input changed: '+path)
    config=plistlib.loads((baseline/'OC/config.plist').read_bytes())
    expected=plistlib.loads(plistlib.dumps(config))
    entries=[]
    infos=[]
    for name,identifier in BUNDLES.items():
        bundle=built/(name+'.kext')
        info=plistlib.loads((bundle/'Contents/Info.plist').read_bytes())
        infos.append(info)
        binary=bundle/'Contents/MacOS'/name
        header=struct.unpack('<8I',binary.read_bytes()[:32])
        if (header[0],header[1],header[3])!=(0xfeedfacf,0x01000007,11): parser.error('not x86_64 kext: '+name)
        if sha(bundle/'Contents/Info.plist')!=manifest['bundles'][name]['plist_sha256']: parser.error('bundle plist hash mismatch')
        if info['CFBundleIdentifier']!=identifier or sha(binary)!=manifest['bundles'][name]['executable_sha256']: parser.error('bundle identity/hash mismatch')
        if 'org.coolstar.VoodooGPIO' in info['OSBundleLibraries']: parser.error('legacy GPIO dependency rejected')
        if (baseline/'OC/Kexts'/bundle.name).exists() or any(e['BundlePath']==bundle.name for e in config['Kernel']['Add']): parser.error('baseline already has candidate bundle')
        entries.append(dict(Arch='x86_64',BundlePath=bundle.name,Comment='Type Cover awake-only hardware candidate',Enabled=True,ExecutablePath='Contents/MacOS/'+name,MaxKernel='',MinKernel='',PlistPath='Contents/Info.plist'))
    runpy.run_path(str(ROOT/'drivers/TypeCover/build/validation.py'))['validate_versions'](infos)
    expected['Kernel']['Add'].extend(entries)
    output.mkdir(parents=True)
    efi=output/'EFI'
    before=files(baseline)
    shutil.copytree(baseline,efi)
    for name in BUNDLES: shutil.copytree(built/(name+'.kext'),efi/'OC/Kexts'/(name+'.kext'))
    (efi/'OC/config.plist').write_bytes(plistlib.dumps(expected,sort_keys=False))
    after=files(efi)
    changed=[p for p in before if before[p]!=after.get(p)]
    allowed={f'OC/Kexts/{name}.kext/{p}' for name in BUNDLES for p in files(built/(name+'.kext'))}
    if changed!=['OC/config.plist'] or set(after)-set(before)!=allowed or set(before)-set(after): raise SystemExit('EFI allowlist failure')
    check=plistlib.loads((efi/'OC/config.plist').read_bytes())
    del check['Kernel']['Add'][-4:]
    if check!=config: raise SystemExit('non-Kernel.Add config mutation')
    result=subprocess.run([str(args.ocvalidate.resolve()),str(efi/'OC/config.plist')],capture_output=True,text=True)
    (output/'ocvalidate.log').write_text(result.stdout+result.stderr)
    if result.returncode: raise SystemExit('ocvalidate failed; inspect staged log')
    (output/'manifest.json').write_text(json.dumps(dict(baseline_file_sha256=before,staged_file_sha256=after,changed_files=changed,added_files=sorted(allowed),build_manifest_sha256=sha(built/'manifest.json'),ocvalidate='passed'),indent=2)+'\n')
    print('Prepared separate candidate:',efi)
if __name__=='__main__': main()
