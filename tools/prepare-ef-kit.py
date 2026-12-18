#!/usr/bin/env python3
"""Freeze a baseline-derived E/F foundation kit; never contacts the Surface."""
import argparse
import hashlib
import json
from pathlib import Path
import plistlib
import re
import shutil
import subprocess
ROOT = Path(__file__).resolve().parents[1]
def hashes(root):
    result = {}
    for p in sorted(root.rglob('*')):
        if p.is_symlink():
            raise ValueError('symlink in kit input: ' + str(p))
        if p.is_file():
            result[str(p.relative_to(root))] = hashlib.sha256(p.read_bytes()).hexdigest()
    return result
def main():
    p = argparse.ArgumentParser(description=__doc__)
    p.add_argument('--baseline', type=Path, default=ROOT/'private/baseline')
    p.add_argument('--lane', choices=['E', 'F'], required=True)
    p.add_argument('--name', required=True)
    p.add_argument('--bundle', type=Path, action='append', required=True)
    p.add_argument('--pen-helper',type=Path)
    p.add_argument('--output', type=Path, required=True)
    a = p.parse_args()
    if not re.fullmatch(r'[A-Za-z0-9][A-Za-z0-9_-]{0,79}', a.name):
        p.error('name must contain only letters, digits, underscores and hyphens')
    base, out = a.baseline.resolve(), a.output.resolve()
    if out.exists() or out == base or base in out.parents or out in base.parents:
        p.error('output must be new and separate from baseline')
    allowed = {'E': {'org.bigsurf.TypeCoverSAM', 'org.bigsurf.SAMTelemetry'},
               'F': {'org.bigsurf.LunarGPIO', 'com.alexandred.VoodooI2C', 'org.bigsurf.PlatformButtons','org.bigsurf.I2CHID','as.acidanthera.voodoo.driver.VoodooInput'}}[a.lane]
    baseline_hashes = hashes(base)
    config = plistlib.loads((base/'config.plist').read_bytes())
    bundles = []; seen = set()
    for path in a.bundle:
        path = path.resolve()
        if path == out or path in out.parents or out in path.parents:
            p.error('bundle and output must be separate')
        info = plistlib.loads((path/'Contents/Info.plist').read_bytes())
        identifier = info['CFBundleIdentifier']
        if identifier not in allowed or identifier in seen:
            p.error('unexpected or duplicate bundle: ' + identifier)
        seen.add(identifier)
        executable = info['CFBundleExecutable']
        if Path(executable).name != executable:
            p.error('unsafe executable name')
        subprocess.run(['/usr/bin/lipo', str(path/'Contents/MacOS'/executable), '-verify_arch', 'x86_64'], check=True)
        bundles.append((path, info, hashes(path)))
    production='org.bigsurf.I2CHID' in seen
    if production:
        if not {'com.alexandred.VoodooI2C','as.acidanthera.voodoo.driver.VoodooInput'} <= seen:
            p.error('touch/pen kits require an explicit controller and patched VoodooInput')
        if not a.pen_helper or not a.pen_helper.is_file():p.error('touch/pen kit requires --pen-helper')
        subprocess.run(['lipo',str(a.pen_helper),'-verify_arch','x86_64'],check=True)
        subprocess.run(['codesign','--verify','--strict',str(a.pen_helper)],check=True)
        helper_hash=hashlib.sha256(a.pen_helper.read_bytes()).hexdigest()
        candidate=next((path,info) for path,info,_ in bundles if info['CFBundleIdentifier']=='as.acidanthera.voodoo.driver.VoodooInput')
        if not candidate[1].get('BigSurfOptionalTrackpoint'):p.error('VoodooInput must support the trackpoint opt-out')
        strings=subprocess.check_output(['strings',str(candidate[0]/'Contents/MacOS/VoodooInput')],text=True)
        if 'VoodooInputTrackpointEnabled' not in strings.splitlines():p.error('VoodooInput binary lacks the opt-out')
    elif a.pen_helper:p.error('--pen-helper requires a touch/pen kit')
    validator = ROOT/'build/oc/Utilities/ocvalidate/ocvalidate'
    if not validator.is_file():
        p.error('ocvalidate is mandatory')
    # Identify replacements from actual plist identities, not historical filenames.
    for entry in config['Kernel']['Add']:
        rel = Path(entry['BundlePath'])
        if rel.is_absolute() or '..' in rel.parts:
            p.error('unsafe baseline bundle path')
        info_path = base/'Kexts'/rel/'Contents/Info.plist'
        if entry.get('Enabled') and not info_path.is_file():
            p.error('baseline must contain all enabled bundles: ' + str(rel))
        if info_path.is_file() and plistlib.loads(info_path.read_bytes()).get('CFBundleIdentifier') in seen:
            entry['Enabled'] = False
    shutil.copytree(base, out)
    for path, info, snapshot in bundles:
        name = info['CFBundleExecutable'] + '-' + a.name + '.kext'
        if '/' in name or '\\' in name or '..' in name:
            p.error('unsafe kit name')
        dest = out/'Kexts'/name
        if dest.exists():
            p.error('candidate filename already exists')
        shutil.copytree(path, dest)
        if hashes(dest) != snapshot or hashes(path) != snapshot:
            raise SystemExit('bundle changed while copying')
        # No automatic device power transitions in a foundation kit.
        for personality in info.get('IOKitPersonalities', {}).values():
            for key in ('EnableLocalPowerCycle', 'BigSurfSAMWakeEnabled', 'BigSurfPostureCandidate'):
                if key in personality:
                    personality[key] = False
        if production and info['CFBundleIdentifier']=='com.alexandred.VoodooI2C':
            # MSHW0584 is opened exclusively by production. The qualifier stays
            # available only on the separate, diagnostic-only MSHW0585 endpoint.
            for personality in info.get('IOKitPersonalities',{}).values():
                if personality.get('IOClass')=='BigSurfI2CQualification':
                    personality['IOPropertyMatch']={'IOName':'MSHW0585'}
        (dest/'Contents/Info.plist').write_bytes(plistlib.dumps(info))
        config['Kernel']['Add'].append(dict(Arch='x86_64', BundlePath=name, Comment=a.name,
            Enabled=True, ExecutablePath='Contents/MacOS/'+info['CFBundleExecutable'],
            PlistPath='Contents/Info.plist', MinKernel='25.6.0', MaxKernel='25.6.99'))
    if production:
        helper_dest=out/'Session/bigsurf-pen-session';helper_dest.parent.mkdir()
        shutil.copy2(a.pen_helper,helper_dest)
        if hashlib.sha256(helper_dest.read_bytes()).hexdigest()!=helper_hash or hashlib.sha256(a.pen_helper.read_bytes()).hexdigest()!=helper_hash:
            raise SystemExit('helper changed during preparation')
        (out/'Session/README.txt').write_text('Manual Surface session qualification only. No LaunchAgent is installed.\nRun bigsurf-pen-session --request-access in the logged-in user session, approve Input Monitoring and Accessibility in System Settings, then run bigsurf-pen-session.\nUse --display ID only for an explicit display mapping; the default prefers the built-in display. Ctrl-C releases the pen.\n')
    # Verify enabled dependencies and order providers before consumers.
    enabled = [e for e in config['Kernel']['Add'] if e.get('Enabled')]
    identities = {}
    for entry in enabled:
        info = plistlib.loads((out/'Kexts'/entry['BundlePath']/'Contents/Info.plist').read_bytes())
        identifier = info['CFBundleIdentifier']
        if identifier in identities:
            raise SystemExit('duplicate enabled identity: ' + identifier)
        identities[identifier] = (entry, info)
    if production:
        for _, info in identities.values():
            for personality in info.get('IOKitPersonalities',{}).values():
                if personality.get('IOClass')=='BigSurfI2CQualification' and personality.get('EnableQualification'):
                    if personality.get('IOPropertyMatch')!={'IOName':'MSHW0585'}:
                        raise SystemExit('production and exclusive MSHW0584 qualifier overlap')
    def version(value):
        parts = tuple(int(x) for x in value.split('.'))
        return parts + (0,) * (4 - len(parts))
    ordered = []; pending = dict(identities)
    while pending:
        progress = False
        for identifier, (entry, info) in list(pending.items()):
            dependencies = {k: v for k, v in info.get('OSBundleLibraries', {}).items() if not k.startswith('com.apple.')}
            for dependency, required in dependencies.items():
                if dependency not in identities:
                    raise SystemExit('missing dependency: ' + dependency)
                provider = identities[dependency][1]
                if not version(provider.get('OSBundleCompatibleVersion', provider['CFBundleVersion'])) <= version(required) <= version(provider['CFBundleVersion']):
                    raise SystemExit('incompatible dependency: ' + dependency)
            if any(d in pending for d in dependencies):
                continue
            ordered.append(entry); del pending[identifier]; progress = True
        if not progress:
            raise SystemExit('cyclic bundle dependencies')
    config['Kernel']['Add'] = [e for e in config['Kernel']['Add'] if not e.get('Enabled')] + ordered
    (out/'config.plist').write_bytes(plistlib.dumps(config))
    subprocess.run([str(validator), str(out/'config.plist')], check=True)
    if hashes(base) != baseline_hashes:
        raise SystemExit('baseline changed during preparation')
    (out/'kit.json').write_text(json.dumps(dict(name=a.name, holder=a.lane, risk='attended',
        description='Offline foundation candidate; no hardware acceptance claimed.',
        expect=['Baseline input retained', 'Capture driver diagnostics before any manual power cycle'],
        rollback='Restore private/baseline through tools/surface.py while holding the lane lease'), indent=2)+'\n')
    (out/'manifest.json').unlink(missing_ok=True)
    manifest = dict(baseline=baseline_hashes, candidate=hashes(out), ocvalidate='passed')
    (out/'manifest.json').write_text(json.dumps(manifest, indent=2)+'\n')
    print(out)
if __name__ == '__main__':
    main()
