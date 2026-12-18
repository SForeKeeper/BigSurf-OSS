#!/usr/bin/env python3
"""Stage a built BigSurfXe.kext into a tools/surface.py kit for OpenCore injection (D1, D2). Run with python3 -I.

Model: tools/prepare-power.py (identity, Mach-O, allowlisted config diff, ocvalidate, hashed manifest) with the
tools/surface.py kit layout (kit.json, config.plist, Kexts/) that tools/prepare-ef-kit.py produces. The kit is
a copy of a base kit plus exactly one Kernel/Add entry `BigSurfXe-NNN.kext` at the end; nothing else in the
config changes (boot-args included: the owner applies them, tools/stage-xe.py boot-args prints the diff).
It also writes `uninstall-kit/`, the base config under holder D, which tools/stage-xe.py uninstall installs.

Checks before anything is written: build.json passed with every verdict, candidate only, not installed; the
bundle's Info.plist identity; a thin x86_64 MH_KEXT_BUNDLE; and the firmware embedded check:
build.json's T-FW verdict (audit-xe read the firmware table out of the executable) records every firmware.lock
blob embedded with its locked size and SHA-256, and the executable hashes to the T-BUNDLE binary_sha256 that audit
read. --firmware-blob, if given, must match the lock. Never contacts the Surface, never signs or loads anything.

--profile d1|d2|disp (default d1): the build's stage profile (build-xe.py --stage-profile, recorded in build.json as
stage_profile) must equal it (XK-BUILD-PROFILE); a d2 or disp kit also needs build.json uapi true. A build.json written
before stage profiles existed counts as d1. The kit name and serial scheme are unchanged; manifest.json and
kit.json record the profile, and boot-args stay those of D1.

--boot-profile d1|ram (default d1) is the boot the kit is for, recorded in manifest.json (boot_profile and
boot_args.required) and kit.json; the kit's files are the same either way. d1 requires bigsurfxe=1 tlbto_us=0.
ram (#102) is the combined boot with DisplayEarly's RAM scanout: bigsurfxe=1
bigsurf-ram-xe=1 plus DisplayEarly's bigsurf-ram=3 and window, without the tlbto_us=0 requirement (stage 2a admits
on the RAM facts instead). It is the base tools/prepare-display-kit.py --variant ram-early-xe --with-xe takes.
disp is ram plus bigsurf-display=2: a --profile disp kit runs the xe display prechecks by default and takes over the
internal panel when they pass.
"""
import argparse
from datetime import datetime, timezone
import hashlib
import json
from pathlib import Path
import plistlib
import re
import shutil
import struct
import subprocess

ROOT = Path(__file__).resolve().parents[1]
KEXT = ROOT / 'kexts/BigSurfXe'
OCVALIDATE = ROOT / 'build/oc/Utilities/ocvalidate/ocvalidate'
BUNDLE_ID = 'org.bigsurf.BigSurfXe'
EXECUTABLE = 'BigSurfXe'
VERSION = '0.1.0'
# Boot KC libraries only (PLAN-ADDENDA A-HW1-1 removed K3's IOGraphicsFamily: OpenCore could not inject the d2 kext).
LIBRARIES = {'com.apple.iokit.IOPCIFamily': '2.9', 'com.apple.kpi.bsd': '8.0.0', 'com.apple.kpi.iokit': '8.0.0',
             'com.apple.kpi.libkern': '8.0.0', 'com.apple.kpi.mach': '8.0.0', 'com.apple.kpi.unsupported': '8.0.0'}
PERSONALITY = {'CFBundleIdentifier': BUNDLE_ID, 'IOClass': 'BigSurfXe', 'IOMatchCategory': 'BigSurfXe',
               'IOProviderClass': 'IOResources', 'IOResourceMatch': 'IOKit'}
BUNDLE_FILES = {'Contents/Info.plist', 'Contents/MacOS/BigSurfXe'}
NAME_RE = re.compile(r'[A-Za-z0-9][A-Za-z0-9_-]{0,79}\Z')
SERIAL_RE = re.compile(r'[0-9]{3}\Z')
KIT_JSON_KEYS = ('name', 'holder', 'risk', 'description')
PROFILES = ('d1', 'd2', 'disp')
UAPI_PROFILES = ('d2', 'disp')   # disp is d2 plus the xe display (build-config stage_profiles)
# build-config stage_profiles.disp.firmware_lock: disp embeds the display DMC as well.
FIRMWARE_LOCKS = {'d1': KEXT / 'firmware/firmware.lock', 'disp': KEXT / 'firmware-disp/firmware.lock'}
# The boot a kit is for: the D1 rule, or #102's combined boot (no tlbto_us=0 requirement).
BOOT_PROFILES = {
    'd1': {'required': ['bigsurfxe=1', 'tlbto_us=0'], 'forbidden': ['-v'],
           'how': 'python3 -I tools/stage-xe.py boot-args'},
    'ram': {'required': ['bigsurfxe=1', 'bigsurf-ram-xe=1', 'bigsurf-ram=3', 'bigsurf-ggtt-start=*',
                         'bigsurf-ggtt-bytes=*'],
            'forbidden': ['-v', 'bigsurf-display=*', 'bigsurf-display-probe=*', 'bigsurf-gpu-test=*',
                          'tlbto_us=0 added by the plan'],
            'how': 'python3 -I tools/stage-display.py boot-args --mode ram-early-xe --tlbto keep|drop (or '
                   'tools/stage-xe.py boot-args --ram-scanout --tlbto keep|drop on top of the display tokens)'},
    'disp': {'required': ['bigsurfxe=1', 'bigsurf-ram-xe=1', 'bigsurf-ram=3', 'bigsurf-ggtt-start=*',
                          'bigsurf-ggtt-bytes=*', 'bigsurf-display=2'],
             'forbidden': ['-v', 'bigsurf-display-probe=*', 'bigsurf-gpu-test=*', 'tlbto_us=0 added by the plan'],
             'how': 'python3 -I tools/stage-display.py boot-args --mode ram-early-fb-xe --tlbto keep|drop'},
}


class KitError(ValueError):
    """An input that must not become a kit."""


def sha256(data):
    return hashlib.sha256(data).hexdigest()


def tree_hashes(root, skip=()):
    out = {}
    for path in sorted(Path(root).rglob('*')):
        rel = path.relative_to(root).as_posix()
        if path.is_symlink():
            raise KitError(f'symlink in {root}: {rel}')
        if path.is_file() and rel not in skip:
            out[rel] = sha256(path.read_bytes())
    return out


def check(name, ok, details=None):
    return {'check': name, 'pass': bool(ok), 'details': details}


# ---------------------------------------------------------------------------
# Build record and bundle

def load_build(path):
    """--build is build-xe.py's output directory or its build.json; returns (info, build.json path)."""
    path = Path(path).resolve()
    build_json = path / 'build.json' if path.is_dir() else path
    if not build_json.is_file():
        raise KitError(f'no build.json at {path}')
    return json.loads(build_json.read_text()), build_json


def check_profile(info, profile):
    """XK-BUILD-PROFILE: the build's stage profile is the kit's (a pre-profile build.json counts as d1)."""
    built = info.get('stage_profile', 'd1')
    ok = built == profile and (profile not in UAPI_PROFILES or info.get('uapi') is True)
    return check('XK-BUILD-PROFILE', ok, {'want': profile, 'stage_profile': info.get('stage_profile'),
                                          'uapi': info.get('uapi'), 'max_stage': info.get('max_stage')})


def check_build(info):
    verdicts = info.get('verdicts') if isinstance(info.get('verdicts'), list) else None
    failing = [v.get('check') for v in verdicts or [] if v.get('pass') is not True]
    return [
        check('XK-BUILD-PASS', info.get('pass') is True and info.get('failure') is None and
              info.get('candidate_complete') is True, {k: info.get(k) for k in ('pass', 'failure', 'candidate_complete')}),
        check('XK-BUILD-VERDICTS', bool(verdicts) and not failing,
              {'verdicts': len(verdicts or []), 'failing': failing}),
        check('XK-BUILD-CANDIDATE', info.get('candidate_only') is True and info.get('hardware_qualified') is False
              and info.get('installation_performed') is False and not info.get('provisional_info_plist'),
              {k: info.get(k) for k in ('candidate_only', 'hardware_qualified', 'installation_performed',
                                        'provisional_info_plist')}),
    ]


def bundle_path(info, build_json):
    named = (info.get('artifacts') or {}).get('bundle')
    return Path(named) if named else build_json.parent / 'BigSurfXe.kext'


def check_bundle(bundle):
    checks = []
    bundle = Path(bundle)
    if not bundle.is_dir():
        return [check('XK-BUNDLE-FILES', False, f'{bundle} is not a directory')], None
    try:
        files = tree_hashes(bundle)
    except KitError as error:
        return [check('XK-BUNDLE-FILES', False, str(error))], None
    checks.append(check('XK-BUNDLE-FILES', set(files) == BUNDLE_FILES, sorted(files)))
    try:
        info = plistlib.loads((bundle / 'Contents/Info.plist').read_bytes())
    except (OSError, plistlib.InvalidFileException) as error:
        checks.append(check('XK-BUNDLE-PLIST', False, f'Info.plist: {error}'))
        return checks, files
    problems = []
    for key, want in (('CFBundleIdentifier', BUNDLE_ID), ('CFBundleExecutable', EXECUTABLE),
                      ('CFBundleVersion', VERSION), ('CFBundleShortVersionString', VERSION),
                      ('OSBundleCompatibleVersion', VERSION), ('CFBundlePackageType', 'KEXT'),
                      ('OSBundleRequired', 'Root')):
        if info.get(key) != want:
            problems.append(f'{key}={info.get(key)!r}, want {want!r}')
    if info.get('IOKitPersonalities') != {'BigSurfXe': PERSONALITY}:
        problems.append('IOKitPersonalities must be the one IOResources personality of PLAN.md section 3')
    if info.get('OSBundleLibraries') != LIBRARIES:
        problems.append(f'OSBundleLibraries {info.get("OSBundleLibraries")!r}')
    text = plistlib.dumps(info).decode()
    for key in ('IOPCIMatch', 'IOPCIPrimaryMatch', 'IOPCIClassMatch', 'IOPCIDevice'):
        if key in text:
            problems.append(f'{key} present (PLAN.md section 3 forbids PCI matching)')
    checks.append(check('XK-BUNDLE-PLIST', not problems, problems or 'identity, personality and libraries as planned'))
    executable = bundle / 'Contents/MacOS' / EXECUTABLE
    header = executable.read_bytes()[:32] if executable.is_file() else b''
    if len(header) == 32:
        magic, cpu, _subtype, kind = struct.unpack('<4I', header[:16])
        macho = (magic, cpu, kind) == (0xFEEDFACF, 0x01000007, 11)
        details = {'magic': hex(magic), 'cputype': hex(cpu), 'filetype': kind}
    else:
        macho, details = False, 'no Mach-O header'
    checks.append(check('XK-MACHO', macho, details))
    return checks, files


# ---------------------------------------------------------------------------
# Firmware embedded check

def read_lock(path):
    lines = [l for l in Path(path).read_text().splitlines() if l.strip() and not l.startswith('#')]
    if not lines:
        raise KitError(f'{path} is empty')
    header = lines[0].split('\t')
    rows = [dict(zip(header, l.split('\t'))) for l in lines[1:]]
    for row in rows:
        if not all(row.get(k) for k in ('name', 'path', 'size', 'sha256')):
            raise KitError(f'{path}: row lacks name/path/size/sha256: {row}')
    if not rows:
        raise KitError(f'{path} has no firmware rows')
    return rows


def check_firmware(binary_sha256, rows, override, info):
    """XK-FW-EMBEDDED from the build record (AUDIT-OV F-18): build-xe's T-FW audit (audit-xe audit_evidence) read
    the firmware table out of the executable and hashed each embedded blob. Every lock row must be embedded there
    with the locked size and SHA-256 (blob and table entry), and the executable must be the one that audit read
    (T-BUNDLE binary_sha256). --firmware-blob, when given, must match a lock row."""
    verdicts = info.get('verdicts') if isinstance(info.get('verdicts'), list) else []
    def passed(name):
        return next((v['details'] for v in verdicts if isinstance(v, dict) and v.get('check') == name
                     and v.get('pass') is True and isinstance(v.get('details'), dict)), {})
    embedded = {e.get('name'): e for e in passed('T-FW').get('embedded', []) if isinstance(e, dict)}
    audited = passed('T-BUNDLE').get('binary_sha256')
    blob = Path(override).read_bytes() if override and Path(override).is_file() else None
    results, ok = [], audited is not None and audited == binary_sha256
    for row in rows:
        size, want = int(row['size']), row['sha256'].lower()
        found = embedded.get(row['name']) or {}
        entry = {'name': row['name'], 'size': size, 'sha256': want, 'source': 'build.json T-FW',
                 'embedded': found or None, 'binary_audited': ok}
        if blob is not None and len(blob) == size and sha256(blob) == want:
            entry['source'] = f'--firmware-blob {override} and build.json T-FW'
        if (found.get('size'), found.get('embedded_sha256'), found.get('table_sha256')) != (size, want, want):
            entry['problem'] = 'build.json T-FW does not record this blob embedded with the locked size and SHA-256'
            ok = False
        elif not entry['binary_audited']:
            entry['problem'] = 'executable differs from the one build-xe audited (T-BUNDLE binary_sha256)'
        results.append(entry)
    if override and not any(e['source'].startswith('--firmware-blob') for e in results):
        results.append({'firmware_blob': str(override), 'problem': '--firmware-blob matches no lock row'})
        ok = False
    return check('XK-FW-EMBEDDED', ok, results)


# ---------------------------------------------------------------------------
# Kit

def load_base(base):
    base = Path(base).resolve()
    for name in ('kit.json', 'config.plist'):
        if not (base / name).is_file():
            raise KitError(f'base kit lacks {name}: {base}')
    meta = json.loads((base / 'kit.json').read_text())
    if any(k not in meta for k in KIT_JSON_KEYS):
        raise KitError('base kit.json lacks name/holder/risk/description')
    config_bytes = (base / 'config.plist').read_bytes()
    config = plistlib.loads(config_bytes)
    entries = (config.get('Kernel') or {}).get('Add')
    if not isinstance(entries, list):
        raise KitError('base Kernel.Add is not an array')
    for entry in entries:
        path = entry.get('BundlePath', '') if isinstance(entry, dict) else ''
        if Path(path).name.startswith('BigSurfXe'):
            raise KitError(f'base Kernel.Add already has {path}')
    for info_path in (base / 'Kexts').glob('*.kext/Contents/Info.plist') if (base / 'Kexts').is_dir() else []:
        if plistlib.loads(info_path.read_bytes()).get('CFBundleIdentifier') == BUNDLE_ID:
            raise KitError(f'base kit already carries {BUNDLE_ID}: {info_path.parent.parent.name}')
    return base, meta, config, config_bytes


def kext_entry(kext_name, name, profile='d1'):
    return {'Arch': 'x86_64', 'BundlePath': kext_name,
            'Comment': f'BigSurfXe {profile.upper()} ({name}); inert without bigsurfxe=1',
            'Enabled': True, 'ExecutablePath': f'Contents/MacOS/{EXECUTABLE}', 'MaxKernel': '25.6.99',
            'MinKernel': '25.6.0', 'PlistPath': 'Contents/Info.plist'}


def config_boot_args(config):
    for values in ((config.get('NVRAM') or {}).get('Add') or {}).values():
        if isinstance(values, dict) and 'boot-args' in values:
            return values['boot-args']
    return None


def ocvalidate(validator, config_path, log_path):
    done = subprocess.run([str(validator), str(config_path)], capture_output=True, text=True)
    log_path.write_text(done.stdout + done.stderr)
    if done.returncode:
        raise KitError(f'ocvalidate rejected {config_path}; output in {log_path}')
    return 'passed'


def prepare(build, base_kit, name, serial, output, validator=OCVALIDATE, lock=KEXT / 'firmware/firmware.lock',
            firmware_blob=None, profile='d1', boot_profile='d1'):
    """Check inputs, write the kit to `output` (must not exist) and return the manifest."""
    if profile not in PROFILES:
        raise KitError(f'profile {profile!r}: one of {", ".join(PROFILES)}')
    if boot_profile not in BOOT_PROFILES:
        raise KitError(f'boot profile {boot_profile!r}: one of {", ".join(BOOT_PROFILES)}')
    if boot_profile == 'disp' and profile != 'disp':
        raise KitError('boot profile disp needs a --profile disp kit')
    if not NAME_RE.match(name):
        raise KitError('name: letters, digits, underscores and hyphens')
    if not SERIAL_RE.match(serial):
        raise KitError('serial: three digits (BigSurfXe-NNN.kext)')
    output = Path(output).resolve()
    if output.exists():
        raise KitError(f'output must not exist: {output}')
    validator = Path(validator)
    if not validator.is_file() or not validator.stat().st_mode & 0o111:
        raise KitError(f'ocvalidate is mandatory and not executable: {validator}')
    info, build_json = load_build(build)
    bundle = bundle_path(info, build_json).resolve()
    base, base_meta, base_config, base_config_bytes = load_base(base_kit)
    for root in (base, bundle, build_json.parent):
        if output == root or output.is_relative_to(root) or root.is_relative_to(output):
            raise KitError('output must be separate from the build and the base kit')
    checks = check_build(info) + [check_profile(info, profile)]
    bundle_checks, bundle_files = check_bundle(bundle)
    checks += bundle_checks
    executable = bundle / 'Contents/MacOS' / EXECUTABLE
    binary_sha256 = sha256(executable.read_bytes()) if executable.is_file() else None
    checks.append(check_firmware(binary_sha256, read_lock(lock), firmware_blob, info))
    failed = [c for c in checks if not c['pass']]
    if failed:
        raise KitError('refused: ' + json.dumps(failed, indent=1, default=str))
    kext_name = f'BigSurfXe-{serial}.kext'
    base_files = tree_hashes(base)
    if f'Kexts/{kext_name}/Contents/Info.plist' in base_files:
        raise KitError(f'base kit already has Kexts/{kext_name}')

    entry = kext_entry(kext_name, name, profile)
    staged = plistlib.loads(base_config_bytes)
    staged['Kernel']['Add'].append(entry)
    output.mkdir(parents=True)
    shutil.copytree(base, output / 'kit', symlinks=False)
    kit = output / 'kit'
    shutil.copytree(bundle, kit / 'Kexts' / kext_name)
    if tree_hashes(kit / 'Kexts' / kext_name) != bundle_files or tree_hashes(bundle) != bundle_files:
        raise KitError('bundle changed while copying')
    with (kit / 'config.plist').open('wb') as stream:
        plistlib.dump(staged, stream, sort_keys=False)

    # The serialized config must differ from the base by exactly the one appended entry.
    written = plistlib.loads((kit / 'config.plist').read_bytes())
    without = plistlib.loads(plistlib.dumps(written))
    matches = [i for i, value in enumerate(without['Kernel']['Add']) if value == entry]
    if matches != [len(without['Kernel']['Add']) - 1]:
        raise KitError('staged config must end with exactly one BigSurfXe entry')
    without['Kernel']['Add'].pop()
    if without != base_config:
        raise KitError('staged config changes more than the BigSurfXe Kernel.Add entry')

    window = ('; the D2 window opens only through tools/test-gpu-xe.py remote --uapi after stage 5'
              if profile in UAPI_PROFILES else '')
    if boot_profile == 'ram':
        window += ('; #102 boot profile ram: with DisplayEarly\'s RAM scanout and bigsurf-ram-xe=1, stage 2a admits '
                   'without tlbto_us=0 (tools/test-gpu-xe.py remote --ram-scanout)')
    if boot_profile == 'disp':
        window += '; boot profile disp: xe display runs its hardware prechecks and takes over the internal panel'
    description = (f'BigSurfXe {profile.upper()} candidate {kext_name} on {base_meta["name"]}; inert without boot-arg '
                   f'bigsurfxe=1; stages run only through tools/test-gpu-xe.py remote{window}. '
                   'No hardware acceptance claimed.')
    kit_json = {'name': name, 'holder': 'D', 'risk': 'attended', 'description': description,
                'expect': ['Base kit behaviour unchanged without bigsurfxe=1 (BigSurfXe declines in probe)',
                           'With bigsurfxe=1: BigSurfXe service armed-idle under IOResources, no hardware touched',
                           'Desktop, Type Cover, WiFi and Bluetooth as in the base kit',
                           'No stage runs at boot; no sleep, stress or unload'],
                'rollback': 'python3 -I tools/stage-xe.py uninstall <this kit dir> (installs uninstall-kit/)',
                'base_kit': base_meta['name'], 'profile': profile}
    if boot_profile != 'd1':
        kit_json['boot_profile'] = boot_profile
    (kit / 'kit.json').write_text(json.dumps(kit_json, indent=2) + '\n')
    after = tree_hashes(kit)
    expected_added = {f'Kexts/{kext_name}/{rel}' for rel in bundle_files}
    changed = sorted(p for p in base_files.keys() & after.keys() if base_files[p] != after[p])
    added, removed = sorted(after.keys() - base_files.keys()), sorted(base_files.keys() - after.keys())
    if set(changed) - {'config.plist', 'kit.json'} or set(added) != expected_added or removed:
        raise KitError('kit file diff is outside the BigSurfXe bundle, config.plist and kit.json')

    uninstall = output / 'uninstall-kit'
    uninstall.mkdir()
    (uninstall / 'config.plist').write_bytes(base_config_bytes)
    if (base / 'Kexts').is_dir():
        shutil.copytree(base / 'Kexts', uninstall / 'Kexts')
    (uninstall / 'kit.json').write_text(json.dumps(
        {'name': f'{name}-uninstall', 'holder': 'D', 'risk': 'attended',
         'description': f'Base config of {base_meta["name"]} restored after {name}; BigSurfXe entry removed '
                        f'({kext_name} stays on the ESP, unused).',
         'expect': [f'As {base_meta["name"]}'], 'base_kit': base_meta['name']}, indent=2) + '\n')

    validation = {'kit': ocvalidate(validator, kit / 'config.plist', output / 'ocvalidate-kit.log'),
                  'uninstall': ocvalidate(validator, uninstall / 'config.plist', output / 'ocvalidate-uninstall.log')}
    if tree_hashes(base) != base_files:
        raise KitError('base kit changed during preparation')
    # The kit proper is `kit/`; manifest.json sits beside it so `surface.py install <output>/kit` sees only
    # kit.json, config.plist and Kexts/. stage-xe.py takes <output> and re-hashes everything listed here.
    manifest = {
        'schema': 1, 'tool': 'tools/prepare-xe-kit.py', 'created_utc': datetime.now(timezone.utc).isoformat(),
        'name': name, 'kext': kext_name, 'holder': 'D', 'risk': 'attended', 'profile': profile,
        'boot_profile': boot_profile,
        'build': {'build_json': str(build_json), 'build_json_sha256': sha256(build_json.read_bytes()),
                  'input_digest': info.get('input_digest'), 'bundle': str(bundle),
                  'stage_profile': info.get('stage_profile'), 'uapi': info.get('uapi'),
                  'binary_sha256': binary_sha256, 'bundle_files': bundle_files},
        'checks': checks,
        'base': {'path': str(base), 'name': base_meta['name'], 'files': base_files},
        'base_config_sha256': sha256(base_config_bytes),
        'staged_config_sha256': sha256((kit / 'config.plist').read_bytes()),
        'entry': entry,
        'allowlist': [f'add Kexts/{kext_name}/', 'append one Kernel.Add entry', 'replace kit.json'],
        'changed_files': changed, 'added_files': added, 'removed_files': removed,
        'boot_args': {'config_value': config_boot_args(base_config),
                      'required': list(BOOT_PROFILES[boot_profile]['required']),
                      'forbidden': list(BOOT_PROFILES[boot_profile]['forbidden']),
                      'how': f'NVRAM boot-args override the config; {BOOT_PROFILES[boot_profile]["how"]} prints '
                             'the diff from the live value, the owner applies it with tools/surface.py boot-args'},
        'ocvalidate': {'path': str(validator), 'result': validation},
        'hardware_qualified': False, 'surface_accessed': False,
    }
    manifest['kit_files'] = tree_hashes(output, skip=('manifest.json',))
    (output / 'manifest.json').write_text(json.dumps(manifest, indent=2, default=str) + '\n')
    return manifest


def main(argv=None):
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument('--build', type=Path, required=True, help='build-xe.py output directory or its build.json')
    parser.add_argument('--base-kit', type=Path, default=ROOT / 'private/baseline',
                        help='kit to add BigSurfXe to (the kit installed on the ESP now)')
    parser.add_argument('--name', required=True, help='kit name, e.g. xe-d1-106')
    parser.add_argument('--serial', required=True, help='three digits: Kexts/BigSurfXe-NNN.kext')
    parser.add_argument('--output', type=Path, required=True, help='new directory (holds kit/ and uninstall-kit/)')
    parser.add_argument('--ocvalidate', type=Path, default=OCVALIDATE)
    parser.add_argument('--firmware-lock', type=Path, default=None,
                        help='default: the profile\'s lock (firmware-disp/ for disp: GuC, HuC and the display DMC)')
    parser.add_argument('--firmware-blob', type=Path, help='optional: a blob that must match the lock')
    parser.add_argument('--profile', choices=PROFILES, default='d1',
                        help='stage profile the build must have (d2: the D2 userspace window; disp: d2 plus '
                             'the xe display)')
    parser.add_argument('--boot-profile', choices=tuple(BOOT_PROFILES), default='d1',
                        help='the boot the kit is for: d1 (bigsurfxe=1 tlbto_us=0), ram (DisplayEarly RAM scanout: '
                             'bigsurfxe=1 bigsurf-ram-xe=1, no tlbto_us=0 requirement) or disp (ram plus '
                             'bigsurf-display=2; --profile disp)')
    args = parser.parse_args(argv)
    lock = args.firmware_lock or FIRMWARE_LOCKS.get(args.profile, FIRMWARE_LOCKS['d1'])
    try:
        manifest = prepare(args.build, args.base_kit, args.name, args.serial, args.output, args.ocvalidate,
                           lock, args.firmware_blob, args.profile, args.boot_profile)
    except KitError as error:
        raise SystemExit(f'prepare-xe-kit: {error}')
    print(json.dumps({'kit': str(Path(args.output).resolve() / 'kit'), 'kext': manifest['kext'],
                      'profile': manifest['profile'], 'boot_profile': manifest['boot_profile'],
                      'binary_sha256': manifest['build']['binary_sha256'],
                      'staged_config_sha256': manifest['staged_config_sha256'],
                      'install': f'python3 -I tools/stage-xe.py install {args.output}'}, indent=2))
    return 0


if __name__ == '__main__':
    raise SystemExit(main())
